// SPDX-License-Identifier: GPL-3.0-or-later
/// @file update.h
/// @brief Update notice (0.40.0): a daily look at the latest GitHub release, and on Windows a one-click (or automatic)
/// install of its setup.exe.
#ifndef OCTOSKIM_UPDATE_H
#define OCTOSKIM_UPDATE_H

#include <stdbool.h>
#include <stddef.h>

struct jbuf;

/// Starts the checker thread. cfg_path is the settings file (the update flag file goes next to it); default_cfg says
/// whether it is the normal settings file (a restart after an update can't pass --config).
void update_start(const char *cfg_path, bool default_cfg);
/// True (once) when this start follows an update that OctoSkim ran itself: don't open a browser window then.
bool update_just_updated(void);
/// Checks now (the "Check now" button). Returns at once; the answer shows in update_json.
void update_check_now(void);
/// Downloads and runs the new setup.exe (Windows). Returns 0, or -1 with a reason in err.
int update_install(char *err, size_t errlen);
/// "update":{...} for /api/status.
void update_json(struct jbuf *j);
/// Compares "0.40.1" style versions (a leading v is skipped). <0, 0 or >0.
int update_vercmp(const char *a, const char *b);

#endif
