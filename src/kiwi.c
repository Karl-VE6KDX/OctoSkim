// SPDX-License-Identifier: GPL-3.0-or-later
/// @file kiwi.c
/// @brief Web-888 / KiwiSDR receiver channels as IQ sources (0.39.0). See kiwi.h.
///
/// Protocol (KiwiSDR, as the Web-888 firmware RaspSDR/server speaks it; read from rx/rx_sound*.cpp, rx/rx_cmd.cpp and
/// net/net.cpp): a websocket to ws://host:8073/<timestamp>/SND, then text commands "SET auth t=kiwi p=<password>"
/// ("#" for none, URL-encoded), "SET AR OK in=<rate> out=48000", "SET mod=iq low_cut=.. high_cut=.. freq=<kHz>",
/// "SET agc=0 ... manGain=..", "SET compression=0" and "SET keepalive" at least every 60 s. The receiver answers with
/// "MSG name=value ..." text frames (audio_rate=12000|24000|36000, the admin's "Receiver bandwidth"; too_busy=N;
/// badp=N) and binary frames "SND" + flags(1) + sequence(4, LE) + S-meter(2, BE); in IQ mode (flag 0x08) then the GPS
/// solution age (1), a spare byte, GPS seconds (4) and nanoseconds (4), then 16-bit I/Q pairs, big-endian unless
/// flag 0x80 (little-endian).
#include "kiwi.h"
#include "wf.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#include "app.h"
#include "platform.h"
#ifdef HAVE_CW
#include "cw.h"
#include "ftx.h"
#include "rtty.h"
#endif

#define SND_FLAG_MODE_IQ 0x08
#define SND_FLAG_LITTLE_ENDIAN 0x80

enum { K_IDLE, K_CONNECTING, K_RUNNING, K_RETRY, K_FAILED };
static const char *state_names[] = {"idle", "connecting", "running", "retrying", "failed"};

struct kiwi_ch {
    struct kiwi_plan p;
    struct channel *wch;  ///< WSPR channel (g.ch) fed through wspr_tap, or NULL
    pthread_t thr;
    bool started;
    int fd;
    _Atomic int state;
    char note[160];       ///< what went wrong (guarded by lock)
    _Atomic int rate;     ///< audio_rate the receiver reported, Hz
    double centre;        ///< tuned centre, MHz
    int ddc_rate;
    double ddc_centre;
    char left[48];        ///< modes that don't fit in the channel
    _Atomic uint64_t frames, frames_prev;
    _Atomic int64_t meas_rate;
    _Atomic int32_t level_cdb;
    _Atomic int64_t true_rate;  ///< IQ samples a second the receiver really sends (0 = not measured yet)
    double ratio;         ///< input samples per output sample of the resampler (1 = sends what it says)
    double ratio_logged;
    float *rbuf;          ///< resampler input, interleaved I/Q, RS_TAPS of history in front
    size_t rlen;          ///< frames in rbuf
    double rpos;          ///< next output's position in rbuf, in frames
    double pwr_sum;
    int64_t pwr_n;
    int64_t connected_at;
    int reconnects;
    int fails;            ///< tries in a row that never got IQ
#ifdef HAVE_CW
    struct cw_band *_Atomic cw;
    struct ftx_band *_Atomic ftx;
    struct rtty_band *_Atomic rtty;
#endif
};

static struct kiwi_ch chs[KIWI_MAX];
static _Atomic int nchs;
static _Atomic bool running;
static char k_host[128];
static int k_port = KIWI_PORT;
static char k_pass_enc[200];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static double tick_t;

// ---------- planning ----------

static const struct {
    const char *band;
    double wspr, ft8, ft4; // dial MHz, 0 = none
} dials[] = {
    {"2200", 0.1360, 0, 0},       {"630", 0.4742, 0, 0},        {"160", 1.8366, 1.840, 0},
    {"80", 3.5686, 3.573, 3.575}, {"60", 5.3647, 5.357, 0},     {"40", 7.0386, 7.074, 7.0475},
    {"30", 10.1387, 10.136, 10.140}, {"20", 14.0956, 14.074, 14.080}, {"17", 18.1046, 18.100, 18.104},
    {"15", 21.0946, 21.074, 21.140}, {"12", 24.9246, 24.915, 24.919}, {"10", 28.1246, 28.074, 28.180},
    {"6", 50.293, 50.313, 50.318},
};

static int dial_index(const char *band) {
    for (size_t i = 0; i < sizeof(dials) / sizeof(dials[0]); ++i)
        if (!strcmp(dials[i].band, band)) return (int) i;
    return -1;
}

int kiwi_parse(const char *spec, double wspr60_mhz, struct kiwi_plan *out, int max) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", spec ? spec : "");
    int n = 0;
    for (char *save = NULL, *t = strtok_r(tmp, ", ", &save); t && n < max; t = strtok_r(NULL, ", ", &save)) {
        char *colon = strchr(t, ':');
        if (colon) *colon = '\0';
        size_t bl = strlen(t);
        if (bl && (t[bl - 1] == 'm' || t[bl - 1] == 'M')) t[--bl] = '\0';
        const int di = dial_index(t);
        if (di < 0) continue;
        struct kiwi_plan *p = &out[n];
        memset(p, 0, sizeof(*p));
        snprintf(p->band, sizeof(p->band), "%s", t);
        const char *m = colon ? colon + 1 : "W";
        p->w = strchr(m, 'W') || strchr(m, 'w');
        p->f8 = strchr(m, '8') != NULL;
        p->f4 = strchr(m, '4') != NULL;
        p->cw = strchr(m, 'C') || strchr(m, 'c');
        p->rtty = strchr(m, 'R') || strchr(m, 'r');
        if (!dials[di].ft8) p->f8 = false;
        if (!dials[di].ft4) p->f4 = false;
        p->wmhz = dials[di].wspr;
        if (!strcmp(p->band, "60") && wspr60_mhz > 5.0) p->wmhz = wspr60_mhz;
        const bool lf = !strcmp(p->band, "630") || !strcmp(p->band, "2200");
        p->fw = lf && (strchr(m, 'F') || strchr(m, 'f'));
        p->fs = lf && (strchr(m, 'S') || strchr(m, 's'));
        if (!p->w && !p->f8 && !p->f4 && !p->cw && !p->rtty && !p->fw && !p->fs) continue;
        n++;
    }
    return n;
}

double kiwi_centre(const struct kiwi_plan *p, int rate, char *left, size_t leftlen) {
    const double half = rate * 0.45 / 1e6; // the usable part of the channel, each side of the centre
    const int di = dial_index(p->band);
    double lo = 1e9, hi = -1e9;
    if (left && leftlen) left[0] = '\0';
    struct { bool want; double a, b; const char *name; } seg[4] = {
        {(p->w || p->fw) && p->wmhz > 0, p->wmhz + 0.0014, p->wmhz + 0.0016, "WSPR"}, // FST4W shares the WSPR segment
        {p->fs && p->wmhz > 0, p->wmhz + 0.0002, p->wmhz + 0.0029, "FST4"},
        // the same reach ftx_band_start_skip() asks for: the dial and 3.2 kHz above it, inside the channel
        {p->f8 && di >= 0, di >= 0 ? dials[di].ft8 - 0.0001 : 0, di >= 0 ? dials[di].ft8 + 0.0033 : 0, "FT8"},
        {p->f4 && di >= 0, di >= 0 ? dials[di].ft4 - 0.0001 : 0, di >= 0 ? dials[di].ft4 + 0.0033 : 0, "FT4"},
    };
    for (int k = 0; k < 4; ++k) {
        if (!seg[k].want) continue;
        const double nlo = fmin(lo, seg[k].a), nhi = fmax(hi, seg[k].b);
        if (nhi - nlo <= 2 * half + 1e-9) lo = nlo, hi = nhi;
        else if (left && leftlen) snprintf(left + strlen(left), leftlen - strlen(left), "%s%s", left[0] ? ", " : "", seg[k].name);
    }
    if (lo > hi) { // CW and/or RTTY only: start at the bottom of the CW segment (busiest), else the RTTY segment
        double a, b;
#ifdef HAVE_CW
        if (p->cw && cw_band_segment(p->band, &a, &b)) return a + half - 0.0005;
        if (p->rtty && rtty_band_segment(p->band, &a, &b)) return fmin(a + half - 0.0005, (a + b) / 2);
#else
        (void) a, (void) b;
#endif
        return di >= 0 ? dials[di].wspr : 0;
    }
    // Room left over: lean towards the CW segment, which lies below the digital modes on every band.
    double c = (lo + hi) / 2;
#ifdef HAVE_CW
    double a, b;
    if (p->cw && cw_band_segment(p->band, &a, &b) && b < lo) c = hi - half + 0.0001;
#endif
    return c;
}

