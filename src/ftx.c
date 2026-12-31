// FT8 / FT4 decoding from a DAX IQ stream. See ftx.h.
//
// The UDP thread only copies IQ into a ring and keeps the PC time of the ring's sample 0 (smallest arrival delay,
// like the WSPR audio). The band's thread waits for each 7.5 s slot to be complete, takes one FFT of the slot's IQ,
// moves the 6 kHz above each mode's dial frequency down to 0 Hz and inverse-transforms it to 12 kHz real USB audio
// (a brick-wall filter in the frequency domain), then runs ft8_lib on it: FT4 on every 7.5 s slot, FT8 on every 15 s.
#include "prio.h"
#include "ftx.h"

#include <fftw3.h>

#include "decoder_fst4.h" // WSJT-X's FT8/FT4 decoders (0.34.0)
#include "wsprd.h"        // wsprd_fftw_lock
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>


#include <common/monitor.h>
#include <ft8/decode.h>
#include <ft8/message.h>

#define AUDIO_RATE 12000
#define RING_SECONDS 12
#define MAX_CAND 140
#define MAX_DECODED 60
#define LDPC_ITER 25
#define MIN_SCORE 10
#define NWIDE 4      // windows off the usual frequency per band and cycle (0.41.0)
#define MAX_EXTRA 8  // typed extra frequencies
#define CELL_HZ 6.25

static const struct {
    const char *band;
    double ft8, ft4; // dial MHz, 0 = none
} dials[] = {
    {"160", 1.840, 0},     {"80", 3.573, 3.575},  {"60", 5.357, 0},       {"40", 7.074, 7.0475},
    {"30", 10.136, 10.140}, {"20", 14.074, 14.080}, {"17", 18.100, 18.104}, {"15", 21.074, 21.140},
    {"12", 24.915, 24.919}, {"10", 28.074, 28.180}, {"6", 50.313, 50.318},
};

// ---------- callsign hash table (one per mode and band; ft8_lib's interface has no user pointer) ----------
#define HT_SIZE 256
struct hashtab {
    char call[HT_SIZE][12];
    uint32_t hash[HT_SIZE]; // 8 MSBs age, 22 LSBs hash
};
static _Thread_local struct hashtab *cur_ht;

static void ht_age(struct hashtab *h) {
    for (int i = 0; i < HT_SIZE; ++i) {
        if (!h->call[i][0]) continue;
        const uint32_t age = h->hash[i] >> 24;
        if (age > 40) h->call[i][0] = 0, h->hash[i] = 0;
        else h->hash[i] = ((age + 1) << 24) | (h->hash[i] & 0x3FFFFFu);
    }
}
static void ht_add(const char *call, uint32_t hash) {
    struct hashtab *h = cur_ht;
    if (!h) return;
    int idx = (int) ((((hash >> 12) & 0x3FFu) * 23) % HT_SIZE);
    for (int n = 0; n < HT_SIZE && h->call[idx][0]; ++n) {
        if ((h->hash[idx] & 0x3FFFFFu) == hash && strcmp(h->call[idx], call) == 0) {
            h->hash[idx] &= 0x3FFFFFu; // seen again: age 0
            return;
        }
        idx = (idx + 1) % HT_SIZE;
    }
    snprintf(h->call[idx], sizeof(h->call[idx]), "%s", call);
    h->hash[idx] = hash & 0x3FFFFFu;
}
static bool ht_lookup(ftx_callsign_hash_type_t type, uint32_t hash, char *call) {
    struct hashtab *h = cur_ht;
    call[0] = 0;
    if (!h) return false;
    const int shift = type == FTX_CALLSIGN_HASH_10_BITS ? 12 : type == FTX_CALLSIGN_HASH_12_BITS ? 10 : 0;
    int idx = (int) ((((hash << shift) >> 12 & 0x3FFu) * 23) % HT_SIZE);
    for (int n = 0; n < HT_SIZE && h->call[idx][0]; ++n) {
        if (((h->hash[idx] & 0x3FFFFFu) >> shift) == hash) {
            strcpy(call, h->call[idx]);
            return true;
        }
        idx = (idx + 1) % HT_SIZE;
    }
    return false;
}
static ftx_callsign_hash_interface_t hash_if = {.lookup_hash = ht_lookup, .save_hash = ht_add};

// ---------- band ----------
struct ftx_mode {
    bool on;
    ftx_protocol_t proto;
    const char *name;
    double dial_mhz;
    struct hashtab ht;
    monitor_t mon;
    int wctx; // WSJT-X decoder: this band's FT8 a7 tables
};

struct ftx_band {
    char band[8];
    double centre_mhz;
    int rate;
    ftx_decode_cb cb;
    void *user;
    char desc[200];
    struct ftx_mode mode[2]; // FT8, FT4

    // ring of interleaved IQ, indexed by absolute frame number
    float *ring;
    size_t ring_frames;
    _Atomic uint64_t wr;
    _Atomic uint64_t off_bits; // double: PC time of frame 0 (UDP thread writes)
    double off;                // UDP thread's copy
    bool off_set;

    // worker
    pthread_t thr;
    _Atomic bool run;
    size_t L;            // IQ frames in 7.5 s
    fftwf_complex *slot; // 2 x 7.5 s of IQ
    fftwf_complex *spec;
    fftwf_plan fwd4, fwd8;
    float *audio;          // up to 15 s of 12 kHz audio
    fftwf_complex *aspec;  // its half spectrum
    fftwf_plan inv4, inv8;

    // 0.41.0: windows off the usual frequencies. xm[0..NWIDE) are picked each FT8 cycle from the spectrum (wide);
    // xm[NWIDE..NWIDE+nextra) are the typed extra frequencies covered by this stream.
    bool wide;
    int nwide, nextra; // windows in use this cycle; typed extras
    struct ftx_mode xm[NWIDE + MAX_EXTRA];
    int wctx_wide;           // one a7-free decoder context for the moving windows
    double lo_mhz, hi_mhz;   // the part of the stream a window may use (90%)
    float *cell;             // power per 6.25 Hz across lo..hi
    float *cell_sorted;
    size_t ncell;
};

static pthread_mutex_t plan_lock = PTHREAD_MUTEX_INITIALIZER; // FFTW planning isn't thread-safe

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long) (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double) ts.tv_sec + ts.tv_nsec / 1e9;
}

static void push_at(struct ftx_band *b, const float *iq, size_t frames, double t_first);

