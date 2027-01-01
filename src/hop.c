// SPDX-License-Identifier: GPL-3.0-or-later
/// @file hop.c
/// @brief Band hopping (0.41.0, GitHub issue #7): a band set's hopping slices go round their bands.
///
/// Decisions are made just before a 15 s boundary (FT8/FT4) or an even minute (WSPR), so the retune lands as the next
/// cycle or slot starts. A band is busy with 3 or more decodes in its last minute of decoded FT8/FT4 cycles (the four
/// cycles before the one ending now), or in its last decoded WSPR slot (the slot before the one ending now: that one
/// is still decoding). A quiet band is left as soon as that window lies wholly after the slice arrived: 75 s for
/// FT8/FT4, 4 minutes for WSPR. "Move on after" leaves even a busy band after that many minutes, unless "stay while
/// busy" is ticked. A band another receiver of the set already has is skipped.
#include "hop.h"
#include "platform.h"
#include "iq.h"
#include "json.h"
#include "ftx.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BUSY 3
#define RING 4096

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { int64_t dial_hz, slot; } ring[RING];
static unsigned rhead;

static struct {
    char plan[24];
    struct hopper cfg[MAX_HOP];
    int nhop;
    int idx[MAX_HOP];
    int64_t since[MAX_HOP];
    int busy[MAX_HOP]; // decodes in the last window, -1 = not known yet
    int moves[MAX_HOP];
} H;

void hop_note(int64_t dial_hz, int64_t slot) {
    pthread_mutex_lock(&lock);
    ring[rhead % RING].dial_hz = dial_hz;
    ring[rhead % RING].slot = slot;
    ++rhead;
    pthread_mutex_unlock(&lock);
}

/// Decodes heard with this dial in slots starting in [from, to). Caller holds lock.
static int count(double mhz, int64_t from, int64_t to) {
    const int64_t hz = llround(mhz * 1e6);
    int n = 0;
    const unsigned k = rhead < RING ? rhead : RING;
    for (unsigned i = 0; i < k; ++i) {
        const unsigned j = (rhead - 1 - i) % RING;
        if (ring[j].slot >= from && ring[j].slot < to && llabs(ring[j].dial_hz - hz) < 600) ++n;
    }
    return n;
}

/// "FT8", "FT4" or "WSPR" for a dial frequency.
static const char *mode_of_freq(double mhz) {
    char b[8];
    const int m = ftx_mode_for_dial(mhz, b, sizeof(b));
    return m == 8 ? "FT8" : m == 4 ? "FT4" : "WSPR";
}
static bool is_wspr(double mhz) { return !strcmp(mode_of_freq(mhz), "WSPR"); }

static bool band_taken(const struct plan *p, int self, const char *b);

/// Follow the band set: a new set (or new hopping slices) starts each at its first band.
static void sync_plan(const struct plan *p, int64_t now) {
    if (!strcmp(H.plan, p->name) && H.nhop == p->nhop && !memcmp(H.cfg, p->hop, sizeof(H.cfg))) return;
    snprintf(H.plan, sizeof(H.plan), "%s", p->name);
    H.nhop = p->nhop;
    memcpy(H.cfg, p->hop, sizeof(H.cfg));
    for (int h = 0; h < MAX_HOP; ++h) H.idx[h] = MAX_HOP_BANDS, H.since[h] = now, H.busy[h] = -1, H.moves[h] = 0;
    // each starts on its first band that no other receiver of the set has (the later ones see the earlier ones' picks; MAX_HOP_BANDS = not chosen yet)
    for (int h = 0; h < p->nhop; ++h) {
        int k = 0;
        while (k < p->hop[h].n - 1 && band_taken(p, h, iq_band_of(p->hop[h].mhz[k]))) ++k;
        H.idx[h] = k;
    }
}

void hop_effective(const struct plan *p, struct plan *out, const char *def_ant) {
    const char *da = def_ant && def_ant[0] ? def_ant : "ANT1";
    *out = *p;
    if (!p->nhop) return;
    pthread_mutex_lock(&lock);
    sync_plan(p, (int64_t) time(NULL));
    for (int h = 0; h < p->nhop && out->nfreqs < MAX_FREQS; ++h) {
        out->freqs[out->nfreqs] = p->hop[h].mhz[H.idx[h] % p->hop[h].n];
        // antennas: give every frequency one when the hopping slice names its own
        if (p->hop[h].ant[0] || out->nants) {
            while (out->nants < out->nfreqs) snprintf(out->ants[out->nants++], 8, "%s", da);
            snprintf(out->ants[out->nants++], 8, "%s", p->hop[h].ant[0] ? p->hop[h].ant : da);
        }
        ++out->nfreqs;
    }
    out->nhop = 0; // the engine sees plain slices
    pthread_mutex_unlock(&lock);
}