/// "192.168.0.40", "192.168.0.40:8074" or a pasted "http://192.168.0.40:8073/" -> host and port.
static void parse_host(const char *in, char *host, size_t hl, int *port) {
    const char *p = in ? in : "";
    if (!strncmp(p, "http://", 7)) p += 7;
    else if (!strncmp(p, "ws://", 5)) p += 5;
    char h[128];
    snprintf(h, sizeof(h), "%.*s", (int) strcspn(p, "/"), p);
    *port = KIWI_PORT;
    char *colon = strchr(h, ':');
    if (colon) {
        const int v = atoi(colon + 1);
        if (v > 0 && v <= 65535) *port = v;
        *colon = '\0';
    }
    snprintf(host, hl, "%s", h);
}

/// The receiver URL-decodes the password; "#" stands for none (RaspSDR/server rx/rx_cmd.cpp, CMD_AUTH).
static void set_pass(const char *password) {
    const char *pw = password ? password : "";
    size_t o = 0;
    if (!pw[0]) k_pass_enc[o++] = '#';
    for (; *pw && o + 4 < sizeof(k_pass_enc); ++pw) {
        const unsigned char ch = (unsigned char) *pw;
        if (isalnum(ch) || strchr("-_.~", ch)) k_pass_enc[o++] = (char) ch;
        else o += (size_t) snprintf(k_pass_enc + o, sizeof(k_pass_enc) - o, "%%%02X", ch);
    }
    k_pass_enc[o] = '\0';
}

// ---------- websocket ----------

static int tcp_connect(const char *h, int port, int timeout_ms) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[8];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(h, ps, &hints, &res) != 0 || !res) return -1;
    int fd = (int) socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (!sock_valid(fd)) {
        freeaddrinfo(res);
        return -1;
    }
    sock_set_rcvtimeo(fd, timeout_ms);
    if (connect(fd, res->ai_addr, (socklen_t) res->ai_addrlen) != 0) {
        sock_close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static bool send_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    while (n) {
        const long w = (long) send(fd, p, n, 0);
        if (w <= 0) return false;
        p += w, n -= (size_t) w;
    }
    return true;
}

static bool recv_all(int fd, void *buf, size_t n) {
    char *p = buf;
    while (n) {
        const long r = (long) recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r, n -= (size_t) r;
    }
    return true;
}

/// Sends one masked text frame (a client must mask, RFC 6455).
static bool ws_text(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static bool ws_text(int fd, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int) sizeof(msg) - 1) return false;
    unsigned char f[600];
    size_t o = 0;
    f[o++] = 0x81;
    if (n < 126) f[o++] = (unsigned char) (0x80 | n);
    else f[o++] = 0x80 | 126, f[o++] = (unsigned char) (n >> 8), f[o++] = (unsigned char) n;
    const uint32_t r = (uint32_t) rand() ^ (uint32_t) time(NULL);
    const unsigned char key[4] = {(unsigned char) r, (unsigned char) (r >> 8), (unsigned char) (r >> 16), (unsigned char) (r >> 24)};
    memcpy(f + o, key, 4), o += 4;
    for (int i = 0; i < n; ++i) f[o++] = (unsigned char) msg[i] ^ key[i & 3];
    return send_all(fd, f, o);
}