void ftx_band_push(struct ftx_band *b, const float *iq, size_t frames) { push_at(b, iq, frames, -1.0); }
void ftx_band_push_timed(struct ftx_band *b, const float *iq, size_t frames, double t_first) {
    push_at(b, iq, frames, t_first);
}

static void push_at(struct ftx_band *b, const float *iq, size_t frames, double t_first) {
    if (!b || frames == 0) return;
    const uint64_t wr = atomic_load(&b->wr);
    for (size_t i = 0; i < frames; ++i) {
        const size_t p = (size_t) ((wr + i) % b->ring_frames);
        b->ring[2 * p] = iq[2 * i];
        b->ring[2 * p + 1] = iq[2 * i + 1];
    }
    const uint64_t end = wr + frames;
    // PC time of frame 0: arrival time minus the frames before it. Follow the smallest (least network delay),
    // creeping up 1 ms per second so clock drift between radio and PC is followed; restart on a big jump.
    const double d = t_first >= 0 ? t_first - (double) wr / b->rate : now_s() - (double) end / b->rate;
    if (!b->off_set || fabs(d - b->off) > 1.0) {
        b->off = d;
        b->off_set = true;
    } else {
        b->off = fmin(b->off + 0.001 * (double) frames / b->rate, d);
    }
    uint64_t bits;
    memcpy(&bits, &b->off, sizeof(bits));
    atomic_store(&b->off_bits, bits);
    atomic_store(&b->wr, end);
}

/// Rough SNR in 2500 Hz, WSJT-X style: strongest tone per symbol against the waterfall's median bin.
static int estimate_snr(const ftx_waterfall_t *wf, const ftx_candidate_t *c, int median) {
    const int nn = wf->protocol == FTX_PROTOCOL_FT4 ? FT4_NN : FT8_NN, tones = wf->protocol == FTX_PROTOCOL_FT4 ? 4 : 8;
    const int base = c->time_offset * wf->block_stride + c->time_sub * wf->freq_osr * wf->num_bins +
                     c->freq_sub * wf->num_bins + c->freq_offset;
    double sig = 0.0;
    int n = 0;
    for (int s = 0; s < nn; ++s) {
        const int blk = c->time_offset + s;
        if (blk < 0 || blk >= wf->num_blocks) continue;
        int best = 0;
        for (int k = 0; k < tones; ++k) {
            const int bin = c->freq_offset + k;
            if (bin < 0 || bin >= wf->num_bins) continue;
            const int v = WF_ELEM_MAG_INT(wf->mag[base + s * wf->block_stride + k]);
            if (v > best) best = v;
        }
        sig += pow(10.0, (best * 0.5 - 120.0) / 10.0);
        ++n;
    }
    if (n == 0) return -30;
    const double noise = pow(10.0, (median * 0.5 - 120.0) / 10.0);
    const double ratio = sig / n / noise - 1.0;
    int snr = (int) lrint(10.0 * log10(ratio > 1e-3 ? ratio : 1e-3) - 26.0); // 6.25 Hz bin -> 2500 Hz
    return snr < -30 ? -30 : snr > 40 ? 40 : snr;
}

/// Sender, grid and CQ from a decoded message, via ft8_lib's field types.
static void parse_fields(const char *text, const ftx_message_offsets_t *off, char *call, size_t calln, char *grid,
                         size_t gridn, bool *cq) {
    call[0] = grid[0] = 0;
    *cq = strncmp(text, "CQ ", 3) == 0;
    for (int i = 0; i < FTX_MAX_MESSAGE_FIELDS && off->offsets[i] >= 0; ++i) {
        const char *f = text + off->offsets[i];
        const size_t len = strcspn(f, " ");
        if (i == 1 && off->types[i] == FTX_FIELD_CALL) {
            const char *s = f;
            size_t l = len;
            if (l >= 2 && s[0] == '<' && s[l - 1] == '>') ++s, l -= 2; // a call known only by its hash
            snprintf(call, calln, "%.*s", (int) l, s);
            if (strcmp(call, "...") == 0) call[0] = 0;
        }
        if (off->types[i] == FTX_FIELD_GRID && len == 4 && strncmp(f, "RR73", 4) != 0) snprintf(grid, gridn, "%.*s", (int) len, f);
    }
}

/// How one window is decoded: its dial (fixed when queued; a moving window's mode changes the next cycle), whether
/// it's off the usual frequency, the deepest decode and AP.
struct dopt {
    double dial;
    bool off;
    int maxd;
    bool ap;
};

// Decodes of the band's windows in the last cycles, so a signal that two windows both reach is reported once.
#define SEEN_N 512
static struct {
    const void *b;
    int64_t slot;
    uint32_t h;
    int hz;
} seen_ring[SEEN_N];
static int seen_head;
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t text_hash(const char *t) {
    uint32_t h = 2166136261u;
    for (; *t; ++t) h = (h ^ (uint8_t) *t) * 16777619u;
    return h;
}
/// True if this band already reported this message this slot within 200 Hz; else notes it.
static bool seen_before(const struct ftx_band *b, int64_t slot, const char *text, double mhz) {
    const uint32_t h = text_hash(text);
    const int hz = (int) lrint(fmod(mhz * 1e6, 1e7));
    pthread_mutex_lock(&seen_lock);
    for (int i = 0; i < SEEN_N; ++i)
        if (seen_ring[i].b == b && seen_ring[i].slot == slot && seen_ring[i].h == h && abs(seen_ring[i].hz - hz) < 200) {
            pthread_mutex_unlock(&seen_lock);
            return true;
        }
    seen_ring[seen_head].b = b, seen_ring[seen_head].slot = slot, seen_ring[seen_head].h = h, seen_ring[seen_head].hz = hz;
    seen_head = (seen_head + 1) % SEEN_N;
    pthread_mutex_unlock(&seen_lock);
    return false;
}

#ifdef HAVE_WSJTX_FTX
static int decode_wsjtx(struct ftx_band *b, struct ftx_mode *m, const float *audio, size_t n, int64_t slot,
                        const struct dopt *o);
#endif

