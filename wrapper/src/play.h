/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Playing catalogue items. There is no "play store item by ID" (IPlayer's
 * StartOrQueueLibraryPlaybackAsync takes library items only), so do what a link does: open the
 * album page by deep link and run a play action from it. */
#pragma once
#include "common.h"

struct play_request
{
    const char *cc;            /* storefront country code, e.g. "us" */
    const char *album;         /* album ID (numeric) */
    const char *song;          /* song ID, "" for the whole album */
    int single;                /* queue only the song (else: the album, starting at the song) */
};

struct play_result
{
    HRESULT hr;
    int found;                 /* the item was on the album page */
    int page_error;            /* the page reported an error */
    DWORD ms;                  /* time until playback was requested */
    const char *how;           /* which way it was started (log/diagnostics) */
    UINT64 queue_item_id;      /* enqueue: the new queue item (0 if it did not show up); play: the song's item (0: alone) */
    INT32 kind;                /* enqueue: its section kind */
};

void play_catalog(const struct play_request *req, struct play_result *res);
/* Add the catalogue song req->song (on album req->album) to the queue through the app's context
 * menu, without touching what plays. at_end 0 = its "Play Next" (right after the current item, last
 * in first out). at_end 1 = its "Add to Queue" (the end of the queued songs). */
void play_enqueue(const struct play_request *req, struct play_result *res, int at_end);

#define LEASE_WAIT_MS 3000   /* at most, for the current item to play off 0 ms (its FairPlay lease) */
/* wait until the current item plays off 0 ms; returns its position, 0 when still at 0 ms after max_ms
 * (a placeholder counts as at 0 ms); with stop_if_none -1 at once when the player has no item at all */
INT64 play_wait_lease(DWORD max_ms, int stop_if_none);