static void b64(const unsigned char *in, size_t n, char *out) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t) in[i] << 16 | (i + 1 < n ? (uint32_t) in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[v >> 18 & 63], out[o++] = t[v >> 12 & 63];
        out[o++] = i + 1 < n ? t[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = '\0';
}

/// Opens the websocket. Returns the socket, or -1 with a reason in note.
static int ws_open(const char *host, int port, char *note, size_t nlen) {
    const int fd = tcp_connect(host, port, 5000);
    if (fd < 0) {
        snprintf(note, nlen, "cannot reach %s port %d", host, port);
        return -1;
    }
    unsigned char key[16];
    for (int i = 0; i < 16; ++i) key[i] = (unsigned char) rand();
    char k64[32];
    b64(key, 16, k64);
    char req[512];
    const int n = snprintf(req, sizeof(req),
                           "GET /%lld/SND HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nUser-Agent: OctoSkim/" OCTOSKIM_VERSION "\r\n\r\n",
                           (long long) time(NULL) * 1000 + rand() % 1000, host, port, k64);
    if (!send_all(fd, req, (size_t) n)) {
        snprintf(note, nlen, "connection to %s closed", host);
        sock_close(fd);
        return -1;
    }
    char resp[1024];
    size_t got = 0;
    while (got < sizeof(resp) - 1) {
        const long r = (long) recv(fd, resp + got, 1, 0);
        if (r <= 0) break;
        got++;
        if (got >= 4 && !memcmp(resp + got - 4, "\r\n\r\n", 4)) break;
    }
    resp[got] = '\0';
    if (!strstr(resp, " 101")) {
        char first[64];
        snprintf(first, sizeof(first), "%.*s", (int) strcspn(resp, "\r\n"), resp);
        snprintf(note, nlen, "%.60s is not a Web-888/KiwiSDR receiver (%s)", host, got ? first : "no answer");
        sock_close(fd);
        return -1;
    }
    return fd;
}

/// Reads one frame. Returns its opcode (1 text, 2 binary, 8 close, ...) or -1; *len = payload length.
static int ws_read(int fd, unsigned char *buf, size_t cap, size_t *len) {
    unsigned char h[2];
    if (!recv_all(fd, h, 2)) return -1;
    uint64_t n = h[1] & 0x7F;
    if (n == 126) {
        unsigned char e[2];
        if (!recv_all(fd, e, 2)) return -1;
        n = (uint64_t) e[0] << 8 | e[1];
    } else if (n == 127) {
        unsigned char e[8];
        if (!recv_all(fd, e, 8)) return -1;
        n = 0;
        for (int i = 0; i < 8; ++i) n = n << 8 | e[i];
    }
    unsigned char mask[4] = {0};
    if (h[1] & 0x80 && !recv_all(fd, mask, 4)) return -1;
    if (n > cap) { // too big for us: read and drop it
        unsigned char junk[1024];
        while (n) {
            const size_t k = n > sizeof(junk) ? sizeof(junk) : (size_t) n;
            if (!recv_all(fd, junk, k)) return -1;
            n -= k;
        }
        *len = 0;
        return h[0] & 0x0F;
    }
    if (n && !recv_all(fd, buf, (size_t) n)) return -1;
    if (h[1] & 0x80)
        for (uint64_t i = 0; i < n; ++i) buf[i] ^= mask[i & 3];
    *len = (size_t) n;
    return h[0] & 0x0F;
}

// ---------- a channel ----------

static void set_note(struct kiwi_ch *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_note(struct kiwi_ch *c, const char *fmt, ...) {
    pthread_mutex_lock(&lock);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->note, sizeof(c->note), fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&lock);
}

static void sleep_while_running(int seconds) {
    for (int i = 0; i < seconds * 4 && atomic_load(&running); ++i) sleep_ms(250);
}

// ---------- the receiver's own status page (0.39.1) ----------
// GET /status gives "key=value" lines (RaspSDR/server rx/rx_server_ajax.cpp, AJAX_STATUS): users_max is the channel
// count (12 on Karl's Web-888; fewer when a public receiver keeps some for password users), users how many are in use,
// gps_good the satellites in use, fixes_min the GPS fixes in the last minute.
// gps=(lat, lon) and asl= are the position and height set on the receiver's admin page (Admin > Public), not the GPS fix.
static struct { int chans, users, gps_good, fixes_min, asl; double lat, lon; bool has_ll; char sw[24]; double t; } kst;
// The receiver's GPS as its own GPS page shows it, from "SET STATS_UPD ch=0" on the first channel once a minute: the
// reply "MSG stats_cb={...}" (rx/rx_cmd.cpp CMD_STATS_UPD) carries gt tracked, gg good, gf fixes, gc ADC clock MHz,
// go GPS corrections of that clock, gr the grid its WSPR/FT8 extensions use (from the GPS when "update grid from GPS"
// is on there, else the one typed in).
static struct { int track, good, fixes, corr; double clk; char grid[8]; double t; } kgps;
static pthread_t st_thr;
static bool st_started;

static bool status_fetch(const char *h, int port) {
    const int fd = tcp_connect(h, port, 4000);
    if (fd < 0) return false;
    char req[256];
    snprintf(req, sizeof(req), "GET /status HTTP/1.0\r\nHost: %s:%d\r\nUser-Agent: OctoSkim\r\n\r\n", h, port);
    char buf[4096];
    size_t n = 0;
    if (send_all(fd, req, strlen(req)))
        for (long r; n < sizeof(buf) - 1 && (r = (long) recv(fd, buf + n, sizeof(buf) - 1 - n, 0)) > 0;) n += (size_t) r;
    sock_close(fd);
    buf[n] = '\0';
    const char *body = strstr(buf, "\r\n\r\n");
    if (!body || !strstr(buf, " 200")) return false;
    int chans = 0, users = -1, gg = -1, fm = -1, asl = 0;
    double lat = 0, lon = 0;
    bool has_ll = false;
    char sw[24] = "";
    for (const char *l = body + 4; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
        if (!strncmp(l, "users_max=", 10)) chans = atoi(l + 10);
        else if (!strncmp(l, "users=", 6)) users = atoi(l + 6);
        else if (!strncmp(l, "gps_good=", 9)) gg = atoi(l + 9);
        else if (!strncmp(l, "fixes_min=", 10)) fm = atoi(l + 10);
        else if (!strncmp(l, "gps=", 4)) {
            char t[96];
            snprintf(t, sizeof(t), "%.*s", (int) strcspn(l + 4, "\r\n"), l + 4);
            for (char *q; (q = strstr(t, "%2C")) || (q = strstr(t, "%20"));) *q = q[2] == 'C' ? ',' : ' ', memmove(q + 1, q + 3, strlen(q + 3) + 1);
            // the receiver's default (Tauranga) and the "not set" places mean nobody entered one
            has_ll = sscanf(t, " (%lf , %lf)", &lat, &lon) == 2 && (lat != 0 || lon != 0) && fabs(lat) <= 90 && fabs(lon) <= 180
                     && !(fabs(lat + 37.63112) < 1e-4 && fabs(lon - 176.17221) < 1e-4) && !(lat == -69.0 && lon == 90.0);
        } else if (!strncmp(l, "asl=", 4)) asl = atoi(l + 4);
        else if (!strncmp(l, "sw_version=", 11)) snprintf(sw, sizeof(sw), "%.*s", (int) strcspn(l + 11, "\r\n"), l + 11);
    }
    if (chans <= 0 || chans > 64) return false;
    pthread_mutex_lock(&lock);
    kst.chans = chans, kst.users = users, kst.gps_good = gg, kst.fixes_min = fm, kst.t = now_s();
    kst.lat = lat, kst.lon = lon, kst.has_ll = has_ll, kst.asl = asl;
    snprintf(kst.sw, sizeof(kst.sw), "%s", sw);
    pthread_mutex_unlock(&lock);
    return true;
}

/// Reads /status once a minute while the channels run (GPS and the channels in use change).
static void *status_main(void *arg) {
    (void) arg;
    while (atomic_load(&running)) {
        status_fetch(k_host, k_port);
        sleep_while_running(60);
    }
    return NULL;
}

int kiwi_channels(int *in_use) {
    pthread_mutex_lock(&lock);
    const int n = kst.chans;
    if (in_use) *in_use = kst.users;
    pthread_mutex_unlock(&lock);
    return n;
}

// ---------- frequency check (0.39.0) ----------
// The Web-888 corrects its clock from GPS, so an FT8 message both receivers decode in the same slot shows how far
// the Flex's frequency is off: (Flex - Web-888) / frequency, in parts per billion.
const int kiwi_user_tag = 1;
#define FC_KEEP 256
#define FC_MATCH 64
struct fc_rec {
    int64_t slot;
    char band[8];
    char text[40];
    double mhz;
};
static struct fc_rec fc_kiwi[FC_KEEP], fc_flex[FC_KEEP];
static int fc_kh, fc_fh;
static double fc_ppb[FC_MATCH], fc_mhz[FC_MATCH];
static int fc_n, fc_head;
static int64_t fc_last, fc_min_slot; // slots that started before the last reset are skipped
static pthread_mutex_t fc_lock = PTHREAD_MUTEX_INITIALIZER;

static void fc_add(bool kiwi, const struct ftx_decode *d) {
    if (strcmp(d->mode, "FT8") && strcmp(d->mode, "FT4")) return;
    pthread_mutex_lock(&fc_lock);
    if (d->slot < fc_min_slot) {
        pthread_mutex_unlock(&fc_lock);
        return;
    }
    struct fc_rec *mine = kiwi ? fc_kiwi : fc_flex, *other = kiwi ? fc_flex : fc_kiwi;
    int *h = kiwi ? &fc_kh : &fc_fh;
    struct fc_rec *r = &mine[*h];
    *h = (*h + 1) % FC_KEEP;
    r->slot = d->slot, r->mhz = d->freq_mhz;
    snprintf(r->band, sizeof(r->band), "%s", d->band);
    snprintf(r->text, sizeof(r->text), "%s", d->text);
    for (int i = 0; i < FC_KEEP; ++i) {
        const struct fc_rec *o = &other[i];
        if (o->slot != r->slot || o->mhz <= 0 || strcmp(o->band, r->band) || strcmp(o->text, r->text)) continue;
        const double fk = kiwi ? r->mhz : o->mhz, ff = kiwi ? o->mhz : r->mhz;
        const double hz = (ff - fk) * 1e6;
        if (fabs(hz) > 100) break; // not the same signal
        fc_ppb[fc_head] = hz / fk * 1e3, fc_mhz[fc_head] = fk;
        fc_head = (fc_head + 1) % FC_MATCH;
        if (fc_n < FC_MATCH) fc_n++;
        fc_last = (int64_t) time(NULL);
        break;
    }
    pthread_mutex_unlock(&fc_lock);
}

/// Forgets the frequency-check matches (after the Flex's frequency offset changed, the old ones are out of date).
void kiwi_fc_reset(void) {
    pthread_mutex_lock(&fc_lock);
    fc_n = 0, fc_head = 0, fc_min_slot = (int64_t) time(NULL);
    for (int i = 0; i < FC_KEEP; ++i) fc_kiwi[i].slot = fc_flex[i].slot = 0;
    pthread_mutex_unlock(&fc_lock);
}

static int cmp_dbl(const void *a, const void *b);

/// The check now: median ppb (+ = the Flex reads high), the middle half's spread, and how many matches.
int kiwi_fc_now(double *ppb, double *spread) {
    pthread_mutex_lock(&fc_lock);
    const int n = fc_n;
    double v[FC_MATCH];
    memcpy(v, fc_ppb, sizeof(double) * (size_t) n);
    pthread_mutex_unlock(&fc_lock);
    if (!n) return 0;
    qsort(v, (size_t) n, sizeof(double), cmp_dbl);
    *ppb = v[n / 2], *spread = v[(n * 3) / 4] - v[n / 4];
    return n;
}

/// The receiver's GPS has satellites and fixes now (so its frequencies are the reference).
bool kiwi_gps_locked(void) {
    pthread_mutex_lock(&lock);
    const bool ok = kst.chans && kst.gps_good > 0 && kst.fixes_min > 0 && now_s() - kst.t < 300;
    pthread_mutex_unlock(&lock);
    return ok;
}

void kiwi_flex_decode(const struct ftx_decode *d) {
    if (atomic_load(&nchs)) fc_add(false, d);
}

static int cmp_dbl(const void *a, const void *b) {
    const double x = *(const double *) a, y = *(const double *) b;
    return (x > y) - (x < y);
}

#ifdef HAVE_CW
static void kiwi_ftx_cb(const struct ftx_decode *d, void *user) {
    const struct kiwi_ch *c = user;
    fc_add(true, d);
    if (!c->p.check) on_ftx_decode(d, KIWI_USER);
}

static void start_decoders(struct kiwi_ch *c, int rate) {
    if (c->p.cw && !atomic_load(&c->cw)) {
        struct cw_band *b = cw_band_start(c->p.band, c->centre, rate, kiwi_cw_spot, NULL);
        cw_band_label(b, "Web-888");
        if (b) atomic_store(&c->cw, b);
        else fprintf(stderr, "[web-888 %sm] the channel covers no CW segment\n", c->p.band);
    }
    if (c->p.rtty && !atomic_load(&c->rtty)) {
        struct rtty_band *b = rtty_band_start(c->p.band, c->centre, rate, kiwi_rtty_spot, NULL);
        rtty_band_label(b, "Web-888");
        if (b) atomic_store(&c->rtty, b);
        else fprintf(stderr, "[web-888 %sm] the channel doesn't reach the RTTY segment\n", c->p.band);
    }
    if ((c->p.f8 || c->p.f4) && !atomic_load(&c->ftx)) {
        struct ftx_band *f = ftx_band_start_skip(c->p.band, c->centre, rate, kiwi_ftx_cb, c, !c->p.f8, !c->p.f4);
        if (f) {
            atomic_store(&c->ftx, f);
            fprintf(stderr, "[web-888 %sm] decoding %s MHz%s\n", c->p.band, ftx_band_describe(f),
                    c->p.check ? " (only to check the Flex's frequency against)" : "");
        } else fprintf(stderr, "[web-888 %sm] the channel covers neither FT8 nor FT4\n", c->p.band);
    }
}

static void stop_decoders(struct kiwi_ch *c) {
    struct cw_band *b = atomic_exchange(&c->cw, NULL);
    if (b) cw_band_stop(b);
    struct ftx_band *f = atomic_exchange(&c->ftx, NULL);
    if (f) ftx_band_stop(f);
    struct rtty_band *r = atomic_exchange(&c->rtty, NULL);
    if (r) rtty_band_stop(r);
}
#endif

// ---------- rate correction (0.39.1) ----------
// A Web-888 at "Receiver bandwidth 36 kHz" announces audio_rate=36000 but sends 36,923 IQ samples a second
// (122.88 MHz / 3328; VE6KDX and VE6JY 29-Dec, both measured 2.6 % fast for hours). Read as 36000, every frequency
// away from the centre is 2.6 % off and every period 2.6 % long: off-centre WSPR and FT8 never decode, CW/FT8
// frequencies are wrong. OctoSkim measures the real rate against the PC clock and resamples each channel to the
// rate it announced, so everything after this sees what it expects.
#define RS_TAPS 32   // windowed-sinc length, input samples
#define RS_PH 1024   // fractional positions in the table
static float rs_tab[RS_PH + 1][RS_TAPS];
static double rs_tab_ratio;
static pthread_mutex_t rs_lock = PTHREAD_MUTEX_INITIALIZER;

static double bessel_i0(double x) {
    double s = 1, t = 1;
    for (int k = 1; k < 40; ++k) t *= (x / (2 * k)) * (x / (2 * k)), s += t;
    return s;
}

/// The filter for this ratio (cut-off just inside the output's band: the receiver already filters at 47 % of its rate).
static void rs_table(double ratio) {
    pthread_mutex_lock(&rs_lock);
    if (fabs(rs_tab_ratio - ratio) > 1e-4) {
        const double fc = 0.49 / (ratio > 1 ? ratio : 1.0), beta = 8.0, i0b = bessel_i0(beta);
        for (int ph = 0; ph <= RS_PH; ++ph) {
            const double f = (double) ph / RS_PH;
            double sum = 0;
            for (int k = 0; k < RS_TAPS; ++k) {
                const double u = (double) (k - RS_TAPS / 2 + 1) - f; // tap k is input sample n - RS_TAPS/2 + 1 + k
                const double x = 2 * fc * u, sinc = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x) / (M_PI * x);
                const double r = u / (RS_TAPS / 2.0);
                const double w = fabs(r) >= 1 ? 0 : bessel_i0(beta * sqrt(1 - r * r)) / i0b;
                rs_tab[ph][k] = (float) (sinc * w), sum += sinc * w;
            }
            for (int k = 0; k < RS_TAPS; ++k) rs_tab[ph][k] = (float) (rs_tab[ph][k] / sum);
        }
        rs_tab_ratio = ratio;
    }
    pthread_mutex_unlock(&rs_lock);
}