static int decode_audio(struct ftx_band *b, struct ftx_mode *m, const float *audio, size_t n, int64_t slot,
                        const struct dopt *o) {
#ifdef HAVE_WSJTX_FTX
    static int use_ftlib = -1; // OCTOSKIM_FTLIB=1: the old ft8_lib decoder, for comparisons
    if (use_ftlib < 0) use_ftlib = getenv("OCTOSKIM_FTLIB") != NULL;
    if (!use_ftlib) return decode_wsjtx(b, m, audio, n, slot, o);
#endif
    monitor_reset(&m->mon);
    for (size_t pos = 0; pos + (size_t) m->mon.block_size <= n; pos += (size_t) m->mon.block_size)
        monitor_process(&m->mon, audio + pos);
    const ftx_waterfall_t *wf = &m->mon.wf;

    // median waterfall level (noise)
    int median = 0;
    {
        static _Thread_local uint32_t hist[256];
        memset(hist, 0, sizeof(hist));
        const size_t total = (size_t) wf->num_blocks * wf->block_stride;
        for (size_t i = 0; i < total; ++i) hist[WF_ELEM_MAG_INT(wf->mag[i]) & 0xFF]++;
        size_t acc = 0;
        while (median < 255 && (acc += hist[median]) < total / 2) ++median;
    }

    static _Thread_local ftx_candidate_t cand[MAX_CAND];
    const int ncand = ftx_find_candidates(wf, MAX_CAND, cand, MIN_SCORE);
    static _Thread_local ftx_message_t seen[MAX_DECODED];
    int nseen = 0;
    cur_ht = &m->ht;
    for (int i = 0; i < ncand && nseen < MAX_DECODED; ++i) {
        ftx_message_t msg;
        ftx_decode_status_t st;
        if (!ftx_decode_candidate(wf, &cand[i], LDPC_ITER, &msg, &st)) continue;
        bool dup = false;
        for (int k = 0; k < nseen && !dup; ++k) dup = memcmp(seen[k].payload, msg.payload, sizeof(msg.payload)) == 0;
        if (dup) continue;
        seen[nseen++] = msg;
        char text[FTX_MAX_MESSAGE_LENGTH];
        ftx_message_offsets_t off;
        memset(&off, 0xFF, sizeof(off));
        if (ftx_message_decode(&msg, &hash_if, text, &off) != FTX_MESSAGE_RC_OK) continue;
        const float hz = (m->mon.min_bin + cand[i].freq_offset + (float) cand[i].freq_sub / wf->freq_osr) /
                         m->mon.symbol_period;
        const float t = (cand[i].time_offset + (float) cand[i].time_sub / wf->time_osr) * m->mon.symbol_period;
        char call[16], grid[8];
        bool cq;
        parse_fields(text, &off, call, sizeof(call), grid, sizeof(grid), &cq);
        const struct ftx_decode d = {
            .band = b->band, .mode = m->name, .slot = slot, .freq_mhz = o->dial + hz / 1e6,
            .audio_hz = (int) lrintf(hz), .snr_db = estimate_snr(wf, &cand[i], median), .dt_s = t - 0.5,
            .text = text, .call = call, .grid = grid, .cq = cq, .off = o->off,
        };
        if (b->wide || b->nextra) {
            if (seen_before(b, slot, text, d.freq_mhz)) continue;
        }
        b->cb(&d, b->user);
    }
    if (getenv("FTX_DEBUG")) {
        double rms = 0;
        for (size_t i = 0; i < n; ++i) rms += (double) audio[i] * audio[i];
        fprintf(stderr, "[ft8 %sm] %s slot %lld: %d candidates, %d decoded, audio rms %.2e, median %d\n", b->band, m->name,
                (long long) slot, ncand, nseen, sqrt(rms / (double) n), median);
    }
    ht_age(&m->ht);
    cur_ht = NULL;
    return nseen;
}

#ifdef HAVE_WSJTX_FTX
/// Sender, grid and CQ from a message as WSJT-X prints it: "CQ K1ABC FN42", "CQ POTA K1ABC FN42", "W9XYZ K1ABC -07",
/// "W9XYZ <K1ABC> RR73", "K1ABC RR73; W9XYZ <KH1/KH7Z> -08" (DXpedition: the sender is the call in brackets).
static void parse_text(const char *text, char *call, size_t calln, char *grid, size_t gridn, bool *cq) {
    char w[8][16];
    int nw = 0;
    call[0] = grid[0] = 0;
    *cq = false;
    for (const char *p = text; *p && nw < 8;) {
        while (*p == ' ') ++p;
        if (!*p) break;
        const size_t l = strcspn(p, " ");
        snprintf(w[nw++], sizeof(w[0]), "%.*s", (int) (l < 15 ? l : 15), p);
        p += l;
    }
    if (nw == 0) return;
    int ic = -1, ig = -1;
    if (strchr(text, ';')) { // DXpedition mode: the Fox is the bracketed call
        for (int i = 0; i < nw; ++i)
            if (w[i][0] == '<') ic = i;
    } else if (!strcmp(w[0], "CQ")) {
        *cq = true;
        // "CQ K1ABC FN42" or "CQ DX K1ABC FN42" (a word of letters only, or 3 digits, between CQ and the call)
        ic = 1;
        if (nw >= 3) {
            bool word = true;
            for (const char *c = w[1]; *c; ++c) word &= (*c >= 'A' && *c <= 'Z');
            const bool num = strlen(w[1]) == 3 && w[1][0] >= '0' && w[1][0] <= '9';
            if (word || num) ic = 2;
        }
        ig = ic + 1;
    } else if (nw >= 2) {
        ic = 1;
        ig = 2;
    }
    if (ic >= 0 && ic < nw) {
        const char *c = w[ic];
        size_t l = strlen(c);
        if (l >= 2 && c[0] == '<' && c[l - 1] == '>') ++c, l -= 2;
        snprintf(call, calln, "%.*s", (int) l, c);
        if (!strcmp(call, "...")) call[0] = 0;
    }
    if (ig >= 0 && ig < nw) {
        const char *g = w[ig];
        if (strlen(g) == 4 && g[0] >= 'A' && g[0] <= 'R' && g[1] >= 'A' && g[1] <= 'R' && g[2] >= '0' && g[2] <= '9' &&
            g[3] >= '0' && g[3] <= '9' && strcmp(g, "RR73") != 0)
            snprintf(grid, gridn, "%s", g);
    }
}

