// SPDX-License-Identifier: GPL-3.0-or-later
/// @file hop.h
/// @brief Band hopping (0.41.0): slices of a band set that move round a list of bands. See hop.c.
#ifndef OCTOSKIM_HOP_H
#define OCTOSKIM_HOP_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"

struct jbuf;

/// Every decode (WSPR, FT8, FT4, FST4) with its slice's dial and slot start; called from state_add_decode.
void hop_note(int64_t dial_hz, int64_t slot);
/// The band set with each hopping slice on its current band, as plain frequencies (nhop = 0).
void hop_effective(const struct plan *p, struct plan *out, const char *def_ant);
/// Decides at a 15 s boundary (unix seconds, the cycle about to start) which hopping slices move. True if any did.
bool hop_step(const struct plan *p, int64_t boundary);
/// "hop":[...] for /api/state.
void hop_json(struct jbuf *j);

#endif