static void feed(struct kiwi_ch *c, const float *iq, size_t frames, bool wspr);

/// IQ at the receiver's real rate in, the announced rate out to the decoders. Passes straight through at ratio 1.
static void rs_feed(struct kiwi_ch *c, const float *iq, size_t frames, bool wspr) {
    if (c->ratio == 1.0 || !c->rbuf) {
        feed(c, iq, frames, wspr);
        return;
    }
    const size_t cap = RS_TAPS + 16384 + 8;
    if (c->rlen + frames > cap) frames = cap - c->rlen;
    memcpy(c->rbuf + 2 * c->rlen, iq, sizeof(float) * 2 * frames);
    c->rlen += frames;
    static _Thread_local float out[2 * 16384];
    size_t no = 0;
    // Output at rpos needs input from floor(rpos) - RS_TAPS/2 + 1 to floor(rpos) + RS_TAPS/2.
    while (c->rpos + RS_TAPS / 2 + 1 < (double) c->rlen && no < 16384) {
        const size_t n = (size_t) c->rpos;
        const double f = c->rpos - (double) n;
        const float *h = rs_tab[(int) lround(f * RS_PH)];
        const float *x = c->rbuf + 2 * (n - RS_TAPS / 2 + 1);
        float i = 0, q = 0;
        for (int k = 0; k < RS_TAPS; ++k) i += h[k] * x[2 * k], q += h[k] * x[2 * k + 1];
        out[2 * no] = i, out[2 * no + 1] = q, no++;
        c->rpos += c->ratio;
    }
    if (no) feed(c, out, no, wspr);
    // Keep RS_TAPS frames of history before the next output.
    const size_t keep_from = (size_t) c->rpos >= RS_TAPS ? (size_t) c->rpos - RS_TAPS + 1 : 0;
    if (keep_from > 0) {
        memmove(c->rbuf, c->rbuf + 2 * keep_from, sizeof(float) * 2 * (c->rlen - keep_from));
        c->rlen -= keep_from, c->rpos -= (double) keep_from;
    }
}

