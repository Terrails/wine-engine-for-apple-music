/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Lyrics of a song through IPlayer.GetLyricsAsync (see docs/architecture.md). */
#pragma once
#include "common.h"

/* ILyricsInfo.LyricsState */
enum { LYRICS_UNKNOWN, LYRICS_NONE, LYRICS_STATIC, LYRICS_TTML, LYRICS_ERROR, LYRICS_PLACEHOLDER };

struct lyrics
{
    int state;          /* LYRICS_*, when st is 1 */
    HSTRING language;   /* NULL if none */
    char *text;         /* UTF-8 TTML (state TTML) or plain text (STATIC); malloc, NULL otherwise */
    INT32 st;           /* the async operation's status: 0 still running after 5 s, 1 completed, 2 canceled, 3 error */
    HRESULT err;        /* its error code */
};

/* Fetch the lyrics of catalogue song `song` (decimal ID), or of the now playing item when it is empty.
 * Waits up to 5 s (pumping). S_FALSE: nothing playing; a failure: the call itself did not start. */
HRESULT lyrics_get(const char *song, struct lyrics *out);
void lyrics_free(struct lyrics *l);
