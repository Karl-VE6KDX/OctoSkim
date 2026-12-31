// SPDX-License-Identifier: GPL-3.0-or-later
/// @file update.c
/// @brief Update notice and Windows self-update (0.40.0).
///
/// Once a day (and a minute after start) OctoSkim reads GitHub's "latest release" for Karl-VE6KDX/OctoSkim. A newer
/// version shows as a line under the header. On Windows, when this is the installed copy, "Update now" downloads the
/// release's setup (setup.exe, or setup.zip, which Windows' own tar.exe unpacks), checks its SHA-256 against the one
/// GitHub lists, waits for the gap after a WSPR slot's decodes (30 s past an even minute), and runs it with /S
/// /RELAUNCH. The installer closes OctoSkim, installs over it (settings are kept, they live in %APPDATA%) and starts it
/// again. Windows asks for permission (UAC) first, so an automatic update needs someone to click Yes unless UAC is off.
/// OCTOSKIM_UPDATE_URL points the check at another JSON file, for testing.
#include "update.h"
#include "app.h"
#include "dl.h"
#include "json.h"
#include "sha256.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

#define UPDATE_URL "https://api.github.com/repos/Karl-VE6KDX/OctoSkim/releases/latest"
#define ASSET_PREFIX "https://github.com/Karl-VE6KDX/OctoSkim/releases/download/"

enum ust { U_IDLE, U_DOWNLOADING, U_WAITING, U_INSTALLING, U_FAILED };
static const char *const ust_name[] = {"idle", "downloading", "waiting", "installing", "failed"};

static struct {
    pthread_mutex_t lock;
    char dir[512];                 // the settings folder
    bool default_cfg, just_updated, test;
    bool check_req, install_req;
    time_t checked, next_check;
    char check_err[160];
    char latest[32], name[200], page[300], notes[600];
    char asset[400], digest[80];   // setup.exe or setup.zip
    bool asset_zip;
    enum ust st;
    char msg[240];
    char auto_tried[32];           // automatic install tried once per version
} U = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void join(char *out, size_t len, const char *name) { snprintf(out, len, "%s%c%s", U.dir, OCTOSKIM_PATH_SEP, name); }

int update_vercmp(const char *a, const char *b) {
    if (*a == 'v' || *a == 'V') ++a;
    if (*b == 'v' || *b == 'V') ++b;
    for (int i = 0; i < 4; ++i) {
        const long x = strtol(a, (char **) &a, 10), y = strtol(b, (char **) &b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') ++a;
        if (*b == '.') ++b;
        if (!*a && !*b) break;
    }
    return 0;
}

/// Reads the JSON string value after "key": starting at p (and before end, if given). Decodes the common escapes.
static const char *json_str(const char *p, const char *end, const char *key, char *out, size_t len) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    out[0] = 0;
    for (const char *q = p; (q = strstr(q, pat)) != NULL; q += strlen(pat)) {
        if (end && q >= end) return NULL;
        const char *v = q + strlen(pat);
        while (*v == ' ' || *v == '\n' || *v == '\r' || *v == '\t') ++v;
        if (*v != ':') continue;
        ++v;
        while (*v == ' ' || *v == '\n' || *v == '\r' || *v == '\t') ++v;
        if (*v != '"') return NULL; // null or a number
        size_t n = 0;
        for (++v; *v && *v != '"'; ++v) {
            char c = *v;
            if (c == '\\' && v[1]) {
                c = *++v;
                if (c == 'n') c = '\n';
                else if (c == 'r') c = '\r';
                else if (c == 't') c = '\t';
                else if (c == 'u') { // keep plain ASCII, show the rest as a space
                    unsigned code = 0;
                    if (sscanf(v + 1, "%4x", &code) == 1) v += 4;
                    c = code >= 32 && code < 127 ? (char) code : ' ';
                }
            }
            if (n + 1 < len) out[n++] = c;
        }
        out[n] = 0;
        return v;
    }
    return NULL;
}

/// The release notes' first lines without the Markdown marks, for the header line's tooltip.
static void plain_notes(const char *md, char *out, size_t len) {
    size_t n = 0;
    while (*md == ' ' || *md == '#' || *md == '\r' || *md == '\n') ++md;
    for (const char *p = md; *p && n + 1 < len; ++p) {
        if (*p == '*' || *p == '#' || *p == '`' || *p == '\r') continue;
        if (*p == '\n' && n && out[n - 1] == '\n') continue;
        out[n++] = *p;
    }
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) --n;
    out[n] = 0;
}

static char *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = sz >= 0 && sz < 64L * 1024 * 1024 ? malloc((size_t) sz + 1) : NULL;
    if (b) {
        *n = fread(b, 1, (size_t) sz, f);
        b[*n] = 0;
    }
    fclose(f);
    return b;
}