/// The IQ of one SND frame to every decoder of the channel (wspr: false for the filling of lost frames, which the
/// WSPR tap counts itself).
static void feed(struct kiwi_ch *c, const float *iq, size_t frames, bool wspr) {
    if (wspr && c->wch) wspr_tap(c->wch, iq, frames);
    wf_feed_kiwi((int) (c - chs), iq, frames); // Console waterfall (only the channel being viewed)
#ifdef HAVE_CW
    struct cw_band *b = atomic_load(&c->cw);
    if (b) cw_band_push(b, iq, frames);
    struct ftx_band *f = atomic_load(&c->ftx);
    if (f) ftx_band_push(f, iq, frames);
    struct rtty_band *r = atomic_load(&c->rtty);
    if (r) rtty_band_push(r, iq, frames);
#endif
}

/// One connection, from sign-in until it drops or OctoSkim stops. Returns true if it was refused for good
/// (wrong password), false to try again.
static bool run_once(struct kiwi_ch *c) {
    char note[160] = "";
    atomic_store(&c->state, K_CONNECTING);
    const int fd = ws_open(k_host, k_port, note, sizeof(note));
    if (fd < 0) {
        set_note(c, "%s", note);
        return false;
    }
    c->fd = fd;
    // Until the receiver sends its channel rate, give it 30 s: a Web-888 setting up several channels at once can
    // take over 10 s to answer each (VE6KDX 28-Dec, 10 channels opened together). Then 10 s without IQ is a drop.
    sock_set_rcvtimeo(fd, 30000);
    ws_text(fd, "SET auth t=kiwi p=%s", k_pass_enc);
    unsigned char *buf = malloc(65536);
    float *iq = malloc(sizeof(float) * 2 * 16384);
    bool fatal = false, tuned = false;
    int rate = 0;
    int64_t last_ka = 0, last_st = 0, last_data = (int64_t) time(NULL);
    uint32_t last_seq = 0;
    bool seq_known = false;
    // Real-rate measurement: from 5 s after the first IQ (a fresh channel can start with a burst), against the PC clock.
    double t_m0 = 0, t_iq0 = 0, last_est = 0;
    uint64_t raw = 0;
    if (!c->rbuf) c->rbuf = malloc(sizeof(float) * 2 * (RS_TAPS + 16384 + 8));
    c->rlen = 0, c->rpos = RS_TAPS / 2 - 1;
    while (atomic_load(&running) && buf && iq) {
        const int64_t now = (int64_t) time(NULL);
        if (now - last_ka >= 5) ws_text(fd, "SET keepalive"), last_ka = now;
        if (c == &chs[0] && tuned && now - last_st >= 60) ws_text(fd, "SET STATS_UPD ch=0"), last_st = now;
        if (now - last_data > (tuned ? 20 : 35)) {
            set_note(c, "no data from the receiver for 20 s");
            break;
        }
        size_t len = 0;
        const int op = ws_read(fd, buf, 65535, &len);
        if (op < 0) { // closed, or 10 s without a byte (the IQ comes many times a second)
            if (atomic_load(&running))
                set_note(c, "%s", tuned ? "the receiver closed the connection or stopped sending" : "the receiver didn't answer within 30 s");
            break;
        }
        if (op == 8) {
            set_note(c, "the receiver closed the connection");
            break;
        }
        if (op == 9) continue; // ping: the Kiwi doesn't send them; ignore
        if (len < 3) continue;
        if (!memcmp(buf, "MSG", 3)) {
            buf[len] = '\0';
            const char *m = (const char *) buf + 4;
            const char *v;
            if ((v = strstr(m, "badp="))) {
                const int bp = atoi(v + 5);
                if (bp == 1) set_note(c, "the receiver refused the password (Web-888 page)"), fatal = true;
                else if (bp == 3) set_note(c, "the receiver doesn't allow connections from this computer's address"), fatal = true;
                else if (bp == 5)
                    set_note(c, "the receiver allows one connection per computer: set Admin > Network > \"Prevent multiple "
                                "connections from the same IP address\" to No");
                else if (bp) set_note(c, "the receiver is not ready (code %d)", bp);
                if (bp) break;
                continue;
            }
            if (!strncmp(m, "stats_cb=", 9)) { // the receiver's GPS (see kgps)
                int gt = -1, gg = -1, gf = -1, go = -1;
                double gc = 0;
                char gr[8] = "";
                if ((v = strstr(m, "\"gt\":"))) gt = atoi(v + 5);
                if ((v = strstr(m, "\"gg\":"))) gg = atoi(v + 5);
                if ((v = strstr(m, "\"gf\":"))) gf = atoi(v + 5);
                if ((v = strstr(m, "\"go\":"))) go = atoi(v + 5);
                if ((v = strstr(m, "\"gc\":"))) gc = atof(v + 5);
                if ((v = strstr(m, "\"gr\":\""))) {
                    size_t k = 0;
                    for (v += 6; k < 6 && isalnum((unsigned char) v[k]); ++k) gr[k] = v[k];
                    gr[k >= 4 ? k : 0] = '\0';
                }
                if (gt >= 0) {
                    pthread_mutex_lock(&lock);
                    kgps.track = gt, kgps.good = gg, kgps.fixes = gf, kgps.corr = go, kgps.clk = gc, kgps.t = now_s();
                    snprintf(kgps.grid, sizeof(kgps.grid), "%s", gr);
                    pthread_mutex_unlock(&lock);
                }
                continue;
            }
            if ((v = strstr(m, "too_busy="))) {
                set_note(c, "all %d channels of the receiver are in use", atoi(v + 9));
                break;
            }
            if ((v = strstr(m, "down="))) {
                set_note(c, "the receiver is down or being updated");
                break;
            }
            if (!rate && (v = strstr(m, "audio_rate="))) {
                rate = atoi(v + 11);
                if (rate < 12000 || rate > 96000 || rate % 12000) {
                    set_note(c, "unexpected channel rate %d Hz", rate);
                    fatal = true;
                    break;
                }
                atomic_store(&c->rate, rate);
                ws_text(fd, "SET AR OK in=%d out=48000", rate);
                ws_text(fd, "SET squelch=0 max=0");
                ws_text(fd, "SET genattn=0");
                ws_text(fd, "SET gen=0 mix=-1");
                ws_text(fd, "SET ident_user=OctoSkim");
                char left[48];
                c->centre = kiwi_centre(&c->p, rate, left, sizeof(left));
                pthread_mutex_lock(&lock);
                snprintf(c->left, sizeof(c->left), "%s", left);
                pthread_mutex_unlock(&lock);
                const int cut = (int) (rate * 0.47);
                ws_text(fd, "SET mod=iq low_cut=%d high_cut=%d freq=%.3f", -cut, cut, c->centre * 1000.0);
                ws_text(fd, "SET agc=0 hang=0 thresh=-100 slope=6 decay=1000 manGain=50");
                ws_text(fd, "SET compression=0");
                if (c->wch && (!c->wch->ddc || c->ddc_rate != rate || c->ddc_centre != c->centre)) {
                    // Only this thread feeds the channel, and the session frees the DDC after kiwi_stop().
                    struct ddc *old = c->wch->ddc;
                    c->wch->ddc = ddc_new(rate, (double) atomic_load(&c->wch->dial_hz) + 1500.0 - c->centre * 1e6);
                    ddc_free(old);
                    c->ddc_rate = rate, c->ddc_centre = c->centre;
                }
#ifdef HAVE_CW
                start_decoders(c, rate);
#endif
                tuned = true;
                sock_set_rcvtimeo(fd, 10000);
                fprintf(stderr, "[web-888 %sm] channel tuned to %.3f kHz, %d Hz IQ%s%s%s\n", c->p.band, c->centre * 1000.0,
                        rate, left[0] ? " (doesn't fit: " : "", left, left[0] ? ")" : "");
            }
            continue;
        }
        if (memcmp(buf, "SND", 3) != 0 || !tuned || len < 10) continue;
        const unsigned flags = buf[3];
        const uint32_t seq = (uint32_t) buf[4] | (uint32_t) buf[5] << 8 | (uint32_t) buf[6] << 16 | (uint32_t) buf[7] << 24;
        size_t off = 10;
        if (!(flags & SND_FLAG_MODE_IQ)) continue; // not IQ yet (just after tuning)
        off += 10; // GPS solution age, spare, GPS seconds and nanoseconds (OctoSkim times the IQ by the PC clock)
        if (len <= off) continue;
        const size_t frames = (len - off) / 4;
        if (!frames || frames > 16384) continue;
        if (seq_known && seq != last_seq + 1) {
            // Lost frames: keep the decoders' timing with silence of the same length.
            const uint32_t gap = seq - last_seq - 1;
            if (gap < 64) {
                memset(iq, 0, sizeof(float) * 2 * frames);
                for (uint32_t q = 0; q < gap; ++q) {
                    if (c->ratio != 1.0) { // through the resampler like the IQ around it
                        rs_feed(c, iq, frames, true);
                        continue;
                    }
                    if (c->wch) wspr_tap(c->wch, NULL, frames); // counted as lost, timed by the frame count
                    feed(c, iq, frames, false);
                }
            }
        }
        last_seq = seq, seq_known = true;
        const unsigned char *s = buf + off;
        const bool le = flags & SND_FLAG_LITTLE_ENDIAN;
        double pw = 0;
        for (size_t i = 0; i < 2 * frames; ++i) {
            const int16_t v = le ? (int16_t) (s[2 * i] | s[2 * i + 1] << 8) : (int16_t) (s[2 * i] << 8 | s[2 * i + 1]);
            iq[i] = v * (1.0f / 32768.0f);
            pw += (double) iq[i] * iq[i];
        }
        rs_feed(c, iq, frames, true);
        {
            const double tn = now_s();
            if (t_iq0 == 0) t_iq0 = tn;
            if (t_m0 == 0 && tn - t_iq0 >= 5) t_m0 = tn, raw = 0, last_est = tn;
            else if (t_m0 > 0) {
                raw += frames;
                // First estimate after 30 s, then every 30 s from all of it (packet jitter averages out: 0.3 % at 30 s,
                // 0.03 % after 5 min). Within 0.3 % of what it announced: taken as exact.
                if (tn - t_m0 >= 30 && tn - last_est >= 30) {
                    last_est = tn;
                    const double est = (double) raw / (tn - t_m0), r = est / rate;
                    const double old = c->ratio;
                    if (fabs(r - 1) > 0.003 && fabs(r - 1) < 0.1) {
                        if (fabs(r - c->ratio) > 0.0002) {
                            rs_table(r);
                            c->ratio = r;
                        }
                    } else if (fabs(r - 1) <= 0.003) c->ratio = 1.0;
                    atomic_store(&c->true_rate, llround(est));
                    // Logged when it starts or stops, or moves by 0.1 % (the estimate settles over the first minutes)
                    if ((c->ratio == 1.0) != (old == 1.0) || fabs(c->ratio - c->ratio_logged) > 0.001) {
                        c->ratio_logged = c->ratio;
                        fprintf(stderr, "[web-888 %sm] the receiver sends %.0f IQ samples a second, not the %d it announces (%+.2f %%)%s\n",
                                c->p.band, est, rate, (r - 1) * 100, c->ratio != 1.0 ? ": OctoSkim corrects it" : "");
                    }
                }
            }
        }
        pthread_mutex_lock(&lock);
        c->pwr_sum += pw / 2, c->pwr_n += (int64_t) frames;
        pthread_mutex_unlock(&lock);
        atomic_fetch_add(&c->frames, frames);
        if (atomic_load(&c->state) != K_RUNNING) {
            atomic_store(&c->state, K_RUNNING);
            c->connected_at = now;
            c->fails = 0;
            set_note(c, "%s", "");
            fprintf(stderr, "[web-888 %sm] IQ arriving\n", c->p.band);
        }
        last_data = now;
    }
    free(buf), free(iq);
    c->fd = -1;
    sock_close(fd);
#ifdef HAVE_CW
    stop_decoders(c);
#endif
    return fatal;
}

