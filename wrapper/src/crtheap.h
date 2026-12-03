/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The C runtime's heap (ucrtbase.dll's malloc) on a private heap without Wine's low-fragmentation front end. */
#pragma once

/* call first thing in app_start, before the app's DLLs are loaded; AM_CRTHEAP=0 turns it off */
void crtheap_install(void);
/* a log line with the private heap's counters (nothing when not installed) */
void crtheap_log(void);