/// This copy can update itself: Windows, run from where the installer put it, with the normal settings file.
static bool can_install(void) {
#ifdef _WIN32
    if (U.test) return true;
    if (!U.default_cfg) return false;
    char exe[MAX_PATH], inst[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (!n || n >= sizeof(exe)) return false;
    char *s = strrchr(exe, '\\');
    if (s) *s = 0;
    DWORD len = sizeof(inst);
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "Software\\OctoSkim", 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
    DWORD type = 0;
    const LONG r = RegQueryValueExA(k, "InstallDir", NULL, &type, (BYTE *) inst, &len);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || type != REG_SZ || len == 0 || len > sizeof(inst)) return false;
    inst[len - 1] = 0;
    size_t l = strlen(inst);
    while (l && inst[l - 1] == '\\') inst[--l] = 0;
    return !strcasecmp(exe, inst);
#else
    return false;
#endif
}

static void do_check(void) {
    char path[600], err[160] = "";
    join(path, sizeof(path), "update-latest.json");
    const char *url = getenv("OCTOSKIM_UPDATE_URL");
    const int rc = dl_file(url && url[0] ? url : UPDATE_URL, path, err, sizeof(err));
    size_t n = 0;
    char *b = rc == 0 ? read_all(path, &n) : NULL;
    remove(path);
    pthread_mutex_lock(&U.lock);
    U.checked = time(NULL);
    if (!b) {
        snprintf(U.check_err, sizeof(U.check_err), "%s", err[0] ? err : "no answer");
        pthread_mutex_unlock(&U.lock);
        fprintf(stderr, "[update] couldn't check for a new version: %s\n", U.check_err);
        return;
    }
    char tag[32], name[200], page[300], body[4000];
    json_str(b, NULL, "tag_name", tag, sizeof(tag));
    json_str(b, NULL, "name", name, sizeof(name)); // the release's own name comes before the assets' names
    json_str(b, NULL, "html_url", page, sizeof(page));
    json_str(b, NULL, "body", body, sizeof(body));
    U.check_err[0] = 0;
    if (!tag[0]) snprintf(U.check_err, sizeof(U.check_err), "GitHub's answer had no version");
    const char *ver = tag[0] == 'v' || tag[0] == 'V' ? tag + 1 : tag;
    const bool changed = strcmp(U.latest, ver) != 0;
    snprintf(U.latest, sizeof(U.latest), "%s", ver);
    snprintf(U.name, sizeof(U.name), "%s", name);
    snprintf(U.page, sizeof(U.page), "%s", strncmp(page, "https://", 8) ? "" : page);
    plain_notes(body, U.notes, sizeof(U.notes));
    // the Windows setup: OctoSkim-<v>-setup.exe, or the zip with it inside
    U.asset[0] = U.digest[0] = 0;
    for (int zip = 0; zip < 2 && !U.asset[0]; ++zip) {
        char want[80];
        snprintf(want, sizeof(want), "\"OctoSkim-%s-setup.%s\"", ver, zip ? "zip" : "exe");
        const char *a = strstr(b, want);
        if (!a) continue;
        char dl[400], dg[80] = "";
        const char *e = json_str(a, NULL, "browser_download_url", dl, sizeof(dl));
        if (!e) continue;
        json_str(a, e, "digest", dg, sizeof(dg));
        if (!U.test && strncmp(dl, ASSET_PREFIX, strlen(ASSET_PREFIX))) continue; // only from the project's own releases
        snprintf(U.asset, sizeof(U.asset), "%s", dl);
        snprintf(U.digest, sizeof(U.digest), "%s", strncmp(dg, "sha256:", 7) ? "" : dg + 7);
        U.asset_zip = zip;
    }
    if (changed && U.latest[0] && update_vercmp(U.latest, OCTOSKIM_VERSION) > 0)
        fprintf(stderr, "[update] OctoSkim %s is out (this is %s): %s\n", U.latest, OCTOSKIM_VERSION, U.page);
    pthread_mutex_unlock(&U.lock);
    free(b);
}

static void set_state(enum ust st, const char *fmt, const char *arg) {
    pthread_mutex_lock(&U.lock);
    U.st = st;
    snprintf(U.msg, sizeof(U.msg), fmt, arg ? arg : "");
    pthread_mutex_unlock(&U.lock);
    fprintf(stderr, "[update] %s\n", U.msg);
}

#ifdef _WIN32
/// Runs a program hidden and waits for it. Returns its exit code, or -1.
static int run_wait(char *cmd) {
    STARTUPINFOA si = {.cb = sizeof(si), .dwFlags = STARTF_USESHOWWINDOW, .wShowWindow = SW_HIDE};
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int) code;
}
#endif