/// The same audio through WSJT-X 3.0.1's decoder (0.34.0): about three times the decodes of ft8_lib on VE6KDX's
/// 20 m recordings (21 against 7, identical to WSJT-X's own list).
static int decode_wsjtx(struct ftx_band *b, struct ftx_mode *m, const float *audio, size_t n, int64_t slot,
                        const struct dopt *o) {
    static _Thread_local struct wsjtx_ftx_result res[200];
    int *ctx = m >= b->xm && m < b->xm + NWIDE ? &b->wctx_wide : &m->wctx;
    if (!*ctx) *ctx = wsjtx_ftx_ctx_new();
    const int nr = m->proto == FTX_PROTOCOL_FT8 ? wsjtx_ft8_decode_ex(audio, n, *ctx, slot, res, 200, o->maxd, o->ap)
                                                 : wsjtx_ft4_decode_ex(audio, n, slot, res, 200, o->maxd, o->ap);
    int kept = 0;
    for (int i = 0; i < nr; ++i) {
        const struct wsjtx_ftx_result *r = &res[i];
        if (r->nap != 0 && r->qual < 0.17f) continue; // WSJT-X shows these with "?": not reported
        char call[16], grid[8];
        bool cq;
        parse_text(r->msg, call, sizeof(call), grid, sizeof(grid), &cq);
        const struct ftx_decode d = {
            .band = b->band, .mode = m->name, .slot = slot, .freq_mhz = o->dial + r->audio_hz / 1e6,
            .audio_hz = (int) lrint(r->audio_hz), .snr_db = r->snr_db, .dt_s = r->dt_s,
            .text = r->msg, .call = call, .grid = grid, .cq = cq, .off = o->off,
        };
        if ((b->wide || b->nextra) && seen_before(b, slot, r->msg, d.freq_mhz)) continue;
        b->cb(&d, b->user);
        ++kept;
    }
    if (getenv("FTX_DEBUG"))
        fprintf(stderr, "[ft8 %sm] %s %.4f slot %lld: WSJT-X decoder, %d decoded (%d kept)\n", b->band, m->name,
                o->dial, (long long) slot, nr, kept);
    return kept;
}
#endif