static void *ch_main(void *arg) {
    struct kiwi_ch *c = arg;
    while (atomic_load(&running)) {
        const bool fatal = run_once(c);
        if (!atomic_load(&running)) break;
        if (fatal) {
            atomic_store(&c->state, K_FAILED);
            pthread_mutex_lock(&lock);
            fprintf(stderr, "[web-888 %sm] stopped: %s\n", c->p.band, c->note);
            pthread_mutex_unlock(&lock);
            break;
        }
        atomic_store(&c->state, K_RETRY);
        c->reconnects++;
        const int wait = c->fails == 0 ? 5 : c->fails == 1 ? 15 : c->fails < 5 ? 30 : 60;
        c->fails++;
        pthread_mutex_lock(&lock);
        fprintf(stderr, "[web-888 %sm] %s; trying again in %d s\n", c->p.band, c->note[0] ? c->note : "connection lost", wait);
        pthread_mutex_unlock(&lock);
        sleep_while_running(wait);
    }
    return NULL;
}

void kiwi_start(const char *host, const char *password, const struct kiwi_plan *plans, int n, struct channel **wch) {
    kiwi_stop();
    if (!host || !host[0] || n <= 0) return;
    parse_host(host, k_host, sizeof(k_host), &k_port);
    set_pass(password);
    if (n > KIWI_MAX) n = KIWI_MAX;
    pthread_mutex_lock(&fc_lock);
    fc_n = fc_head = 0;
    memset(fc_kiwi, 0, sizeof(fc_kiwi)), memset(fc_flex, 0, sizeof(fc_flex));
    pthread_mutex_unlock(&fc_lock);
    tick_t = 0; // the next look starts counting the new channels' IQ afresh
    atomic_store(&running, true);
    for (int i = 0; i < n; ++i) {
        struct kiwi_ch *c = &chs[i];
        memset(c, 0, sizeof(*c));
        c->p = plans[i];
        c->wch = wch ? wch[i] : NULL;
        c->fd = -1;
        c->ratio = c->ratio_logged = 1.0;
        atomic_init(&c->level_cdb, INT32_MIN);
        c->started = pthread_create(&c->thr, NULL, ch_main, c) == 0;
        if (i < n - 1) sleep_ms(1500); // the receiver sets channels up one at a time, slowly on a Web-888
    }
    atomic_store(&nchs, n);
    st_started = pthread_create(&st_thr, NULL, status_main, NULL) == 0;
    fprintf(stderr, "[web-888] %d channel(s) on %s port %d\n", n, k_host, k_port);
}