static void do_install(void) {
    char ver[32], asset[400], digest[80];
    bool zip;
    pthread_mutex_lock(&U.lock);
    snprintf(ver, sizeof(ver), "%s", U.latest);
    snprintf(asset, sizeof(asset), "%s", U.asset);
    snprintf(digest, sizeof(digest), "%s", U.digest);
    zip = U.asset_zip;
    pthread_mutex_unlock(&U.lock);
    if (!asset[0]) return set_state(U_FAILED, "The release has no Windows setup to download%s.", NULL);
    set_state(U_DOWNLOADING, "Downloading OctoSkim %s...", ver);
    char file[600], name[80], err[160] = "";
    snprintf(name, sizeof(name), "OctoSkim-%s-setup.%s", ver, zip ? "zip" : "exe");
    join(file, sizeof(file), name);
    if (dl_file(asset, file, err, sizeof(err))) return set_state(U_FAILED, "Download failed: %s", err);
    size_t n = 0;
    char *b = read_all(file, &n);
    if (!b || n < 100000) {
        free(b);
        remove(file);
        return set_state(U_FAILED, "The download was too short%s; try again later.", NULL);
    }
    char hex[65];
    sha256_hex(b, n, hex);
    free(b);
    if (digest[0] && strcasecmp(hex, digest)) {
        remove(file);
        return set_state(U_FAILED, "The download doesn't match the checksum GitHub lists%s, so it was not run.", NULL);
    }
#ifdef _WIN32
    char exe[600];
    if (zip) { // Windows 10 and 11 have tar.exe, which reads zip files; else PowerShell
        char dir[600], cmd[2000];
        join(dir, sizeof(dir), "update-setup");
        CreateDirectoryA(dir, NULL);
        snprintf(exe, sizeof(exe), "%s\\OctoSkim-%s-setup.exe", dir, ver);
        remove(exe);
        snprintf(cmd, sizeof(cmd), "\"%s\\System32\\tar.exe\" -xf \"%s\" -C \"%s\"", getenv("SystemRoot") ? getenv("SystemRoot") : "C:\\Windows", file, dir);
        if (run_wait(cmd) != 0 || GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
            snprintf(cmd, sizeof(cmd), "powershell -NoProfile -NonInteractive -Command \"Expand-Archive -Force -LiteralPath '%s' -DestinationPath '%s'\"", file, dir);
            run_wait(cmd);
        }
        if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) return set_state(U_FAILED, "Couldn't unpack %s.", name);
    } else snprintf(exe, sizeof(exe), "%s", file);
    // the gap after a WSPR slot's decodes and uploads: 30 s past the next even minute
    time_t now = time(NULL);
    time_t at = now - now % 120 + 30;
    if (at <= now) at += 120;
    char when[16];
    struct tm tm;
    const time_t at_c = at;
    gmtime_s(&tm, &at_c);
    strftime(when, sizeof(when), "%H:%M:%S", &tm);
    set_state(U_WAITING, "Downloaded. Installing at %s UTC, between WSPR slots.", when);
    while (time(NULL) < at) Sleep(500);
    char flag[600];
    join(flag, sizeof(flag), "update-flag");
    FILE *f = fopen(flag, "w");
    if (f) fprintf(f, "%s\n", OCTOSKIM_VERSION), fclose(f);
    set_state(U_INSTALLING, "Installing OctoSkim %s. Windows asks for permission first; OctoSkim then closes and starts again by itself.", ver);
    SHELLEXECUTEINFOA se = {.cbSize = sizeof(se), .fMask = SEE_MASK_NOASYNC, .lpVerb = "open", .lpFile = exe,
                            .lpParameters = "/S /RELAUNCH", .nShow = SW_SHOWNORMAL};
    if (!ShellExecuteExA(&se)) {
        remove(flag);
        const DWORD e = GetLastError();
        if (e == ERROR_CANCELLED) return set_state(U_FAILED, "Windows' permission prompt was answered No%s, so nothing was installed.", NULL);
        char why[32];
        snprintf(why, sizeof(why), "%lu", (unsigned long) e);
        return set_state(U_FAILED, "Windows couldn't start the setup (error %s).", why);
    }
#else
    remove(file);
    set_state(U_FAILED, "OctoSkim updates itself on Windows only%s. Download the new version from the release page.", NULL);
#endif
}

