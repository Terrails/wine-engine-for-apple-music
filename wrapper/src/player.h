/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Playback objects of the app: the Player and the playback settings. */
#pragma once
#include "common.h"

/* IPlayer (Player.Instance), NULL until the app has one. Slots: 6 NowPlayingItem, 7 PlayerState,
 * 8 StartOrQueueLibraryPlaybackAsync, 12 Play, 13 Pause, 14 Stop, 16 SkipPrevious, 17 SkipNext, 19 SetShuffleModeAsync, 20 SetRepeatModeAsync, 22 SetPositionAsync, 27 SetVolume */
void *get_player(void);
/* IPlaybackSettings (ServiceProvider.AppSettings.PlaybackSettings), or NULL */
void *get_playback_settings(void);

/* streaming quality setting: "aac", "lossless", "hires" (or "unknown") */
const char *quality_get(void);
/* set it from one of those names; returns E_INVALIDARG for anything else */
HRESULT quality_set(const char *name);

/* Dolby Atmos setting (IPlaybackSettings DolbyAtmosSetting): "auto", "on", "off" (or "unknown").
 * With auto or on, songs that have an Atmos version play on the app's CoreMedia player, which never
 * crossfades, also at quality aac */
const char *atmos_get(void);
/* set it from one of those names; returns E_INVALIDARG for anything else */
HRESULT atmos_set(const char *name);

/* crossfade setting (IPlaybackSettings CrossfadeSongs / CrossfadeValue, in seconds) */
void crossfade_get(int *on, int *seconds);
/* set it; seconds 0 keeps the length */
HRESULT crossfade_set(int on, int seconds);

/* The last volume /volume set, kept across restarts (REG_SZ LastVolume under
 * HKCU\Software\AppleMusicWrapper): PlayerState's Volume is stale after a start until a track plays.
 * volume_saved(): 0..1, or -1 when none was ever set (read from the registry once). */
double volume_saved(void);
void volume_save(double v);
/* IPlayer.SetVolumeAsync(v), waited for (0.5 s at most; pumps, so queued requests can run in it) */
HRESULT volume_set(double v);
/* the same, not waited for (never pumps) */
HRESULT volume_start(double v);

/* PlayerState / NowPlayingItem, read in one go */
struct player_status
{
    int ready, playing, paused;
    double volume;
    int has_item;                  /* a real item (not a placeholder) with a title */
    HSTRING title, artist, album, sample_rate, bit_depth;
    HSTRING song_id;               /* catalogue ID (ContentDescriptor.AdamId), "" if none */
    HSTRING genre, release_date;   /* release date ISO 8601 */
    const char *format;            /* what is decoded now: other (= AAC), lossless, hires, atmos, spatial, surround;
                                    * unknown (sample_rate "") while the app reports no sample rate yet */
    INT64 position_ms, duration_ms;
    UINT64 queue_item_id;          /* PlayQueueItemID of the item, 0 if none */
    INT32 shuffle, repeat;         /* PlayerState ShuffleMode / RepeatMode, -1 unknown (no PlayerState) */
};
/* "off", "tracks", "albums", "forceoff" / "off", "all", "one" ("unknown" for any other value) */
const char *shuffle_name(INT32 m);
const char *repeat_name(INT32 m);
/* IPlayer.SetShuffleModeAsync / SetRepeatModeAsync from "off|tracks|albums" / "off|all|one" (forceoff is
 * reported, never set); E_INVALIDARG for any other name. The IAsyncAction goes to *act (release it). */
HRESULT player_set_shuffle(const char *name, void **act);
HRESULT player_set_repeat(const char *name, void **act);
void player_status(struct player_status *st);
/* delete the strings player_status() returned */
void player_status_free(struct player_status *st);