/// Is band b (iq band name) taken by the set's fixed frequencies, its CW bands or another hopping slice?
static bool band_taken(const struct plan *p, int self, const char *b) {
    if (!b) return false;
    for (int i = 0; i < p->nfreqs; ++i) {
        const char *x = iq_band_of(p->freqs[i]);
        if (x && !strcmp(x, b)) return true;
    }
    char cw[64];
    snprintf(cw, sizeof(cw), ",%s,", p->cw_bands);
    for (char *q = cw; *q; ++q)
        if (*q == '/') { // "20/ANT2" -> "20"
            char *e = q;
            while (*e && *e != ',') ++e;
            memmove(q, e, strlen(e) + 1);
        }
    char pat[16];
    snprintf(pat, sizeof(pat), ",%s,", b);
    if (strstr(cw, pat)) return true;
    for (int h = 0; h < p->nhop; ++h) {
        if (h == self || H.idx[h] >= MAX_HOP_BANDS) continue;
        const char *x = iq_band_of(p->hop[h].mhz[H.idx[h] % p->hop[h].n]);
        if (x && !strcmp(x, b)) return true;
    }
    return false;
}


bool hop_step(const struct plan *p, int64_t boundary) {
    if (!p->nhop) return false;
    bool changed = false;
    pthread_mutex_lock(&lock);
    sync_plan(p, boundary);
    for (int h = 0; h < p->nhop; ++h) {
        const struct hopper *x = &p->hop[h];
        const double cur = x->mhz[H.idx[h] % x->n];
        const bool wspr = is_wspr(cur);
        if (wspr && boundary % 120) continue; // WSPR moves only at an even minute
        int64_t from, to;
        if (wspr) from = boundary - 240, to = boundary - 120;
        else from = boundary - 75, to = boundary - 15;
        const bool known = from >= H.since[h];
        const int n = known ? count(cur, from, to) : -1;
        H.busy[h] = n;
        const bool busy = n >= BUSY;
        const int64_t stayed = boundary - H.since[h];
        // on a band another receiver of the set has (where it started, or the set changed): leave it at once
        const bool dup = band_taken(p, h, iq_band_of(cur));
        bool move = dup || (known && !busy);
        if (x->move_min > 0 && stayed >= (int64_t) x->move_min * 60 - 1 && !(x->stay && busy)) move = true;
        if (!move) continue;
        // the next band that no other receiver of the set has; none free: stay where it is
        int k = H.idx[h] % x->n;
        bool found = false;
        for (int tries = 0; tries < x->n - 1 && !found; ++tries) {
            k = (k + 1) % x->n;
            found = !band_taken(p, h, iq_band_of(x->mhz[k]));
        }
        if (!found) continue;
        const char *from_b = iq_band_of(cur), *to_b = iq_band_of(x->mhz[k]);
        fprintf(stderr, "[hop] %s hopping slice %d: %sm -> %sm (%s after %lld s)\n", mode_of_freq(cur), h + 1,
                from_b ? from_b : "?", to_b ? to_b : "?", dup ? "another receiver has it" : known && !busy ? "quiet" : "time to move on", (long long) stayed);
        H.idx[h] = k;
        H.since[h] = boundary;
        H.busy[h] = -1;
        ++H.moves[h];
        changed = true;
    }
    pthread_mutex_unlock(&lock);
    return changed;
}

void hop_json(struct jbuf *j) {
    pthread_mutex_lock(&lock);
    jbuf_key(j, "hop");
    jbuf_raw(j, "[");
    for (int h = 0; h < H.nhop; ++h) {
        const struct hopper *x = &H.cfg[h];
        const double cur = x->mhz[H.idx[h] % x->n];
        jbuf_item_begin(j);
        jbuf_kv_str(j, "plan", H.plan);
        const char *m = mode_of_freq(cur), *b = iq_band_of(cur);
        jbuf_kv_str(j, "mode", m ? m : "");
        jbuf_kv_str(j, "band", b ? b : "");
        jbuf_kv_num(j, "mhz", cur, 6);
        jbuf_kv_int(j, "i", H.idx[h] % x->n);
        jbuf_kv_int(j, "n", x->n);
        jbuf_kv_int(j, "since", (long long) H.since[h]);
        jbuf_kv_int(j, "busy", H.busy[h]);
        jbuf_kv_int(j, "moves", H.moves[h]);
        jbuf_kv_int(j, "move_min", x->move_min);
        jbuf_kv_bool(j, "stay", x->stay);
        jbuf_item_end(j);
    }
    jbuf_raw(j, "]");
    pthread_mutex_unlock(&lock);
}