static void *update_main(void *arg) {
    (void) arg;
    for (;;) {
        pthread_mutex_lock(&U.lock);
        const time_t now = time(NULL);
        bool chk = U.check_req || (g.cfg.update_check && now >= U.next_check);
        bool inst = U.install_req;
        U.check_req = U.install_req = false;
        pthread_mutex_unlock(&U.lock);
        if (chk) {
            do_check();
            pthread_mutex_lock(&U.lock);
            U.next_check = time(NULL) + 24 * 3600;
            // automatic: once per version, never straight after an update that failed to start
            if (g.cfg.update_auto && can_install() && U.asset[0] && update_vercmp(U.latest, OCTOSKIM_VERSION) > 0 &&
                strcmp(U.auto_tried, U.latest) && U.st != U_INSTALLING && U.st != U_WAITING && U.st != U_DOWNLOADING) {
                snprintf(U.auto_tried, sizeof(U.auto_tried), "%s", U.latest);
                inst = true;
            }
            pthread_mutex_unlock(&U.lock);
        }
        if (inst) do_install();
        for (int i = 0; i < 20; ++i) { // wake every second for a button press
            pthread_mutex_lock(&U.lock);
            const bool req = U.check_req || U.install_req;
            pthread_mutex_unlock(&U.lock);
            if (req) break;
            sleep_ms(1000);
        }
    }
    return NULL;
}

void update_start(const char *cfg_path, bool default_cfg) {
    snprintf(U.dir, sizeof(U.dir), "%s", cfg_path);
    char *s = strrchr(U.dir, '/');
    char *t = strrchr(U.dir, '\\');
    if (t > s) s = t;
    if (s) *s = 0;
    else snprintf(U.dir, sizeof(U.dir), ".");
    U.default_cfg = default_cfg;
    U.test = getenv("OCTOSKIM_UPDATE_URL") && getenv("OCTOSKIM_UPDATE_URL")[0];
    U.next_check = time(NULL) + (U.test ? 5 : 60);
    char flag[600];
    join(flag, sizeof(flag), "update-flag");
    FILE *f = fopen(flag, "r");
    if (f) {
        char from[32] = "";
        if (fgets(from, sizeof(from), f)) from[strcspn(from, "\r\n")] = 0;
        fclose(f);
        remove(flag);
        U.just_updated = true;
        snprintf(U.msg, sizeof(U.msg), "Updated from %s to %s.", from, OCTOSKIM_VERSION);
        fprintf(stderr, "[update] %s\n", U.msg);
    }
    // leftovers of the last update
    char old[600];
    join(old, sizeof(old), "update-setup");
#ifdef _WIN32
    char pat[700];
    snprintf(pat, sizeof(pat), "%s\\*.exe", old);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char p[900];
            snprintf(p, sizeof(p), "%s\\%s", old, fd.cFileName);
            remove(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(old);
    snprintf(pat, sizeof(pat), "%s\\OctoSkim-*-setup.*", U.dir);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char p[900];
            snprintf(p, sizeof(p), "%s\\%s", U.dir, fd.cFileName);
            remove(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#endif
    pthread_t th;
    if (pthread_create(&th, NULL, update_main, NULL) == 0) pthread_detach(th);
}

bool update_just_updated(void) { return U.just_updated; }

void update_check_now(void) {
    pthread_mutex_lock(&U.lock);
    U.check_req = true;
    pthread_mutex_unlock(&U.lock);
}

int update_install(char *err, size_t errlen) {
    pthread_mutex_lock(&U.lock);
    int rc = 0;
    if (!can_install()) snprintf(err, errlen, "This copy of OctoSkim can't update itself: download the new version from the release page."), rc = -1;
    else if (!U.latest[0] || update_vercmp(U.latest, OCTOSKIM_VERSION) <= 0) snprintf(err, errlen, "There's no newer version."), rc = -1;
    else if (!U.asset[0]) snprintf(err, errlen, "The new release has no Windows setup attached yet."), rc = -1;
    else if (U.st == U_DOWNLOADING || U.st == U_WAITING || U.st == U_INSTALLING) snprintf(err, errlen, "An update is already under way."), rc = -1;
    else U.install_req = true;
    pthread_mutex_unlock(&U.lock);
    return rc;
}

void update_json(struct jbuf *j) {
    pthread_mutex_lock(&U.lock);
    jbuf_key(j, "update");
    jbuf_raw(j, "{");
    jbuf_kv_str(j, "running", OCTOSKIM_VERSION);
    jbuf_kv_str(j, "latest", U.latest);
    jbuf_kv_bool(j, "newer", U.latest[0] && update_vercmp(U.latest, OCTOSKIM_VERSION) > 0);
    jbuf_kv_str(j, "name", U.name);
    jbuf_kv_str(j, "page", U.page);
    jbuf_kv_str(j, "notes", U.notes);
    jbuf_kv_bool(j, "can_install", can_install() && U.asset[0]);
    jbuf_kv_bool(j, "self_update", can_install());
#ifdef _WIN32
    jbuf_kv_bool(j, "windows", true);
#else
    jbuf_kv_bool(j, "windows", false);
#endif
    jbuf_kv_int(j, "checked", (long long) U.checked);
    jbuf_kv_str(j, "check_err", U.check_err);
    jbuf_kv_str(j, "state", ust_name[U.st]);
    jbuf_kv_str(j, "msg", U.msg);
    jbuf_raw(j, "}");
    pthread_mutex_unlock(&U.lock);
}