#ifdef HAVE_WSJTX_FTX
// ---------- decode queue for the IQ bands (0.34.0) ----------
//
// WSJT-X's decoder is one for all bands and takes about a second per band and cycle (more on a busy band), while a
// band's thread must take each 7.5 s chunk out of its 12 s ring within 4.5 s. So the band threads only make the audio
// and queue it; one worker decodes in order. A band decoded late runs at a lower depth (decoder_fst4.c).
struct dec_job {
    struct ftx_band *b;
    struct ftx_mode *m;
    float *audio;
    size_t n;
    int64_t slot;
    struct dopt o;
    bool low; // a window found off the usual frequency: after the others, and dropped when the PC is behind
    struct dec_job *next;
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER, q_idle = PTHREAD_COND_INITIALIZER;
static struct dec_job *q_head, *q_tail;
static int q_len;
static struct ftx_band *q_busy; // the band being decoded now
static bool q_started;

static void *q_main(void *arg) {
    decoder_thread_priority();
    (void) arg;
    pthread_mutex_lock(&q_lock);
    for (;;) {
        while (!q_head) pthread_cond_wait(&q_cond, &q_lock);
        struct dec_job *j = q_head;
        q_head = j->next;
        if (!q_head) q_tail = NULL;
        q_len--;
        q_busy = j->b;
        pthread_mutex_unlock(&q_lock);
        const double period = j->m->proto == FTX_PROTOCOL_FT4 ? 7.5 : 15.0;
        const double late = now_s() - ((double) j->slot + period);
        if (j->low && late > 7.0 && late < 60.0) { // a replayed recording is "late" by much more: decode those
            static double said;
            static long skipped;
            skipped++;
            if (now_s() - said > 600) {
                fprintf(stderr, "[ft8] the PC is behind: %ld windows off the usual frequencies left out so far\n", skipped);
                said = now_s();
            }
        } else decode_audio(j->b, j->m, j->audio, j->n, j->slot, &j->o);
        free(j->audio);
        free(j);
        pthread_mutex_lock(&q_lock);
        q_busy = NULL;
        pthread_cond_broadcast(&q_idle);
    }
    return NULL;
}

/// Queues a copy of the audio for the worker. False if it couldn't (decode it here instead).
static bool queue_decode(struct ftx_band *b, struct ftx_mode *m, const float *audio, size_t n, int64_t slot,
                         const struct dopt *o, bool low) {
    static int use_ftlib = -1;
    if (use_ftlib < 0) use_ftlib = getenv("OCTOSKIM_FTLIB") != NULL;
    if (use_ftlib) return false;
    struct dec_job *j = calloc(1, sizeof(*j));
    if (!j || !(j->audio = malloc(n * sizeof(float)))) {
        free(j);
        return false;
    }
    memcpy(j->audio, audio, n * sizeof(float));
    j->b = b, j->m = m, j->n = n, j->slot = slot, j->o = *o, j->low = low;
    pthread_mutex_lock(&q_lock);
    if (!q_started) {
        pthread_t t;
        q_started = pthread_create(&t, NULL, q_main, NULL) == 0;
        if (q_started) pthread_detach(t);
        else {
            pthread_mutex_unlock(&q_lock);
            free(j->audio);
            free(j);
            return false;
        }
    }
    // More than a minute of work waiting: drop the oldest job rather than fall further behind.
    while (q_len >= 24 && q_head) {
        struct dec_job *o = q_head;
        q_head = o->next;
        if (!q_head) q_tail = NULL;
        q_len--;
        fprintf(stderr, "[ft8 %sm] decoder too far behind: %s cycle %lld skipped\n", o->b->band, o->m->name,
                (long long) o->slot);
        free(o->audio);
        free(o);
    }
    if (!low) { // ahead of the low-priority windows already waiting
        struct dec_job **pp = &q_head;
        while (*pp && !(*pp)->low) pp = &(*pp)->next;
        j->next = *pp;
        *pp = j;
        if (!j->next) q_tail = j;
    } else {
        if (q_tail) q_tail->next = j;
        else q_head = j;
        q_tail = j;
    }
    q_len++;
    pthread_cond_signal(&q_cond);
    pthread_mutex_unlock(&q_lock);
    return true;
}

/// Drops the band's queued jobs and waits until the worker isn't decoding it (before the band is freed).
static void queue_forget(struct ftx_band *b) {
    pthread_mutex_lock(&q_lock);
    struct dec_job **pp = &q_head, *last = NULL;
    while (*pp) {
        struct dec_job *j = *pp;
        if (j->b == b) {
            *pp = j->next;
            q_len--;
            free(j->audio);
            free(j);
        } else {
            last = j;
            pp = &j->next;
        }
    }
    q_tail = last;
    while (q_busy == b) pthread_cond_wait(&q_idle, &q_lock);
    pthread_mutex_unlock(&q_lock);
}

/// Replays (ftx_replay) end before the worker has finished: wait for an empty queue.
void ftx_queue_drain(void) {
    pthread_mutex_lock(&q_lock);
    while (q_head || q_busy) pthread_cond_wait(&q_idle, &q_lock);
    pthread_mutex_unlock(&q_lock);
}
#else
void ftx_queue_drain(void) {}
#endif

/// IQ slot spectrum (in b->spec, length Lfft) -> 12 kHz audio of the 6 kHz above dial_mhz -> decode.
static void slot_to_audio(struct ftx_band *b, struct ftx_mode *m, size_t Lfft, double secs, fftwf_plan inv,
                          int64_t slot, const struct dopt *o, bool low) {
    const size_t M = (size_t) lrint(AUDIO_RATE * secs); // audio samples
    const double bin_hz = (double) b->rate / (double) Lfft;
    const long k0 = lrint((o->dial - b->centre_mhz) * 1e6 / bin_hz); // IQ bin of the dial frequency
    const float scale = 1.0f / (float) Lfft;
    for (size_t k = 0; k <= M / 2; ++k) {
        long src = k0 + (long) k;
        if (src < 0) src += (long) Lfft;
        if (src < 0 || src >= (long) Lfft) {
            b->aspec[k][0] = b->aspec[k][1] = 0;
            continue;
        }
        b->aspec[k][0] = b->spec[src][0] * scale;
        b->aspec[k][1] = b->spec[src][1] * scale;
    }
    b->aspec[0][1] = 0; // DC and Nyquist are real
    b->aspec[M / 2][1] = 0;
    fftwf_execute_dft_c2r(inv, b->aspec, b->audio);
#ifdef HAVE_WSJTX_FTX
    if (queue_decode(b, m, b->audio, M, slot, o, low)) return;
#else
    (void) low;
#endif
    decode_audio(b, m, b->audio, M, slot, o);
}


// ---------- windows off the usual frequencies (0.41.0) ----------

static pthread_mutex_t extra_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { double mhz; int mode; } extra[MAX_EXTRA];
static int nextra_cfg;

static void parse_extra(const char *list) {
    int n = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", list ? list : "");
    for (char *save = NULL, *t = strtok_r(buf, ", ;", &save); t; t = strtok_r(NULL, ", ;", &save)) {
        char *end;
        const double mhz = strtod(t, &end);
        int mode = 8;
        if (*end == '/') {
            const char *m = end + 1;
            if (!strcasecmp(m, "4") || !strcasecmp(m, "FT4")) mode = 4;
            else if (strcasecmp(m, "8") && strcasecmp(m, "FT8")) continue;
        } else if (*end) continue;
        if (mhz < 1.0 || mhz > 60.0 || n >= MAX_EXTRA) continue;
        extra[n].mhz = mhz, extra[n].mode = mode;
        n++;
    }
    nextra_cfg = n;
}

void ftx_extra_config(const char *list) {
    pthread_mutex_lock(&extra_lock);
    parse_extra(list);
    pthread_mutex_unlock(&extra_lock);
}

static bool window_fits(double dial, double centre_mhz, int rate) {
    const double half = rate * 0.45 / 1e6;
    return dial > centre_mhz - half && dial + 0.0032 < centre_mhz + half;
}

bool ftx_extra_covered(double centre_mhz, int rate) {
    bool any = false;
    pthread_mutex_lock(&extra_lock);
    for (int i = 0; i < nextra_cfg; ++i) any |= window_fits(extra[i].mhz, centre_mhz, rate);
    pthread_mutex_unlock(&extra_lock);
    return any;
}

static int cmp_float(const void *a, const void *b) {
    const float x = *(const float *) a, y = *(const float *) b;
    return x < y ? -1 : x > y;
}

/// True if mhz sits in (or just around) a window that is decoded anyway: the usual FT8/FT4 ones, the typed extras.
static bool in_known_window(const struct ftx_band *b, double mhz) {
    for (int k = 0; k < 2; ++k) {
        const double d = b->mode[k].dial_mhz;
        if (d > 0 && mhz > d - 0.00005 && mhz < d + 0.00305) return true;
    }
    for (int i = 0; i < b->nextra; ++i) {
        const double d = b->xm[NWIDE + i].dial_mhz;
        if (mhz > d + 0.00015 && mhz < d + 0.00295) return true;
    }
    return false;
}

/// From the FT8 cycle's spectrum (b->spec, rate * 15 bins): signals shaped like FT8 (about 50 Hz of fairly even
/// tones, unlike a CW carrier or an RTTY pair) away from the windows decoded anyway, grouped into 3 kHz windows; the
/// NWIDE busiest go into xm[0..nwide). Returns how many.
static int pick_wide(struct ftx_band *b) {
    const size_t Lfft = 2 * b->L;
    const double bin_hz = (double) b->rate / (double) Lfft;
    const int per = (int) lrint(CELL_HZ / bin_hz);
    const double lo_hz = (b->lo_mhz - b->centre_mhz) * 1e6;
    for (size_t c = 0; c < b->ncell; ++c) {
        const long k0 = lrint((lo_hz + c * CELL_HZ) / bin_hz);
        double p = 0;
        for (int i = 0; i < per; ++i) {
            long k = k0 + i;
            if (k < 0) k += (long) Lfft;
            if (k < 0 || k >= (long) Lfft) continue;
            p += (double) b->spec[k][0] * b->spec[k][0] + (double) b->spec[k][1] * b->spec[k][1];
        }
        b->cell[c] = (float) p;
    }
    memcpy(b->cell_sorted, b->cell, b->ncell * sizeof(float));
    qsort(b->cell_sorted, b->ncell, sizeof(float), cmp_float);
    const float nf = b->cell_sorted[b->ncell / 2]; // noise floor
    if (!(nf > 0)) return 0;
    // signals: 8 cells (50 Hz) with at least 5 above 1.4 times the noise floor, fairly even (none holding 45% of the
    // span's excess, nor 3 times the middle cell), and quiet just outside (a CW carrier's keying sidebands or an RTTY pair have their peak next to them)
    enum { MAXSIG = 400 };
    double sig_mhz[MAXSIG];
    float sig_w[MAXSIG];
    int nsig = 0;
    for (size_t c = 3; c + 11 <= b->ncell && nsig < MAXSIG;) {
        int hot = 0;
        float sum = 0, mx = 0;
        for (int i = 0; i < 8; ++i) {
            const float e = b->cell[c + i] - nf;
            if (b->cell[c + i] > 1.4f * nf) hot++; // 4 sigma: a cell sums 94 FFT bins
            if (e > 0) sum += e, mx = e > mx ? e : mx;
        }
        float out = 0; // the strongest of the two cells each side, one cell away from the span
        const size_t side[4] = {c - 3, c - 2, c + 9, c + 10};
        for (int i = 0; i < 4; ++i) out = fmaxf(out, b->cell[side[i]] - nf);
        float ex[8]; // FT8 uses its 8 tones about equally: the strongest well under 3 times the middle one
        for (int i = 0; i < 8; ++i) ex[i] = b->cell[c + i] - nf;
        qsort(ex, 8, sizeof(float), cmp_float);
        const float mid = 0.5f * (ex[3] + ex[4]);
        if (hot >= 5 && mx < 0.45f * sum && out < fmaxf(0.35f * sum / 8, 0.3f * nf) && mid > 0 && mx < 3.0f * mid) {
            const double mhz = b->lo_mhz + (c + 4) * CELL_HZ / 1e6;
            if (!in_known_window(b, mhz)) sig_mhz[nsig] = mhz, sig_w[nsig++] = sum / nf;
            c += 8;
        } else c++;
    }
    // group into windows: each starts 300 Hz below its first signal and reaches the signals up to 2.9 kHz above
    struct { double dial; float w; } win[64];
    int nwin = 0;
    for (int i = 0; i < nsig && nwin < 64;) {
        double dial = sig_mhz[i] - 0.0003;
        if (dial < b->lo_mhz) dial = b->lo_mhz;
        if (dial + 0.0032 > b->hi_mhz) dial = b->hi_mhz - 0.0032;
        dial = floor(dial * 1e5 + 0.5) / 1e5; // 10 Hz steps
        float w = 0;
        int j = i;
        while (j < nsig && sig_mhz[j] < dial + 0.0029) w += sig_w[j++];
        if (j == i) { i++; continue; }
        win[nwin].dial = dial, win[nwin++].w = w;
        i = j;
    }
    int n = 0;
    while (n < NWIDE && nwin > 0) {
        int best = 0;
        for (int i = 1; i < nwin; ++i)
            if (win[i].w > win[best].w) best = i;
        b->xm[n++].dial_mhz = win[best].dial;
        win[best] = win[--nwin];
    }
    if (getenv("FTX_DEBUG")) {
        fprintf(stderr, "[ft8 %sm] off the usual frequency: %d signals (", b->band, nsig);
        for (int i = 0; i < nsig && i < 12; ++i) fprintf(stderr, "%s%.5f", i ? " " : "", sig_mhz[i]);
        fprintf(stderr, "), %d windows", n);
        for (int i = 0; i < n; ++i) fprintf(stderr, " %.4f", b->xm[i].dial_mhz);
        fprintf(stderr, "\n");
    }
    return n;
}

static void *band_main(void *arg) {
    decoder_thread_priority();
    struct ftx_band *b = arg;
    const double T4 = 7.5;
    double next_t = 0; // PC time of the next 7.5 s chunk to decode (a multiple of 7.5 s)
    while (atomic_load(&b->run)) {
        nap_ms(200);
        const uint64_t wr = atomic_load(&b->wr);
        if (wr == 0) continue;
        double off;
        const uint64_t bits = atomic_load(&b->off_bits);
        memcpy(&off, &bits, sizeof(off));
        const double t_end = off + (double) wr / b->rate; // PC time of the newest frame
        if (next_t == 0) next_t = ceil((off + (double) (wr > b->ring_frames ? wr - b->ring_frames : 0) / b->rate) / T4) * T4;
        if (t_end < next_t + T4 + 0.1) continue; // the chunk isn't complete yet
        // frames of chunk [next_t, next_t + 7.5)
        const double f0 = (next_t - off) * b->rate;
        const bool ft8_end = fmod(next_t + T4, 15.0) < 0.01; // this chunk ends an FT8 slot
        const double cs = next_t;
        next_t += T4;
        if (getenv("FTX_DEBUG"))
            fprintf(stderr, "[ft8 %sm] chunk %.1f: frames %.0f..%.0f, have %llu, off %.3f\n", b->band, cs, f0,
                    f0 + (double) b->L, (unsigned long long) wr, off);
        if (f0 < 0 || (uint64_t) f0 + b->L > wr || (uint64_t) f0 + b->ring_frames < wr) continue; // fell out of the ring
        const uint64_t start = (uint64_t) llround(f0);
        // keep the previous chunk for FT8: slot holds [prev | this]
        memmove(b->slot, b->slot + b->L, b->L * sizeof(fftwf_complex));
        for (size_t i = 0; i < b->L; ++i) {
            const size_t p = (size_t) ((start + i) % b->ring_frames);
            b->slot[b->L + i][0] = b->ring[2 * p];
            b->slot[b->L + i][1] = b->ring[2 * p + 1];
        }
        const int full = 3; // the Settings depth (decoder_fst4.c caps it); found windows at most Normal
        bool x4 = false, x8 = false;
        for (int i = 0; i < b->nextra; ++i) {
            if (b->xm[NWIDE + i].proto == FTX_PROTOCOL_FT4) x4 = true;
            else x8 = true;
        }
        if (b->mode[1].on || x4) {
            fftwf_execute_dft(b->fwd4, b->slot + b->L, b->spec);
            const int64_t sl = (int64_t) floor(cs);
            if (b->mode[1].on) {
                const struct dopt o = {b->mode[1].dial_mhz, false, 3, true};
                slot_to_audio(b, &b->mode[1], b->L, T4, b->inv4, sl, &o, false);
            }
            for (int i = 0; i < b->nextra; ++i) {
                struct ftx_mode *m = &b->xm[NWIDE + i];
                const struct dopt o = {m->dial_mhz, true, full, true};
                if (m->proto == FTX_PROTOCOL_FT4) slot_to_audio(b, m, b->L, T4, b->inv4, sl, &o, false);
            }
        }
        if ((b->mode[0].on || b->wide || x8) && ft8_end) {
            fftwf_execute_dft(b->fwd8, b->slot, b->spec);
            const int64_t sl = (int64_t) llround(cs - T4);
            if (b->mode[0].on) {
                const struct dopt o = {b->mode[0].dial_mhz, false, 3, true};
                slot_to_audio(b, &b->mode[0], 2 * b->L, 15.0, b->inv8, sl, &o, false);
            }
            for (int i = 0; i < b->nextra; ++i) {
                struct ftx_mode *m = &b->xm[NWIDE + i];
                const struct dopt o = {m->dial_mhz, true, full, true};
                if (m->proto == FTX_PROTOCOL_FT8) slot_to_audio(b, m, 2 * b->L, 15.0, b->inv8, sl, &o, false);
            }
            if (b->wide) {
                // slot_to_audio leaves b->spec as it was: the windows all come from this one spectrum
                b->nwide = pick_wide(b);
                for (int i = 0; i < b->nwide; ++i) {
                    const struct dopt o = {b->xm[i].dial_mhz, true, full < 2 ? full : 2, false}; // Normal, no AP
                    slot_to_audio(b, &b->xm[i], 2 * b->L, 15.0, b->inv8, sl, &o, true);
                }
            }
        }
    }
    return NULL;
}

struct ftx_band *ftx_band_start(const char *band, double centre_mhz, int rate, ftx_decode_cb cb, void *user) {
    return ftx_band_start_skip(band, centre_mhz, rate, cb, user, false, false);
}

struct ftx_band *ftx_band_start_skip(const char *band, double centre_mhz, int rate, ftx_decode_cb cb, void *user,
                                     bool skip8, bool skip4) {
    return ftx_band_start_ex(band, centre_mhz, rate, cb, user, skip8, skip4, false);
}

struct ftx_band *ftx_band_start_ex(const char *band, double centre_mhz, int rate, ftx_decode_cb cb, void *user,
                                   bool skip8, bool skip4, bool wide) {
    int bi = -1;
    for (size_t i = 0; i < sizeof(dials) / sizeof(dials[0]); ++i)
        if (strcmp(dials[i].band, band) == 0) bi = (int) i;
    if (bi < 0 || rate < 12000 || rate % AUDIO_RATE) return NULL;
    if (getenv("FTX_TEST_CENTRE")) centre_mhz = atof(getenv("FTX_TEST_CENTRE")); // replaying a recording (tests)
    // A mode is covered when dial .. dial + 3.2 kHz sits inside 90% of the stream.
    const double half = rate * 0.45 / 1e6;
    const double d8 = dials[bi].ft8, d4 = dials[bi].ft4;
    const bool on8 = !skip8 && d8 > 0 && d8 > centre_mhz - half && d8 + 0.0032 < centre_mhz + half;
    const bool on4 = !skip4 && d4 > 0 && d4 > centre_mhz - half && d4 + 0.0032 < centre_mhz + half;
    // typed extras in this stream (not the usual dials themselves)
    double xd[MAX_EXTRA];
    int xmode[MAX_EXTRA], nx = 0;
    pthread_mutex_lock(&extra_lock);
    for (int i = 0; i < nextra_cfg; ++i) {
        const double f = extra[i].mhz;
        if (!window_fits(f, centre_mhz, rate)) continue;
        if (fabs(f - (extra[i].mode == 4 ? d4 : d8)) < 0.0002) continue;
        xd[nx] = f, xmode[nx++] = extra[i].mode;
    }
    pthread_mutex_unlock(&extra_lock);
    if (wide && rate * 0.9 < 6400) wide = false; // no room beside the usual window
    if (!on8 && !on4 && !wide && !nx) return NULL;

    struct ftx_band *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    snprintf(b->band, sizeof(b->band), "%s", band);
    b->centre_mhz = centre_mhz;
    b->rate = rate;
    b->cb = cb;
    b->user = user;
    b->L = (size_t) (rate * 15 / 2);
    b->ring_frames = (size_t) rate * RING_SECONDS;
    b->ring = malloc(b->ring_frames * 2 * sizeof(float));
    b->slot = fftwf_alloc_complex(2 * b->L);
    b->spec = fftwf_alloc_complex(2 * b->L);
    b->audio = fftwf_alloc_real(AUDIO_RATE * 15 + 16);
    b->aspec = fftwf_alloc_complex(AUDIO_RATE * 15 / 2 + 16);
    b->wide = wide;
    b->lo_mhz = centre_mhz - half, b->hi_mhz = centre_mhz + half;
    if (wide) {
        b->ncell = (size_t) ((b->hi_mhz - b->lo_mhz) * 1e6 / CELL_HZ);
        b->cell = malloc(b->ncell * sizeof(float));
        b->cell_sorted = malloc(b->ncell * sizeof(float));
        if (!b->cell || !b->cell_sorted) goto fail;
    }
    if (!b->ring || !b->slot || !b->spec || !b->audio || !b->aspec) goto fail;
    memset(b->slot, 0, 2 * b->L * sizeof(fftwf_complex));
    pthread_mutex_lock(&plan_lock);
    wsprd_fftw_lock(); // FFTW's planner isn't thread-safe and WSPR bands now decode in parallel
    b->fwd4 = fftwf_plan_dft_1d((int) b->L, b->slot + b->L, b->spec, FFTW_FORWARD, FFTW_ESTIMATE);
    b->fwd8 = fftwf_plan_dft_1d((int) (2 * b->L), b->slot, b->spec, FFTW_FORWARD, FFTW_ESTIMATE);
    b->inv4 = fftwf_plan_dft_c2r_1d(AUDIO_RATE * 15 / 2, b->aspec, b->audio, FFTW_ESTIMATE);
    b->inv8 = fftwf_plan_dft_c2r_1d(AUDIO_RATE * 15, b->aspec, b->audio, FFTW_ESTIMATE);
    wsprd_fftw_unlock();
    pthread_mutex_unlock(&plan_lock);
    if (!b->fwd4 || !b->fwd8 || !b->inv4 || !b->inv8) goto fail;

    for (int k = 0; k < 2; ++k) {
        struct ftx_mode *m = &b->mode[k];
        m->on = k == 0 ? on8 : on4;
        m->proto = k == 0 ? FTX_PROTOCOL_FT8 : FTX_PROTOCOL_FT4;
        m->name = k == 0 ? "FT8" : "FT4";
        m->dial_mhz = k == 0 ? d8 : d4;
        if (!m->on) continue;
        const monitor_config_t mc = {.f_min = 100, .f_max = 3100, .sample_rate = AUDIO_RATE, .time_osr = 2,
                                     .freq_osr = 2, .protocol = m->proto};
        monitor_init(&m->mon, &mc);
    }
    // the usual dials stay known (even when a slice decodes them) so the windows off them leave them out
    b->mode[0].dial_mhz = d8, b->mode[1].dial_mhz = d4;
    for (int i = 0; i < NWIDE + nx; ++i) {
        struct ftx_mode *m = &b->xm[i];
        const bool is4 = i >= NWIDE && xmode[i - NWIDE] == 4;
        m->on = true;
        m->proto = is4 ? FTX_PROTOCOL_FT4 : FTX_PROTOCOL_FT8;
        m->name = is4 ? "FT4" : "FT8";
        m->dial_mhz = i >= NWIDE ? xd[i - NWIDE] : 0;
        const monitor_config_t mc = {.f_min = 100, .f_max = 3100, .sample_rate = AUDIO_RATE, .time_osr = 2,
                                     .freq_osr = 2, .protocol = m->proto};
        monitor_init(&m->mon, &mc);
    }
    b->nextra = nx;
    int o = 0;
    for (int k = 0; k < 2; ++k)
        if (b->mode[k].on)
            o += snprintf(b->desc + o, sizeof(b->desc) - (size_t) o, "%s%s %.4f", o ? ", " : "", b->mode[k].name,
                          b->mode[k].dial_mhz);
    for (int i = 0; i < nx && o < (int) sizeof(b->desc) - 1; ++i)
        o += snprintf(b->desc + o, sizeof(b->desc) - (size_t) o, "%s%s %.4f", o ? ", " : "", b->xm[NWIDE + i].name,
                      xd[i]);
    if (wide && o < (int) sizeof(b->desc) - 1)
        o += snprintf(b->desc + o, sizeof(b->desc) - (size_t) o, "%sFT8 anywhere in %.3f-%.3f", o ? ", " : "",
                      b->lo_mhz, b->hi_mhz);
    atomic_store(&b->run, true);
    if (pthread_create(&b->thr, NULL, band_main, b) != 0) goto fail;
    return b;
fail:
    fprintf(stderr, "[ft8 %sm] could not start (out of memory?)\n", band);
    free(b->ring);
    free(b->cell);
    free(b->cell_sorted);
    free(b);
    return NULL;
}

const char *ftx_band_describe(const struct ftx_band *b) { return b ? b->desc : ""; }

void ftx_band_stop(struct ftx_band *b) {
    if (!b) return;
    atomic_store(&b->run, false);
    pthread_join(b->thr, NULL);
#ifdef HAVE_WSJTX_FTX
    queue_forget(b);
#endif
    pthread_mutex_lock(&plan_lock);
    wsprd_fftw_lock();
    fftwf_destroy_plan(b->fwd4);
    fftwf_destroy_plan(b->fwd8);
    fftwf_destroy_plan(b->inv4);
    fftwf_destroy_plan(b->inv8);
    wsprd_fftw_unlock();
    pthread_mutex_unlock(&plan_lock);
    for (int k = 0; k < 2; ++k)
        if (b->mode[k].on) monitor_free(&b->mode[k].mon);
    for (int i = 0; i < NWIDE + b->nextra; ++i)
        if (b->xm[i].on) monitor_free(&b->xm[i].mon);
    free(b->cell);
    free(b->cell_sorted);
    fftwf_free(b->slot);
    fftwf_free(b->spec);
    fftwf_free(b->audio);
    fftwf_free(b->aspec);
    free(b->ring);
    free(b);
}

// ---------- FT8/FT4 from a slice's 12 kHz audio ----------

int ftx_mode_for_dial(double mhz, char *band, size_t bandn) {
    for (size_t i = 0; i < sizeof(dials) / sizeof(dials[0]); ++i) {
        const int m = fabs(mhz - dials[i].ft8) < 0.0002 ? 8 : dials[i].ft4 > 0 && fabs(mhz - dials[i].ft4) < 0.0002 ? 4 : 0;
        if (m) {
            if (band) snprintf(band, bandn, "%s", dials[i].band);
            return m;
        }
    }
    return 0;
}

struct ftx_band *ftx_audio_start(const char *band, int mode, ftx_decode_cb cb, void *user) {
    if (mode != 8 && mode != 4) return NULL;
    struct ftx_band *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    snprintf(b->band, sizeof(b->band), "%s", band);
    b->cb = cb;
    b->user = user;
    struct ftx_mode *m = &b->mode[mode == 8 ? 0 : 1];
    m->on = true;
    m->proto = mode == 8 ? FTX_PROTOCOL_FT8 : FTX_PROTOCOL_FT4;
    m->name = mode == 8 ? "FT8" : "FT4";
    const monitor_config_t mc = {.f_min = 100, .f_max = 3100, .sample_rate = AUDIO_RATE, .time_osr = 2, .freq_osr = 2,
                                 .protocol = m->proto};
    monitor_init(&m->mon, &mc);
    snprintf(b->desc, sizeof(b->desc), "%s", m->name);
    return b;
}

int ftx_audio_decode(struct ftx_band *b, const float *audio, size_t n, int64_t slot, double dial_mhz) {
    if (!b) return 0;
    struct ftx_mode *m = b->mode[0].on ? &b->mode[0] : &b->mode[1];
    m->dial_mhz = dial_mhz;
    const struct dopt o = {dial_mhz, false, 3, true};
    if (m->proto == FTX_PROTOCOL_FT8) return decode_audio(b, m, audio, n, slot, &o);
    // FT4: two 7.5 s slots in each 15 s capture
    const size_t half = AUDIO_RATE * 15 / 2;
    int k = decode_audio(b, m, audio, n < half ? n : half, slot, &o);
    if (n > half) k += decode_audio(b, m, audio + half, n - half, slot + 7, &o);
    return k;
}

void ftx_audio_stop(struct ftx_band *b) {
    if (!b) return;
    for (int k = 0; k < 2; ++k)
        if (b->mode[k].on) monitor_free(&b->mode[k].mon);
    free(b);
}
