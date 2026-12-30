// SPDX-License-Identifier: GPL-3.0-or-later
/// @file kiwi.h
/// @brief Web-888 / KiwiSDR receivers as an extra IQ source (0.39.0).
///
/// Each channel is one websocket "SND" connection in IQ mode (KiwiSDR protocol, as the Web-888 firmware speaks it).
/// The IQ goes to the same decoders as a Flex IQ stream: WSPR (through a channel of its own), FT8/FT4, CW and RTTY.
/// Spots and uploads are the station's own, so the Web-888 adds bands next to the Flex, or runs on its own.
#ifndef OCTOSKIM_KIWI_H
#define OCTOSKIM_KIWI_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "json.h"

#define KIWI_MAX 13 ///< most channels OctoSkim opens (a Web-888 has 12, a KiwiSDR 4 or 8; a full receiver answers too_busy)
#define KIWI_PORT 8073

struct channel;

/// One channel as Settings asks for it: a band and the modes to decode there.
struct kiwi_plan {
    char band[8];        ///< "20"
    bool w, f8, f4, cw, rtty;
    bool fw, fs;         ///< FST4W and FST4 (630 and 2200 m only, letters F and S; 0.39.1)
    bool check;          ///< FT8 here only to measure the Flex's frequency error against: not reported
    double wmhz;         ///< WSPR dial frequency on this band (0 = none known)
};

/// Decodes the Web-888 passes on to on_ftx_decode() carry this as `user`, so they are not taken for the Flex's own.
extern const int kiwi_user_tag;
#define KIWI_USER ((void *) &kiwi_user_tag)
struct ftx_decode;
/// A Flex FT8/FT4 decode, for the frequency check (from on_ftx_decode).
/// The Web-888's FT8/FT4 channels as items of the FT8/FT4 page's band list (source "web888"); frequency-check ones left out.
void kiwi_ftx_bands(struct jbuf *j);
/// The Console's list of Web-888 channels ("kw": band, centre, rate, modes, WSPR channel letter).
void kiwi_wf_json(struct jbuf *j);
/// Rate and centre of channel idx for its waterfall; false while it isn't tuned.
bool kiwi_wf_view(int idx, int *rate, double *centre);
void kiwi_flex_decode(const struct ftx_decode *d);
/// The Flex frequency check (0.39.1): forget the matches; the median ppb and spread now (returns the match count);
/// whether the receiver's GPS is locked.
void kiwi_fc_reset(void);
int kiwi_fc_now(double *ppb, double *spread);
bool kiwi_gps_locked(void);

/// Parses "20:W8,40:W,30:WC" (W = WSPR, 8 = FT8, 4 = FT4, C = CW, R = RTTY). Returns the number of channels.
int kiwi_parse(const char *spec, double wspr60_mhz, struct kiwi_plan *out, int max);

/// Where to tune a channel of `rate` Hz so the wanted modes fit (WSPR first, then FT8, FT4, then as much of the CW
/// and RTTY segments as is left). Returns the centre in MHz; `left` names what doesn't fit ("" = everything fits).
double kiwi_centre(const struct kiwi_plan *p, int rate, char *left, size_t leftlen);

/// Starts a thread per channel. wch[i] is the WSPR channel (in g.ch) for plan i, or NULL. host may hold ":port".
/// Connects once to learn the receivers' channel rate (12000, 24000 or 36000 Hz: Admin > Control > Receiver
/// bandwidth). Remembered for the same address. Returns 0 if it can't be reached; note says why.
int kiwi_probe(const char *host, const char *password, char *note, size_t nlen);
/// Spreads the bands over channels of `rate` Hz: modes that don't fit one channel get another (up to max).
/// Returns the channel count; bands with no channel left are named in dropped.
int kiwi_split(const struct kiwi_plan *in, int nin, int rate, struct kiwi_plan *out, int max, char *dropped, size_t dlen);
void kiwi_start(const char *host, const char *password, const struct kiwi_plan *plans, int n, struct channel **wch);
/// Stops every channel and its decoders (before the session frees its channels).
void kiwi_stop(void);
/// Channels running now.
int kiwi_count(void);
/// The receiver's channel count from its /status page (0 = not known yet); *in_use = channels in use then (all users).
int kiwi_channels(int *in_use);

/// "kiwi":{...} for /api/status: address, rate and each channel's state.
void kiwi_json(struct jbuf *j);

#endif // OCTOSKIM_KIWI_H