void kiwi_stop(void) {
    const int n = atomic_load(&nchs);
    if (!n) return;
    atomic_store(&running, false);
    for (int i = 0; i < n; ++i) {
        struct kiwi_ch *c = &chs[i];
        if (c->fd >= 0) shutdown(c->fd, 2);
    }
    for (int i = 0; i < n; ++i)
        if (chs[i].started) pthread_join(chs[i].thr, NULL), chs[i].started = false;
    for (int i = 0; i < n; ++i) free(chs[i].rbuf), chs[i].rbuf = NULL;
    if (st_started) pthread_join(st_thr, NULL), st_started = false;
    atomic_store(&nchs, 0);
    fprintf(stderr, "[web-888] stopped\n");
}

int kiwi_count(void) { return atomic_load(&nchs); }

/// Measured IQ rate and level of every channel over the time since the last look (the Status page and the Console
/// poll every few seconds; either one keeps it going).
static void kiwi_measure(void) {
    static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mlock);
    const int n = atomic_load(&nchs);
    const double t = now_s();
    const double span = tick_t > 0 ? t - tick_t : 0;
    for (int i = 0; i < n; ++i) {
        struct kiwi_ch *c = &chs[i];
        const uint64_t fr = atomic_load(&c->frames);
        if (span == 0) atomic_store(&c->frames_prev, fr); // first look: count from now, not from the channel's start
        if (span >= 5) {
            atomic_store(&c->meas_rate, (int64_t) ((double) (fr - atomic_load(&c->frames_prev)) / span));
            atomic_store(&c->frames_prev, fr);
            pthread_mutex_lock(&lock);
            if (c->pwr_n > 0) atomic_store(&c->level_cdb, (int32_t) lround(1000.0 * log10(c->pwr_sum / (double) c->pwr_n + 1e-20)));
            c->pwr_sum = 0, c->pwr_n = 0;
            pthread_mutex_unlock(&lock);
        }
    }
    if (span >= 5 || tick_t == 0) tick_t = t;
    pthread_mutex_unlock(&mlock);
}

void kiwi_wf_json(struct jbuf *j) {
    jbuf_key(j, "kw");
    jbuf_raw(j, "[");
    kiwi_measure();
    const int n = atomic_load(&nchs);
    for (int i = 0; i < n; ++i) {
        const struct kiwi_ch *c = &chs[i];
        char modes[48];
        snprintf(modes, sizeof(modes), "%s%s%s%s%s%s%s", c->p.cw ? "CW " : "", c->p.rtty ? "RTTY " : "", c->p.w ? "WSPR " : "",
                 c->p.fw ? "FST4W " : "", c->p.fs ? "FST4 " : "", c->p.f8 ? "FT8 " : "", c->p.f4 ? "FT4 " : "");
        if (modes[0]) modes[strlen(modes) - 1] = 0;
        jbuf_item_begin(j);
        jbuf_kv_str(j, "band", c->p.band);
        jbuf_kv_num(j, "centre_mhz", c->centre, 6);
        jbuf_kv_int(j, "rate_set", atomic_load(&c->rate));
        jbuf_kv_str(j, "modes", modes);
        jbuf_kv_bool(j, "check", c->p.check);
        jbuf_kv_int(j, "rate_measured", atomic_load(&c->meas_rate)); // the Console's "IQ arriving" (0.39.1)
        if (atomic_load(&c->true_rate)) jbuf_kv_int(j, "true_rate", atomic_load(&c->true_rate));
        jbuf_kv_bool(j, "corrected", c->ratio != 1.0);
        const char l[2] = {c->wch ? c->wch->letter : 0, 0};
        jbuf_kv_str(j, "letter", l);
        jbuf_item_end(j);
    }
    jbuf_raw(j, "]");
}

bool kiwi_wf_view(int idx, int *rate, double *centre) {
    if (idx < 0 || idx >= atomic_load(&nchs)) return false;
    *rate = atomic_load(&chs[idx].rate), *centre = chs[idx].centre;
    return *rate > 0 && *centre > 0;
}

void kiwi_ftx_bands(struct jbuf *j) {
    const int n = atomic_load(&nchs);
    for (int i = 0; i < n; ++i) {
        const struct kiwi_ch *c = &chs[i];
        if (c->p.check || !(c->p.f8 || c->p.f4)) continue;
        const int di = dial_index(c->p.band);
        const double d8 = di >= 0 ? dials[di].ft8 : 0, d4 = di >= 0 ? dials[di].ft4 : 0;
        char d[64] = "";
        if (c->p.f8 && d8 > 0) snprintf(d, sizeof(d), "FT8 %.4f", d8);
        if (c->p.f4 && d4 > 0) {
            const size_t l = strlen(d);
            snprintf(d + l, sizeof(d) - l, "%sFT4 %.4f", l ? ", " : "", d4);
        }
        jbuf_item_begin(j);
        jbuf_kv_str(j, "band", c->p.band);
        jbuf_kv_str(j, "modes", d);
        jbuf_kv_str(j, "source", "web888");
        jbuf_kv_bool(j, "ok", atomic_load(&c->frames) > 0 && !strcmp(state_names[atomic_load(&c->state)], "running"));
        jbuf_item_end(j);
    }
}

void kiwi_json(struct jbuf *j) {
    jbuf_key(j, "kiwi");
    jbuf_raw(j, "{");
    const int n = atomic_load(&nchs);
    jbuf_kv_str(j, "host", n ? k_host : "");
    jbuf_kv_int(j, "port", k_port);
    pthread_mutex_lock(&lock);
    if (kst.chans) { // from the receiver's /status page (0.39.1)
        jbuf_kv_int(j, "rx_chans", kst.chans);
        if (kst.users >= 0) jbuf_kv_int(j, "users", kst.users);
        if (kst.gps_good >= 0) jbuf_kv_int(j, "gps_good", kst.gps_good);
        if (kst.fixes_min >= 0) jbuf_kv_int(j, "fixes_min", kst.fixes_min);
        if (kst.sw[0]) jbuf_kv_str(j, "sw", kst.sw);
        if (kst.has_ll) {
            jbuf_kv_num(j, "lat", kst.lat, 5);
            jbuf_kv_num(j, "lon", kst.lon, 5);
            jbuf_kv_int(j, "asl", kst.asl);
        }
    }
    if (kgps.t > 0 && now_s() - kgps.t < 300) {
        jbuf_kv_int(j, "gps_track", kgps.track);
        jbuf_kv_int(j, "gps_fixes", kgps.fixes);
        jbuf_kv_num(j, "gps_clk", kgps.clk, 6);
        jbuf_kv_int(j, "gps_corr", kgps.corr);
        if (kgps.grid[0]) jbuf_kv_str(j, "gps_grid", kgps.grid);
    }
    pthread_mutex_unlock(&lock);
    jbuf_key(j, "channels");
    jbuf_raw(j, "[");
    kiwi_measure();
    for (int i = 0; i < n; ++i) {
        struct kiwi_ch *c = &chs[i];
        jbuf_item_begin(j);
        jbuf_kv_str(j, "band", c->p.band);
        jbuf_kv_str(j, "state", state_names[atomic_load(&c->state)]);
        jbuf_kv_int(j, "rate", atomic_load(&c->rate));
        jbuf_kv_num(j, "centre_mhz", c->centre, 6);
        jbuf_kv_int(j, "rate_measured", atomic_load(&c->meas_rate));
        if (atomic_load(&c->true_rate)) jbuf_kv_int(j, "true_rate", atomic_load(&c->true_rate));
        jbuf_kv_bool(j, "corrected", c->ratio != 1.0);
        const int32_t cdb = atomic_load(&c->level_cdb);
        if (cdb != INT32_MIN) jbuf_kv_num(j, "level_dbfs", cdb / 100.0, 1);
        char modes[64] = "";
#ifdef HAVE_CW
        const char *fd = ftx_band_describe(atomic_load(&c->ftx));
        const bool wl = c->wch && c->wch->ddc;
        snprintf(modes, sizeof(modes), "%s%s%s%s%s%s%s%s", wl && !c->wch->no_wspr ? "WSPR " : "",
                 wl && c->wch->lf[1].period ? "FST4W " : "", wl && c->wch->lf[0].period ? "FST4 " : "", fd && strstr(fd, "FT8") ? "FT8 " : "",
                 fd && strstr(fd, "FT4") ? "FT4 " : "", atomic_load(&c->cw) ? "CW " : "", atomic_load(&c->rtty) ? "RTTY " : "",
                 c->p.check ? "(frequency check) " : "");
#endif
        if (modes[0]) modes[strlen(modes) - 1] = '\0';
        jbuf_kv_str(j, "modes", modes);
        pthread_mutex_lock(&lock);
        jbuf_kv_str(j, "note", c->note);
        jbuf_kv_str(j, "left_out", c->left);
        pthread_mutex_unlock(&lock);
        jbuf_kv_int(j, "reconnects", c->reconnects);
        jbuf_item_end(j);
    }
    jbuf_raw(j, "]");
    pthread_mutex_lock(&fc_lock);
    if (fc_n) {
        double v[FC_MATCH];
        memcpy(v, fc_ppb, sizeof(double) * (size_t) fc_n);
        qsort(v, (size_t) fc_n, sizeof(double), cmp_dbl);
        double mhz = 0;
        for (int i = 0; i < fc_n; ++i) mhz += fc_mhz[i];
        jbuf_key(j, "freq_check");
        jbuf_raw(j, "{");
        jbuf_kv_int(j, "matches", fc_n);
        jbuf_kv_num(j, "ppb", v[fc_n / 2], 0);
        jbuf_kv_num(j, "spread_ppb", v[(fc_n * 3) / 4] - v[fc_n / 4], 0);
        jbuf_kv_num(j, "mhz", mhz / fc_n, 3);
        jbuf_kv_int(j, "age_s", (int64_t) time(NULL) - fc_last);
        jbuf_raw(j, "}");
    }
    pthread_mutex_unlock(&fc_lock);
    jbuf_raw(j, "}");
}

// ---------- before the channels open ----------

int kiwi_probe(const char *host, const char *password, char *note, size_t nlen) {
    static char last[128];
    static int last_rate;
    char h[128];
    int port;
    parse_host(host, h, sizeof(h), &port);
    pthread_mutex_lock(&lock);
    kst.chans = 0; // another receiver, or this one changed
    kgps.t = 0;
    pthread_mutex_unlock(&lock);
    status_fetch(h, port);
    if (last_rate && !strcmp(last, host)) return last_rate;
    char tmp[160] = "";
    const int fd = ws_open(h, port, tmp, sizeof(tmp));
    if (fd < 0) {
        if (note) snprintf(note, nlen, "%s", tmp);
        return 0;
    }
    sock_set_rcvtimeo(fd, 15000);
    if (!atomic_load(&nchs)) set_pass(password);
    ws_text(fd, "SET auth t=kiwi p=%s", k_pass_enc);
    unsigned char *buf = malloc(65536);
    int rate = 0;
    const double t0 = now_s();
    while (buf && !rate && now_s() - t0 < 15) { // the receiver sends its MSG lines after the sign-in
        size_t len = 0;
        const int op = ws_read(fd, buf, 65535, &len);
        if (op < 0 || op == 8) break;
        if ((op != 1 && op != 2) || len < 4 || memcmp(buf, "MSG", 3)) continue; // a Web-888 sends its MSG lines as binary frames
        buf[len] = '\0';
        const char *v = strstr((const char *) buf, "audio_rate=");
        if (v) rate = atoi(v + 11);
        if (strstr((const char *) buf, "too_busy=") && note) snprintf(note, nlen, "all channels of the receiver are in use");
        if (strstr((const char *) buf, "badp=1") && note) snprintf(note, nlen, "the receiver refused the password");
    }
    free(buf);
    sock_close(fd);
    if (rate < 12000 || rate > 96000 || rate % 12000) rate = 0;
    if (rate) snprintf(last, sizeof(last), "%s", host), last_rate = rate;
    else if (note && !note[0]) snprintf(note, nlen, "%s didn't say its channel width", h);
    return rate;
}

/// True if the channel at centre c (MHz) reaches into [a, b].
static bool reaches(double c, int rate, double a, double b) {
    const double half = rate * 0.45 / 1e6;
    return b > c - half && a < c + half;
}

int kiwi_split(const struct kiwi_plan *in, int nin, int rate, struct kiwi_plan *out, int max, char *dropped, size_t dlen) {
    int n = 0;
    if (dropped && dlen) dropped[0] = '\0';
#define KS_ADD(P)                                                                                                     \
    do {                                                                                                              \
        if (n < max) out[n++] = (P);                                                                                  \
        else if (dropped && dlen)                                                                                     \
            snprintf(dropped + strlen(dropped), dlen - strlen(dropped), "%s%sm", dropped[0] ? ", " : "", (P).band);   \
    } while (0)
    for (int i = 0; i < nin; ++i) {
        const struct kiwi_plan *p = &in[i];
        struct kiwi_plan cur = *p;
        cur.w = cur.f8 = cur.f4 = cur.cw = cur.rtty = cur.fw = cur.fs = false;
        bool have = false;
        // WSPR (with FST4W and FST4 on 630/2200 m, which share its audio), FT8, FT4: as many in one channel as fit,
        // then another channel.
        for (int m = 0; m < 3; ++m) {
            const bool want = m == 0 ? p->w || p->fw || p->fs : m == 1 ? p->f8 : p->f4;
            if (!want) continue;
            struct kiwi_plan t = cur;
            if (m == 0) t.w = p->w, t.fw = p->fw, t.fs = p->fs;
            else if (m == 1) t.f8 = true;
            else t.f4 = true;
            char left[48];
            kiwi_centre(&t, rate, left, sizeof(left));
            if (!left[0]) cur = t, have = true;
            else {
                KS_ADD(cur);
                cur = *p;
                cur.w = m == 0 && p->w, cur.fw = m == 0 && p->fw, cur.fs = m == 0 && p->fs;
                cur.f8 = m == 1, cur.f4 = m == 2, cur.cw = cur.rtty = false;
            }
        }
        // CW and RTTY ride along where the channel reaches their segment, else get one of their own.
        bool cw = p->cw, rt = p->rtty;
#ifdef HAVE_CW
        double a, b;
        if (have) {
            const double c = kiwi_centre(&cur, rate, NULL, 0);
            if (cw && cw_band_segment(p->band, &a, &b) && reaches(c, rate, a, b)) cur.cw = true, cw = false;
            if (rt && rtty_band_segment(p->band, &a, &b) && reaches(c, rate, a, b)) cur.rtty = true, rt = false;
        }
#else
        (void) reaches;
#endif
        if (have) KS_ADD(cur);
        if (cw || rt) {
            struct kiwi_plan t = *p;
            t.w = t.f8 = t.f4 = t.fw = t.fs = false;
            t.cw = cw, t.rtty = rt;
#ifdef HAVE_CW
            if (cw && rt) { // one channel for both if it reaches the RTTY segment from the bottom of CW
                const double c = kiwi_centre(&t, rate, NULL, 0);
                if (!(rtty_band_segment(p->band, &a, &b) && reaches(c, rate, a, b))) {
                    t.rtty = false;
                    KS_ADD(t);
                    t.cw = false, t.rtty = true;
                }
            }
#endif
            KS_ADD(t);
        }
    }
#undef KS_ADD
    return n;
}
