/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Endpoints of the local control API (see api.h, server.h). Runs on the main thread. */
#include <math.h>
#include "common.h"
#include "api.h"
#include "crtheap.h"
#include "lyrics.h"
#include "play.h"
#include "oslog.h"
#include "player.h"
#include "queue.h"
#include "vec.h"
#include "signin.h"

int api_quit_requested;

static void reply(struct sreq *r, int status, const char *json)
{
    r->status = status;
    lstrcpynA(r->body, json, sizeof(r->body));
}

static void api_result(struct sreq *r, HRESULT hr)
{
    r->status = SUCCEEDED(hr) ? 200 : 500;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\"}", SUCCEEDED(hr) ? "true" : "false", hr);
}

/* the answer is a JSON built on the heap: the request takes it over (or a 500 when it did not fit) */
static void reply_json(struct sreq *r, int status, struct json *j)
{
    if (j->failed) { free(j->b); reply(r, 500, "{\"ok\":false,\"error\":\"reply too large\"}"); return; }
    r->big = j->b;
    r->status = status;
}

static int all_digits(const char *s) { for (; *s; s++) if (*s < '0' || *s > '9') return 0; return 1; }
static const char *const section_names[] = { "", "history", "current", "next-added", "next", "autoplay" };
static int all_lower(const char *s) { for (; *s; s++) if (*s < 'a' || *s > 'z') return 0; return 1; }

/* the agent watchdog: every agent call arms a 5 s timer; AgentIsHung while one overran.
 * AgentPhase names the call, but keeps its last value after a recovery, so it is read only while hung
 * (*phase is then a string to delete, else NULL) */
static int agent_hung(HSTRING *phase)
{
    boolean hung = 0;
    *phase = NULL;
    if (g_sp) CALL1(g_sp, 18, &hung);   /* IServiceProvider.get_AgentIsHung */
    if (hung) CALL1(g_sp, 16, phase);   /* get_AgentPhase */
    return hung;
}

/* The status JSON up to and including agentPhase, without the closing brace: what rev is made of. */
static void status_build(struct json *j)
{
    struct player_status st;
    player_status(&st);
    /* PlayerState's Volume can be stale while nothing plays: report the last one /volume set */
    if (!st.playing && volume_saved() >= 0) st.volume = volume_saved();
    json_raw(j, "{\"ready\":%s,\"signedIn\":%s,\"playing\":%s,\"paused\":%s,\"volume\":%.3f,\"quality\":\"%s\",\"atmos\":\"%s\",\"shuffle\":\"%s\",\"repeat\":\"%s\",\"nowPlaying\":",
             st.ready && !api_quit_requested ? "true" : "false", account_signed_in() ? "true" : "false", st.playing ? "true" : "false",
             st.paused ? "true" : "false", st.volume, quality_get(), atmos_get(), shuffle_name(st.shuffle), repeat_name(st.repeat));
    if (st.has_item)
    {
        json_raw(j, "{\"title\":"); json_str(j, ws(st.title));
        json_raw(j, ",\"songId\":"); json_str(j, ws(st.song_id));
        json_raw(j, ",\"genre\":"); json_str(j, ws(st.genre));
        json_raw(j, ",\"releaseDate\":"); json_str(j, ws(st.release_date));
        json_raw(j, ",\"artist\":"); json_str(j, ws(st.artist));
        json_raw(j, ",\"album\":"); json_str(j, ws(st.album));
        json_raw(j, ",\"format\":\"%s\",\"sampleRate\":", st.format); json_str(j, ws(st.sample_rate));
        json_raw(j, ",\"bitDepth\":"); json_str(j, ws(st.bit_depth));
        json_raw(j, ",\"positionMs\":%I64d,\"durationMs\":%I64d,\"queueItemId\":", st.position_ms, st.duration_ms);
        if (st.queue_item_id) json_raw(j, "\"%I64u\"}", st.queue_item_id); else json_raw(j, "\"\"}");
    }
    else json_raw(j, "null");
    {
        int on, secs, n, shown = 0; struct queue_entry up[6]; DWORD t0 = GetTickCount();
        crossfade_get(&on, &secs);
        json_raw(j, ",\"crossfade\":{\"on\":%s,\"seconds\":%d},\"autoplay\":%s,\"upNext\":[", on ? "true" : "false", secs,
                 queue_autoplay() ? "true" : "false");
        n = st.has_item ? queue_upcoming(up, ARRAY_SIZE(up), 1) : 0;
        for (int i = 0; i < n && shown < 5; i++)
        {
            char adam[32];
            /* the queue's sections follow a track change a moment later than the now-playing
             * item: skip the current item while it is still listed as up next */
            if (up[i].id == st.queue_item_id) continue;
            WideCharToMultiByte(CP_UTF8, 0, up[i].adam, -1, adam, sizeof(adam), NULL, NULL);
            json_raw(j, "%s{\"songId\":", shown++ ? "," : ""); json_str(j, adam);
            json_raw(j, ",\"queueItemId\":\"%I64u\",\"section\":\"%s\"}", up[i].id, section_names[up[i].kind]);
        }
        json_raw(j, "]");
        if (GetTickCount() - t0 > 20) LOG("status: queue took %lu ms", GetTickCount() - t0);
    }
    {
        HSTRING phase; int hung = agent_hung(&phase);
        json_raw(j, ",\"agentHung\":%s,\"agentPhase\":", hung ? "true" : "false");
        if (phase) json_str(j, ws(phase)); else json_raw(j, "null");
        if (phase) WindowsDeleteString(phase);
    }
    player_status_free(&st);
}

/* rev: a counter that moves whenever the status (without duringEnqueue and rev) changes, found by hashing it
 * on each answer and, while a long poll waits, every 100 ms (api_watch). A client hands the last one back. */
static LONG api_rev; static UINT32 api_sig;

static void status_note(const char *s, size_t n)
{
    UINT32 h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    if (h == api_sig && api_rev) return;
    api_sig = h;
    if (!api_rev) api_rev = GetTickCount() % 1000000;   /* a restarted service rarely repeats an old rev */
    api_rev++;
    server_set_rev(api_rev);
}

/* GET /status */
static void api_status(struct sreq *r)
{
    struct json j;
    json_init(&j, r->body, sizeof(r->body));
    status_build(&j);
    status_note(j.b, j.n);
    json_raw(&j, ",\"duringEnqueue\":%s,\"rev\":%ld}", server_enqueue_running() ? "true" : "false", (long)api_rev);
    r->status = 200;
}

/* while a long poll waits: look at the status for a change (nothing here waits for anything) */
static void api_watch(void)
{
    static char buf[8192]; struct json j;
    if (!server_waiters()) return;
    json_init(&j, buf, sizeof(buf));
    status_build(&j);
    status_note(j.b, j.n);
}

struct qlist { struct json *j; UINT64 cur; int n; };

static int queue_item_cb(const struct page_item *it, void *ctx)
{
    struct qlist *l = ctx;
    UINT64 id = queue_item_id(it->item);
    INT32 kind = section_kind(it->container);
    if (!id || kind < QUEUE_HISTORY || kind > QUEUE_AUTOPLAY) return 0;
    /* the sections follow a track change a moment later than the now-playing item (as in the status) */
    if (kind >= QUEUE_NEXT_ADDED && id == l->cur) return 0;
    json_raw(l->j, "%s{\"songId\":", l->n++ ? "," : ""); json_str(l->j, ws(it->adam));
    json_raw(l->j, ",\"queueItemId\":\"%I64u\",\"section\":\"%s\",\"title\":", id, section_names[kind]); json_str(l->j, ws(it->title));
    json_raw(l->j, "}");
    return l->j->failed;
}

/* GET /queue[?history=<n>]: every item in play order, the last n history items first (default 0, at most 500) */
static void api_queue(struct sreq *r)
{
    char h[16]; struct player_status st; struct json j; struct qlist l; UINT32 total; DWORD t0 = GetTickCount(); int hist = 0;
    srv_param(r, "history", h, sizeof(h));
    if (h[0] && !all_digits(h)) { reply(r, 400, "{\"ok\":false,\"error\":\"history must be a number\"}"); return; }
    if (h[0]) hist = strlen(h) > 3 || atoi(h) > 500 ? 500 : atoi(h);
    player_status(&st);
    json_init_heap(&j, 16384);
    l.j = &j; l.cur = st.has_item ? st.queue_item_id : 0; l.n = 0;
    json_raw(&j, "{\"ok\":true,\"nowPlayingId\":\"");
    if (l.cur) json_raw(&j, "%I64u", l.cur);
    json_raw(&j, "\",\"items\":[");
    total = queue_list(hist, queue_item_cb, &l);
    json_raw(&j, "],\"historyCount\":%u}", (unsigned)total);
    player_status_free(&st);
    if (GetTickCount() - t0 > 50) LOG("queue: %d items in %lu ms", l.n, GetTickCount() - t0);
    reply_json(r, 200, &j);
}

/* GET /lyrics[?song=<id>]: the lyrics of the playing song or of a catalogue song, as TTML or plain text.
 * Waits for the app's lyrics call (5 s at most), during which nothing else is answered. */
static void api_lyrics(struct sreq *r)
{
    char given[24], song[24]; struct player_status st; struct lyrics ly; struct json j; HRESULT hr; HSTRING phase; int has_item;
    DWORD t0 = GetTickCount(); const char *state = "none";
    srv_param(r, "song", given, sizeof(given));
    if (given[0] && (!all_digits(given) || strlen(given) > 20))
    { reply(r, 400, "{\"ok\":false,\"error\":\"song must be a numeric catalogue ID\"}"); return; }
    if (api_quit_requested) { reply(r, 503, "{\"error\":\"the service is quitting\"}"); return; }
    if (!get_player()) { reply(r, 503, "{\"error\":\"player not ready\"}"); return; }
    if (agent_hung(&phase))
    {
        json_init(&j, r->body, sizeof(r->body));
        json_raw(&j, "{\"ok\":false,\"error\":\"the agent is not responding\",\"agentPhase\":");
        if (phase) json_str(&j, ws(phase)); else json_raw(&j, "null");
        json_raw(&j, "}");
        if (phase) WindowsDeleteString(phase);
        r->status = 503;
        return;
    }
    player_status(&st);
    has_item = st.has_item;
    lstrcpynA(song, given[0] ? given : st.has_item ? ws(st.song_id) : "", sizeof(song));
    player_status_free(&st);
    if (!given[0] && !has_item) { reply(r, 409, "{\"ok\":false,\"error\":\"nothing playing\"}"); return; }
    hr = lyrics_get(given, &ly);
    if (hr == S_FALSE) { reply(r, 409, "{\"ok\":false,\"error\":\"nothing playing\"}"); return; }
    if (FAILED(hr) || ly.st == 3)
    {
        r->status = 500;
        snprintf(r->body, sizeof(r->body), "{\"ok\":false,\"hresult\":\"%08lx\"}", FAILED(hr) ? hr : ly.err);
        state = "failed";
    }
    else if (ly.st != 1) { reply(r, 503, "{\"ok\":false,\"error\":\"lyrics did not load within 5 s\"}"); state = "timeout"; }
    else
    {
        state = ly.state == LYRICS_TTML ? "ttml" : ly.state == LYRICS_STATIC ? "static" : ly.state == LYRICS_NONE ? "none" :
                ly.state == LYRICS_PLACEHOLDER ? "placeholder" : ly.state == LYRICS_ERROR ? "error" : "unknown";
        if ((ly.state == LYRICS_TTML || ly.state == LYRICS_STATIC) && ly.text)
        {
            json_init_heap(&j, strlen(ly.text) + 256);
            json_raw(&j, "{\"ok\":true,\"songId\":"); json_str(&j, song);
            json_raw(&j, ",\"state\":\"%s\",\"language\":", state); json_str(&j, ws(ly.language));
            json_raw(&j, ",\"%s\":", ly.state == LYRICS_TTML ? "ttml" : "text"); json_str(&j, ly.text);
            json_raw(&j, "}");
            reply_json(r, 200, &j);
        }
        else
        {   /* no lyrics (404); an error state, or text that did not come (500) */
            if (ly.state == LYRICS_TTML || ly.state == LYRICS_STATIC) state = "error";
            r->status = !strcmp(state, "error") ? 500 : 404;
            json_init(&j, r->body, sizeof(r->body));
            json_raw(&j, "{\"ok\":false,\"songId\":"); json_str(&j, song);
            json_raw(&j, ",\"state\":\"%s\"}", state);
        }
    }
    LOG("API lyrics song=%s -> %s, %u bytes, %lu ms", song, state, ly.text ? (unsigned)strlen(ly.text) : 0, GetTickCount() - t0);
    lyrics_free(&ly);
}

/* POST /quality?q=aac|lossless|hires */
static void api_quality(struct sreq *r)
{
    char q[16]; HRESULT hr;
    srv_param(r, "q", q, sizeof(q));
    hr = quality_set(q);
    if (hr == E_INVALIDARG) { reply(r, 400, "{\"ok\":false,\"error\":\"need q=aac|lossless|hires\"}"); return; }
    pump(200);
    LOG("API quality '%s' -> %08lx, now %s", q, hr, quality_get());
    r->status = SUCCEEDED(hr) ? 200 : 500;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"quality\":\"%s\"}", SUCCEEDED(hr) ? "true" : "false", hr, quality_get());
}

/* POST /atmos?mode=auto|on|off */
static void api_atmos(struct sreq *r)
{
    char m[16]; HRESULT hr;
    srv_param(r, "mode", m, sizeof(m));
    hr = atmos_set(m);
    if (hr == E_INVALIDARG) { reply(r, 400, "{\"ok\":false,\"error\":\"need mode=auto|on|off\"}"); return; }
    pump(100);
    LOG("API atmos '%s' -> %08lx, now %s", m, hr, atmos_get());
    r->status = SUCCEEDED(hr) ? 200 : 500;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"atmos\":\"%s\"}", SUCCEEDED(hr) ? "true" : "false", hr, atmos_get());
}

static void api_command(struct sreq *r, HRESULT hr, void *act);

/* The agent can show an item that was just started as playing and stay at 0 ms, with no sound,
 * until a Pause and a Play (seen on every /next right after a /pause, 2026-11-26). */
#define START_SWITCH_MS 3000   /* how long the item may take to change (none: nothing next) */
#define START_MOVE_MS 1500     /* and the position, before a pause and play (chosen) */
static void player_cmd(void *player, int slot)
{
    void *act = NULL; HRESULT err;
    if (SUCCEEDED(CALL1(player, slot, &act)) && act) { await_async(act, 5, 100, &err); IUnknown_Release((IUnknown *)act); }
}
static void pause_play(void *player) { player_cmd(player, 13); player_cmd(player, 12); }   /* Pause, Play */

struct started { UINT64 id; INT64 pos; DWORD ms; int switched, kicks; };
/* wait until the current item is no longer `before` (0: any item), then until it plays off 0 ms;
 * pause and play it at once with `kick_now`, else after START_MOVE_MS at 0 ms, twice at most */
static void wait_started(void *player, UINT64 before, int kick_now, struct started *o)
{
    struct player_status st; DWORD t0 = GetTickCount(), since = 0;
    memset(o, 0, sizeof(*o));
    for (;;)
    {
        DWORD now = GetTickCount(); int playing;
        player_status(&st);
        o->id = st.has_item ? st.queue_item_id : 0; playing = st.playing; o->pos = st.position_ms;
        player_status_free(&st);
        if (!o->switched)
        {
            if (!o->id || o->id == before) { if (now - t0 >= START_SWITCH_MS) break; pump(50); continue; }
            o->switched = 1; since = now;
        }
        if (playing && o->pos > 0) break;
        if (o->kicks < 2 && ((kick_now && !o->kicks) || now - since >= START_MOVE_MS))
        {
            LOG("API start: item %I64u %s at %I64d ms, pause and play", o->id, playing ? "playing" : "not playing", o->pos);
            pause_play(player);
            o->kicks++;
            since = GetTickCount();
        }
        else if (o->kicks == 2 && now - since >= START_MOVE_MS) break;
        pump(50);
    }
    o->ms = GetTickCount() - t0;
}

static UINT64 current_item(int *paused)
{
    struct player_status st; UINT64 id;
    player_status(&st);
    id = st.has_item ? st.queue_item_id : 0;
    if (paused) *paused = st.paused;
    player_status_free(&st);
    return id;
}

/* the current item once it is no longer `before`, 0 if that takes START_SWITCH_MS (from t0) */
static UINT64 wait_new_item(UINT64 before, DWORD t0)
{
    UINT64 id;
    while (((id = current_item(NULL)) == 0 || id == before) && GetTickCount() - t0 < START_SWITCH_MS) pump(20);
    return id && id != before ? id : 0;
}

/* 1 once `id` is the current item, 0 if that takes START_SWITCH_MS (from t0); then up to
 * START_SWITCH_MS more until it plays off 0 ms: a Pause before that releases the FairPlay lease
 * of an item that has not got its own yet, and the restarted item's lease request errors at once
 * and the player goes on to the next item (seen once with a fresh engine, AAC; adamID 0 is logged
 * on every AAC start, so it is not the cause) */
static int wait_item(UINT64 id, DWORD t0)
{
    struct player_status st; DWORD t1; INT64 pos = 0;
    while (current_item(NULL) != id && GetTickCount() - t0 < START_SWITCH_MS) pump(20);
    if (current_item(NULL) != id) return 0;
    for (t1 = GetTickCount(); GetTickCount() - t1 < START_SWITCH_MS; pump(20))
    {
        UINT64 cur;
        player_status(&st); cur = st.has_item ? st.queue_item_id : 0; pos = st.position_ms; player_status_free(&st);
        if (cur != id || pos > 0) break;
    }
    LOG("API play: the song's item %I64u at %I64d ms after %lu ms", id, pos, GetTickCount() - t1);
    return current_item(NULL) == id;
}

/* next=<song>&nextAlbum=<album> of /play and /next: 0 none, 1 both numeric, -1 malformed */
static int next_params(struct sreq *r, char *next, char *album)
{
    srv_param(r, "next", next, 32); srv_param(r, "nextAlbum", album, 32);
    if (!next[0] && !album[0]) return 0;
    return next[0] && album[0] && all_digits(next) && all_digits(album) ? 1 : -1;
}

/* with the player paused on the item that was just started: queue `next` behind it (Play Next),
 * then start the item again (wait_started() with a pause and play at once, which makes the agent
 * decide about a crossfade into it again). nid: its queue item ID ("" if it did not show up). */
static int queue_next_and_start(void *player, const char *cc, const char *next, const char *album,
                                char *nid, struct started *o)
{
    struct play_request nreq = { cc, album, next, 0 }; struct play_result nres = { 0 }; int queued;
    play_enqueue(&nreq, &nres, 0);
    queued = nres.found && SUCCEEDED(nres.hr);
    nid[0] = 0;
    if (nres.queue_item_id) sprintf(nid, "%I64u", nres.queue_item_id);
    wait_started(player, 0, 1, o);
    return queued;
}

/* retried/started: api_play's (see there); the fields only show when retried or not started */
static void next_reply(struct sreq *r, HRESULT hr, DWORD ms, int queued, const char *nid, int retried, int started)
{
    char extra[48];
    r->status = SUCCEEDED(hr) ? 200 : 500;
    snprintf(extra, sizeof(extra), "%s%s", retried ? ",\"retried\":true" : "", started ? "" : ",\"started\":false");
    if (queued)   /* nextQueueItemId "" when it did not show up in the queue within 5 s */
        snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"loadMs\":%lu,\"nextQueueItemId\":\"%s\"%s}",
                 SUCCEEDED(hr) ? "true" : "false", hr, ms, nid, extra);
    else
        snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"loadMs\":%lu,\"nextQueued\":false%s}",
                 SUCCEEDED(hr) ? "true" : "false", hr, ms, extra);
}

static const char *storefront_param(struct sreq *r, char *cc)
{
    srv_param(r, "storefront", cc, 8);
    if (!cc[0] && !GetEnvironmentVariableA("AM_STOREFRONT", cc, 8)) strcpy(cc, "us");
    if (!all_lower(cc)) strcpy(cc, "us");
    return cc;
}

/* POST /next[?next=<song>&nextAlbum=<album>[&storefront=<cc>]]: SkipNext, and the next item started
 * (see wait_started(); at once when the player was paused before: a UI that is told to skip pauses
 * first). With next=: that song is queued behind the new item before it goes on, as with /play. */
static void api_next(struct sreq *r, void *player)
{
    char cc[8], next[32], next_album[32], nid[24] = "";
    void *act = NULL; HRESULT hr; int was_paused, with_next, queued = 0; struct started o = { 0 };
    UINT64 before, id = 0; DWORD t0;
    if ((with_next = next_params(r, next, next_album)) < 0)
    { reply(r, 400, "{\"ok\":false,\"error\":\"next=<id> needs nextAlbum=<id>, numeric\"}"); return; }
    storefront_param(r, cc);
    before = current_item(&was_paused);
    t0 = GetTickCount();
    hr = CALL1(player, 17, &act);                                       /* SkipNext */
    api_command(r, hr, act);
    if (FAILED(hr)) return;
    if (with_next)
    {
        if ((id = wait_new_item(before, t0)))
        {
            player_cmd(player, 13);                                     /* Pause */
            queued = queue_next_and_start(player, cc, next, next_album, nid, &o);
            LOG("API next next=%s: %I64u -> %I64u, %s, queue item %s, %d pause and play, started at %I64d ms after %lu ms",
                next, before, id, queued ? "queued" : "not queued", nid[0] ? nid : "-", o.kicks, o.pos, GetTickCount() - t0);
        }
        else LOG("API next next=%s: no new item in %d ms, not queued", next, START_SWITCH_MS);
        next_reply(r, hr, GetTickCount() - t0, queued, nid, 0, 1);
        return;
    }
    wait_started(player, before, was_paused, &o);
    LOG("API next: %I64u -> %I64u, %s at %I64d ms after %lu ms, %d pause and play", before, o.id,
        !o.switched ? "no new item" : o.pos > 0 ? "started" : "still", o.pos, o.ms, o.kicks);
}

#define SKIP_NONE_MS 2000   /* no current item this long after the song was seen: skipped (the agent's gap between
                             * items measured ~1.4 s) */
#define SKIP_ITEM_WAIT_MS 2000   /* settle_skipped: how long to wait for the item the app goes on to */

/* After a /play without next=: /play only posts the play action, the agent starts the item some
 * 5-400 ms later, and a Pause that reaches it before is lost (nothing to pause yet, or the player
 * being switched away from) or leaves an item at 0 ms without its FairPlay lease. So wait until the
 * song (`want` is its queue item when known, else `song`; with neither, any new item) is the current
 * item and plays off 0 ms, and pause and play it once if it sits at 0 ms. If the app skips the song
 * (its lease request fails: the player goes on to a later item, or with autoplay off stops, no item
 * for SKIP_NONE_MS after the song was seen) give up at once and return -1: the app has removed the
 * skipped item, so a jump back never worked (0 of 5); api_play plays the song again. Returns 1 if the
 * song plays, 0 on a timeout or if it did not start, -1 if skipped. A later item counts as a skip
 * only when the song was seen, or its ID is above `want`: right after play_in_album's jump the
 * album's first track is still current. */
static int wait_song_started(void *player, UINT64 before, const char *song, UINT64 want, int single)
{
    DWORD t0 = GetTickCount(), seen_at = 0, none_at = 0; UINT64 sid = want; int skipped = 0, kicked = 0, ok = 0; INT64 pos = 0; UINT64 cur = 0;
    WCHAR wsong[32];
    MultiByteToWideChar(CP_UTF8, 0, song, -1, wsong, ARRAY_SIZE(wsong));
    while (GetTickCount() - t0 < 2 * START_SWITCH_MS)
    {
        struct player_status st; int is_song, playing, foreign;
        player_status(&st);
        cur = st.has_item ? st.queue_item_id : 0; pos = st.position_ms; playing = st.playing;
        is_song = cur && cur != before && (want ? cur == want : song[0] ? !wcscmp(wz(st.song_id), wsong) : 1);
        /* a real item (not a placeholder) of another song: with queue=single the song's item is not
         * known (want 0), so a skip before the song was ever seen shows only as this. Not without
         * queue=single: play_in_album's fallback (want 0 too) leaves the album's first track current
         * until the song's own action is started */
        foreign = single && !want && song[0] && cur && cur != before && !is_song && st.has_item && wz(st.song_id)[0] && wcscmp(wz(st.song_id), wsong);
        player_status_free(&st);
        if (cur) none_at = 0; else if (!none_at) none_at = GetTickCount();
        if (is_song)
        {
            sid = cur;
            if (!seen_at) seen_at = GetTickCount();
            if (pos > 0) { ok = 1; break; }
            if (playing && !kicked && GetTickCount() - seen_at >= START_MOVE_MS)
            { LOG("API play: item %I64u playing at 0 ms, pause and play", cur); pause_play(player); kicked = 1; seen_at = GetTickCount(); }
        }
        else if (foreign || (cur && cur != before && sid && (seen_at || cur > sid)))   /* a later item: the song was skipped */
        {
            LOG("API play: the player went on to item %I64u instead of %I64u", cur, sid);
            skipped = 1; break;
        }
        else if (!cur && seen_at && none_at && GetTickCount() - none_at >= SKIP_NONE_MS)   /* the agent stopped */
        {
            LOG("API play: no current item for %d ms after item %I64u", SKIP_NONE_MS, sid);
            skipped = 1; break;
        }
        pump(20);
    }
    LOG("API play: song %s item %I64u (current %I64u) at %I64d ms after %lu ms%s", song, sid, cur, pos, GetTickCount() - t0, skipped ? ", skipped by the app" : ok ? "" : ", did not start");
    return skipped ? -1 : ok;
}

/* after a skip: wait until the item the app went on to plays off 0 ms (or there is none), then pause
 * it so the wrong song does not play on. Never pauses an item at 0 ms (before its lease that leaves
 * the next play broken). */
static void settle_skipped(void *player)
{
    DWORD t0 = GetTickCount(); INT64 pos; UINT64 id;
    /* the agent has no item for ~1.4 s while it switches (or for good, autoplay off): wait for the
     * item first, and read it after the wait */
    while (!current_item(NULL) && GetTickCount() - t0 < SKIP_ITEM_WAIT_MS && !oslog_agent_lost) pump(20);
    id = current_item(NULL);
    pos = play_wait_lease(LEASE_WAIT_MS, 1);
    if (pos > 0)
    {
        player_cmd(player, 13);                                         /* Pause */
        LOG("API play: the app went on to item %I64u; paused it at %I64d ms after %lu ms", id, pos, GetTickCount() - t0);
    }
    else if (pos == 0) LOG("API play: the app went on to item %I64u; not paused, still at 0 ms after %lu ms", id, GetTickCount() - t0);
    else LOG("API play: the app stopped, nothing to pause");
}

/* After the played item (`id`; 0 when not known, queue=single or the album fallback) was current or
 * was dispatched: 1 if the current item is `song`, -1 if the app went on (no item, or a real item
 * other than `id` and `before`; without `id`, with `single` only, a real item of another song),
 * 0 if undecided (`before` or `id` still current, a placeholder that stays). The agent's gap between
 * items shows as no item or a placeholder, so wait up to SKIP_ITEM_WAIT_MS for a real item first. */
static int skip_verdict(const char *song, UINT64 before, UINT64 id, int single)
{
    WCHAR wsong[32]; DWORD t0 = GetTickCount(); int r;
    MultiByteToWideChar(CP_UTF8, 0, song, -1, wsong, ARRAY_SIZE(wsong));
    for (;;)
    {
        struct player_status st; UINT64 cur; int real, match, wait;
        player_status(&st);
        cur = st.queue_item_id;
        real = st.has_item && wz(st.song_id)[0];
        match = real && !wcscmp(wz(st.song_id), wsong);
        player_status_free(&st);
        wait = 0;
        if (match) return 1;
        if (id && cur == id) return 0;
        if (cur == before && cur) return 0;
        if (!cur) { r = -1; wait = 1; }
        else if (!real) { r = 0; wait = 1; }                            /* a placeholder */
        else if (id) r = -1;
        else r = single ? -1 : 0;
        if (!wait) return r;
        if (GetTickCount() - t0 >= SKIP_ITEM_WAIT_MS || oslog_agent_lost) return r;
        pump(20);
    }
}

/* one go at the play flow of api_play: play_catalog, then with next= the pause, Play Next and play,
 * else wait_song_started(). Fills res, *queued, nid and o. Returns 1 if the song plays, 0 on a
 * timeout or if it did not start, -1 if the app skipped it. */
static int play_attempt(void *player, const struct play_request *req, struct play_result *res, UINT64 before,
                        const char *next, const char *next_album, int with_next, int *queued, char *nid, struct started *o)
{
    play_catalog(req, res);
    *queued = 0; nid[0] = 0;
    if (!res->found || FAILED(res->hr)) return 1;       /* answered as an error by the caller */
    if (with_next)
    {
        DWORD t0 = GetTickCount(); UINT64 id = res->queue_item_id; int w = 0;
        /* wait for the song's own queue item when the album was jumped into: right after the jump
         * the album's first track is still current, and a Pause sent then races the jump (the song
         * then starts by itself and the agent never re-decides the crossfade). Then wait until it
         * plays off 0 ms (wait_item), as api_play without next= does: a Pause at 0 ms, before the
         * agent's lease, left the lease unanswered and the agent went on to the autoplay feed
         * (5 of 10 retries). If the app skipped the song meanwhile, return -1 without pausing. */
        if (!id) id = wait_new_item(before, t0);
        if (id && !res->queue_item_id && req->single && skip_verdict(req->song, before, 0, 1) < 0) return -1;   /* the item is not the song */
        if (id) w = wait_item(id, t0);
        if (!w && id)   /* the item was current and went on (a later one, a gap, or none), or never was */
        {
            if (skip_verdict(req->song, before, id, req->single) < 0) return -1;
        }
        if (w)
        {
            player_cmd(player, 13);                                     /* Pause */
            *queued = queue_next_and_start(player, req->cc, next, next_album, nid, o);
            LOG("API play next=%s: %s, queue item %s, %d pause and play, started at %I64d ms after %lu ms",
                next, *queued ? "queued" : "not queued", nid[0] ? nid : "-", o->kicks, o->pos, GetTickCount() - t0);
        }
        else
        {
            LOG("API play next=%s: the played item did not show up (or stayed away) in %d ms, not queued", next, START_SWITCH_MS);
            return 0;                                                   /* a timeout, never retried */
        }
        {   /* skipped: the song was seen, and a different new item, or none, followed it */
            struct player_status st; WCHAR wsong[32]; int same;
            MultiByteToWideChar(CP_UTF8, 0, req->song, -1, wsong, ARRAY_SIZE(wsong));
            player_status(&st);
            same = st.has_item && !wcscmp(wz(st.song_id), wsong);
            player_status_free(&st);
            if (same) return o->pos > 0 ? 1 : 0;
            return id && skip_verdict(req->song, before, id, req->single) < 0 ? -1 : 0;   /* else `before` still current, or a placeholder */
        }
    }
    return wait_song_started(player, before, req->song, res->queue_item_id, req->single);
}

/* POST /play?song=<id>&album=<id>[&storefront=<cc>][&queue=single] or /play?album=<id>[&storefront=<cc>]
 * A song is played in its album (the album queued, starting at the song) unless queue=single.
 * &next=<song>&nextAlbum=<album>: that song is also queued as Play Next before the played one goes on,
 * so the agent's decision about a crossfade at its end has it: the agent decides when it starts an
 * item, and an item queued later only counts after a Pause and a Play. The played song is paused as
 * soon as it is the current item, the next one queued, then it is paused and played (about the
 * enqueue's time later; it may have played a moment).
 * If the app skips the song (its lease request fails), the whole flow runs once more in this request
 * (queue=single and the album action both replace the queue): answer retried:true; started:false
 * when the final attempt did not play (the wrong song is left paused). */
static void api_play(struct sreq *r)
{
    char song[32], album[32], cc[8], queue[16], next[32], next_album[32], nid[24] = "";
    int queued = 0, rc, retried = 0;
    struct play_request req; struct play_result res;
    struct started o = { 0 };
    void *player = get_player(); UINT64 before; int with_next;
    DWORD t_start, ms1 = 0;

    srv_param(r, "song", song, sizeof(song)); srv_param(r, "album", album, sizeof(album));
    srv_param(r, "queue", queue, sizeof(queue)); storefront_param(r, cc);
    if (!album[0] || !all_digits(album) || !all_digits(song) || !g_main_vm)
    { reply(r, 400, "{\"ok\":false,\"error\":\"need album=<id> (and song=<id> for a single song), numeric\"}"); return; }
    with_next = next_params(r, next, next_album);
    if (with_next < 0 || (with_next && !song[0]))
    { reply(r, 400, "{\"ok\":false,\"error\":\"next=<id> needs nextAlbum=<id> and a song, numeric\"}"); return; }

    t_start = GetTickCount();
    before = current_item(NULL);
    req.cc = cc; req.album = album; req.song = song; req.single = !strcmp(queue, "single");
    rc = play_attempt(player, &req, &res, before, next, next_album, with_next, &queued, nid, &o);
    if (rc == -1 && res.found && SUCCEEDED(res.hr) && !oslog_agent_lost && !api_quit_requested && GetTickCount() - t_start < 15000)
    {
        ms1 = res.ms;
        settle_skipped(player);
        before = current_item(NULL);
        LOG("API play: the app skipped song %s, playing it again", song);
        retried = 1;
        rc = play_attempt(player, &req, &res, before, next, next_album, with_next, &queued, nid, &o);
        LOG("API play: attempts took %lu ms and %lu ms", ms1, res.ms);
    }
    if (rc == -1) settle_skipped(player);
    if (!res.found && SUCCEEDED(res.hr))
    {
        r->status = 404;
        snprintf(r->body, sizeof(r->body), "{\"ok\":false,\"error\":\"item not found on the album page\",\"pageError\":%s,\"loadMs\":%lu}",
                 res.page_error ? "true" : "false", res.ms);
        return;
    }
    if (with_next) { next_reply(r, res.hr, res.ms, queued, nid, retried, rc == 1); return; }
    r->status = SUCCEEDED(res.hr) ? 200 : 500;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"loadMs\":%lu%s%s}", SUCCEEDED(res.hr) ? "true" : "false", res.hr, res.ms,
             retried ? ",\"retried\":true" : "", rc == 1 ? "" : ",\"started\":false");
}

/* POST /crossfade?on=0|1[&s=<seconds 1..12>] */
static void api_crossfade(struct sreq *r)
{
    char on[8], sec[8]; int secs, now_on, now_s; HRESULT hr;
    srv_param(r, "on", on, sizeof(on)); srv_param(r, "s", sec, sizeof(sec));
    secs = sec[0] && all_digits(sec) ? atoi(sec) : -1;
    if ((strcmp(on, "0") && strcmp(on, "1")) || (sec[0] && (secs < 1 || secs > 12)) || !get_playback_settings())
    { reply(r, 400, "{\"ok\":false,\"error\":\"need on=0|1 and optionally s=<seconds 1..12>\"}"); return; }
    hr = crossfade_set(on[0] == '1', secs > 0 ? secs : 0);
    pump(100);
    crossfade_get(&now_on, &now_s);
    LOG("API crossfade on=%s s=%s -> %08lx, now on=%d %d s", on, sec, hr, now_on, now_s);
    r->status = SUCCEEDED(hr) ? 200 : 500;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"crossfade\":{\"on\":%s,\"seconds\":%d}}",
             SUCCEEDED(hr) ? "true" : "false", hr, now_on ? "true" : "false", now_s);
}

/* Autoplay asked for while the service had played nothing yet: the app takes the call but keeps
 * the setting as it was, so it is set again once something plays (api_idle). -1: nothing pending. */
static int autoplay_wanted = -1;

/* POST /autoplay?on=0|1 */
static void api_autoplay(struct sreq *r)
{
    char on[8]; HRESULT hr; int want, now;
    srv_param(r, "on", on, sizeof(on));
    if (strcmp(on, "0") && strcmp(on, "1")) { reply(r, 400, "{\"ok\":false,\"error\":\"need on=0|1\"}"); return; }
    want = on[0] == '1';
    hr = queue_set_autoplay(want);
    for (int i = 0; i < 20 && SUCCEEDED(hr) && queue_autoplay() != want; i++) pump(50);
    now = queue_autoplay();
    autoplay_wanted = SUCCEEDED(hr) && now != want ? want : -1;
    LOG("API autoplay %s -> %08lx, now %d%s", on, hr, now, autoplay_wanted >= 0 ? " (set again once something plays)" : "");
    r->status = FAILED(hr) ? 500 : autoplay_wanted >= 0 ? 202 : 200;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"autoplay\":%s%s}",
             SUCCEEDED(hr) ? "true" : "false", hr, now ? "true" : "false",
             autoplay_wanted >= 0 ? ",\"pending\":true" : "");
}

/* quick /volume commands not logged yet (api_command), the last value and how many */
static struct { double v; int n; ULONGLONG tick; } volume_log;

static const char *state_name(const struct player_status *st)
{
    return st->playing ? "playing" : st->paused ? "paused" : "stopped";
}

/* Between requests (main loop, every 100 ms): api_watch() each time, the rest once a second at most: a line when the wall clock jumps against the tick count
 * (a host suspend, if Wine's tick count stops in it), and once a second at most from one status read:
 * a line per playing/paused/stopped or item change, a heartbeat every 10 minutes, a pending /autoplay
 * once something plays (at most every 2 s), the saved volume set again on each new item that
 * plays at another one (PlayerState can start a run at a stale value), and the last of a burst of
 * quick /volume commands. Nothing here waits for an async call, so no request runs inside it. */
#define HEARTBEAT_MS (10 * 60 * 1000)
void api_idle(void)
{
    static ULONGLONG last_tick, last_status, last_beat, last_autoplay; static INT64 last_wall;
    static UINT64 last_item, volume_item; static int volume_tries; static const char *last_state;
    struct player_status st; HRESULT hr; FILETIME ft; ULONGLONG tick = GetTickCount64(); INT64 wall; UINT64 item;

    api_watch();
    GetSystemTimeAsFileTime(&ft);
    wall = (INT64)(((ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000);
    if (last_tick)
    {
        INT64 jump = (wall - last_wall) - (INT64)(tick - last_tick);
        if (jump > 10000) LOG("clock: the wall clock moved %I64d s more than the tick count (a host suspend?)", jump / 1000);
        else if (jump < -10000) LOG("clock: the wall clock went back %I64d s against the tick count", -jump / 1000);
    }
    last_tick = tick; last_wall = wall;
    if (volume_log.n && tick - volume_log.tick >= 1000)
    {
        LOG("API volume %.3f (the last of %d quick ones)", volume_log.v, volume_log.n);
        volume_log.n = 0;
    }
    if (last_status && tick - last_status < 1000) return;
    last_status = tick;

    player_status(&st);
    item = st.has_item ? st.queue_item_id : 0;
    if (state_name(&st) != last_state || item != last_item)
    {
        LOG("state: %s, item %I64u (song %s) at %I64d ms", state_name(&st), item, item ? ws(st.song_id) : "-", st.position_ms);
        last_state = state_name(&st); last_item = item;
    }
    if (!last_beat || tick - last_beat >= HEARTBEAT_MS)
    {
        LOG("heartbeat: tick %I64u ms, %s, item %I64u at %I64d ms, volume %.3f", tick, state_name(&st), item, st.position_ms, st.volume);
        crtheap_log();
        last_beat = tick;
    }
    if (autoplay_wanted >= 0 && queue_autoplay() == autoplay_wanted) autoplay_wanted = -1;
    if (autoplay_wanted >= 0 && st.playing && tick - last_autoplay >= 2000)
    {
        last_autoplay = tick;
        hr = queue_set_autoplay(autoplay_wanted);
        LOG("autoplay %d set again after playback started -> %08lx, now %d", autoplay_wanted, hr, queue_autoplay());
    }
    if (st.playing && item && volume_saved() >= 0)
    {   /* not waited for, so nothing here pumps (and runs requests): the next pass (1 s on) looks
         * again, up to 3 times per item, which also covers a /volume that overtook this one */
        if (item != volume_item) { volume_item = item; volume_tries = 0; }
        if (volume_tries < 3 && fabs(st.volume - volume_saved()) > 0.005)
        {
            volume_tries++;
            hr = volume_start(volume_saved());
            LOG("volume %.3f set again after playback started (it was %.3f, try %d) -> %08lx",
                volume_saved(), st.volume, volume_tries, hr);
        }
        else volume_tries = 3;
    }
    player_status_free(&st);
}

/* POST /enqueue?song=<id>&album=<id>[&storefront=<cc>][&at=next|end]: Play Next (default) or Add to Queue */
static void api_enqueue(struct sreq *r)
{
    char song[32], album[32], cc[8], at[8];
    struct play_request req; struct play_result res; struct player_status st; int playing;

    srv_param(r, "song", song, sizeof(song)); srv_param(r, "album", album, sizeof(album));
    srv_param(r, "storefront", cc, sizeof(cc));
    if (!cc[0] && !GetEnvironmentVariableA("AM_STOREFRONT", cc, sizeof(cc))) strcpy(cc, "us");
    if (!all_lower(cc)) strcpy(cc, "us");
    if (!album[0] || !song[0] || !all_digits(album) || !all_digits(song) || !g_main_vm)
    { reply(r, 400, "{\"ok\":false,\"error\":\"need song=<id>&album=<id>, numeric\"}"); return; }
    srv_param(r, "at", at, sizeof(at));
    if (at[0] && strcmp(at, "next") && strcmp(at, "end"))
    { reply(r, 400, "{\"ok\":false,\"error\":\"at must be next or end\"}"); return; }
    player_status(&st);
    playing = st.has_item && st.queue_item_id;
    player_status_free(&st);
    if (!playing) { reply(r, 409, "{\"ok\":false,\"error\":\"nothing playing\"}"); return; }

    req.cc = cc; req.album = album; req.song = song; req.single = 0;
    play_enqueue(&req, &res, !strcmp(at, "end"));
    if (api_quit_requested) { reply(r, 503, "{\"error\":\"the service is quitting\"}"); return; }   /* answered meanwhile */
    if (!res.found && SUCCEEDED(res.hr))
    {
        r->status = 404;
        snprintf(r->body, sizeof(r->body), "{\"ok\":false,\"error\":\"item not found on the album page\",\"pageError\":%s,\"loadMs\":%lu}",
                 res.page_error ? "true" : "false", res.ms);
        return;
    }
    {   /* queueItemId "" when the song did not show up in the queue within 5 s */
        char id[24] = "";
        if (res.queue_item_id) sprintf(id, "%I64u", res.queue_item_id);
        r->status = SUCCEEDED(res.hr) ? 200 : 500;
        snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"queueItemId\":\"%s\",\"loadMs\":%lu}",
                 SUCCEEDED(res.hr) ? "true" : "false", res.hr, id, res.ms);
    }
}

static int up_find(const struct queue_entry *up, int n, UINT64 id)
{
    for (int i = 0; i < n; i++) if (up[i].id == id) return i;
    return -1;
}

static int id_listed(const UINT64 *ids, int n, UINT64 id)
{
    for (int i = 0; i < n; i++) if (ids[i] == id) return 1;
    return 0;
}

/* POST /dequeue[?id=<queueItemId>]: that item, or everything after the current one except autoplay.
 * Never the current item: the sections still list it as up next for a moment after a track change */
static void api_dequeue(struct sreq *r)
{
    static struct queue_entry up[VEC_MAX]; static UINT64 ids[VEC_MAX];
    char id[32], rid[24]; struct player_status st; UINT64 cur, now, head = 0; int n = 0, raced; HRESULT hr;
    srv_param(r, "id", id, sizeof(id));
    if (id[0] && !all_digits(id)) { reply(r, 400, "{\"ok\":false,\"error\":\"id must be a numeric queueItemId\"}"); return; }
    player_status(&st);
    cur = st.has_item ? st.queue_item_id : 0;
    player_status_free(&st);
    if (id[0]) { if ((ids[n] = _strtoui64(id, NULL, 10)) != cur) n++; }
    else
    {
        int m = queue_upcoming(up, ARRAY_SIZE(up), 0);
        for (int i = 0; i < m; i++) if (up[i].id != cur) ids[n++] = up[i].id;
    }
    /* the list was read after the current item; look again right before deleting, as the agent can
     * move on to the next item between the two. Pump first so that its callbacks reach the model.
     * Some window remains (nothing locks the two processes), so an item that became current
     * meanwhile is reported as raced */
    pump(10);
    player_status(&st);
    cur = st.has_item ? st.queue_item_id : 0;
    player_status_free(&st);
    for (int i = 0; i < n; i++) if (ids[i] == cur) ids[i--] = ids[--n];
    if (n) { struct queue_entry h[2]; int m = queue_upcoming(h, 2, 1); for (int i = 0; i < m; i++) if (h[i].id != cur) { head = h[i].id; break; } }
    hr = queue_delete(ids, n);
    pump(100);
    player_status(&st);
    now = st.has_item ? st.queue_item_id : 0;
    player_status_free(&st);
    raced = n && now != cur && id_listed(ids, n, now);
    if (n && !now && cur && id_listed(ids, n, head))
    {   /* no item: the deleted head was current (the agent stops, also with items left), or the queue
         * ran out at the end of the track. Only the first leaves something the client expects to play */
        int m = queue_upcoming(up, ARRAY_SIZE(up), queue_autoplay());
        for (int i = 0; i < m && !raced; i++) raced = up[i].id != cur && !id_listed(ids, n, up[i].id);
        /* a race leaves the agent stopped for good; one that moves on within 1 s was between items */
        for (int i = 0; i < 9 && raced; i++)
        {
            pump(100);
            player_status(&st);
            if (st.has_item) raced = 0;
            player_status_free(&st);
        }
    }
    LOG("API dequeue id=%s: %d item(s) -> %08lx%s", id[0] ? id : "(all upcoming)", n, hr, raced ? " (raced: the current item changed meanwhile)" : "");
    r->status = SUCCEEDED(hr) ? 200 : 500;
    rid[0] = 0;
    if (raced && now) snprintf(rid, sizeof(rid), "%I64u", now);
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"removed\":%d%s%s%s}", SUCCEEDED(hr) ? "true" : "false", hr, n,
             raced ? ",\"raced\":true,\"queueItemId\":\"" : "", rid, raced ? "\"" : "");
}

/* the queue after the current item, without it (the sections still list it for a moment after a track change) */
static int up_list(struct queue_entry *up, UINT64 cur)
{
    int m = queue_upcoming(up, VEC_MAX, 1), n = 0;
    for (int i = 0; i < m; i++) if (up[i].id != cur) up[n++] = up[i];
    return n;
}

/* POST /move?id=<qid>[,<qid>...]&before=<qid> | &after=<qid>: the call itself only moves items before another */
static void api_move(struct sreq *r)
{
    static struct queue_entry up[VEC_MAX]; static UINT64 ids[32];
    char list[512], b[24], a[24], one[24], bad[96]; const char *p, *target; int by_before, n = 0, m, pos, placed = 0, noop = 0, after_cur;
    struct player_status st; UINT64 cur, tid; HRESULT hr = S_OK;
    srv_param(r, "id", list, sizeof(list)); srv_param(r, "before", b, sizeof(b)); srv_param(r, "after", a, sizeof(a));
    by_before = !!b[0];
    target = by_before ? b : a;
    snprintf(bad, sizeof(bad), "{\"ok\":false,\"error\":\"need id=<queueItemId>[,...] and before=<queueItemId> or after=<queueItemId>, numeric\"}");
    if (!list[0] || (b[0] != 0) == (a[0] != 0) || !all_digits(target) || strlen(target) > 20) { reply(r, 400, bad); return; }
    tid = _strtoui64(target, NULL, 10);
    for (p = list; *p; )
    {
        size_t len = strcspn(p, ",");
        if (!len || len > 20 || n >= (int)ARRAY_SIZE(ids)) { reply(r, 400, bad); return; }
        memcpy(one, p, len); one[len] = 0;
        if (!all_digits(one)) { reply(r, 400, bad); return; }
        ids[n] = _strtoui64(one, NULL, 10);
        for (int i = 0; i < n; i++) if (ids[i] == ids[n]) { reply(r, 400, bad); return; }
        if (ids[n] == tid) { reply(r, 400, bad); return; }
        n++;
        p += len;
        if (*p && !*++p) { reply(r, 400, bad); return; }   /* a trailing comma */
    }
    player_status(&st);
    cur = st.has_item ? st.queue_item_id : 0;
    player_status_free(&st);
    for (int i = 0; i < n; i++)
        if (cur && ids[i] == cur) { reply(r, 409, "{\"ok\":false,\"error\":\"the current item cannot be moved\"}"); return; }
    if (by_before && cur && tid == cur) { reply(r, 400, "{\"ok\":false,\"error\":\"before cannot be the current item (use after=)\"}"); return; }
    m = up_list(up, cur);
    after_cur = !by_before && cur && tid == cur;
    for (int i = 0; i <= n; i++)
    {
        UINT64 id = i < n ? ids[i] : tid;
        if (i == n && after_cur) break;
        if ((pos = up_find(up, m, id)) < 0)
        {
            snprintf(r->body, sizeof(r->body), "{\"ok\":false,\"error\":\"queue item not found\",\"id\":\"%I64u\"}", id);
            r->status = 404; return;
        }
        if (up[pos].kind == QUEUE_AUTOPLAY) { reply(r, 409, "{\"ok\":false,\"error\":\"autoplay items cannot be moved\"}"); return; }
    }
    if (by_before) hr = queue_move_before(ids, n, tid);
    else
    {
        int y = -1;   /* the first item after the target that is not being moved */
        for (int i = (after_cur ? 0 : up_find(up, m, tid) + 1); i < m; i++)
            if (up[i].kind != QUEUE_AUTOPLAY && !id_listed(ids, n, up[i].id)) { y = i; break; }
        if (y >= 0) hr = queue_move_before(ids, n, up[y].id);
        else if (after_cur)
        {   /* every movable item is among the ids: nothing to do if they already are in that order, else the first n-1 go before the last */
            int k = 0;
            for (int i = 0; i < m && noop >= 0; i++)
                if (up[i].kind != QUEUE_AUTOPLAY && (k >= n || up[i].id != ids[k++])) noop = -1;
            if (noop >= 0) noop = 1;
            else { noop = 0; hr = queue_move_before(ids, n - 1, ids[n - 1]); }
        }
        else
        {   /* the target is the last: ids before it, then it before the first of them */
            hr = queue_move_before(ids, n, tid);
            if (SUCCEEDED(hr)) hr = queue_move_before(&tid, 1, ids[0]);
        }
    }
    /* the app applies the move ~150 ms after the call returns: look until it shows, 1 s at most */
    for (DWORD t1 = GetTickCount(); ; )
    {
        if (!noop) pump(50);
        m = up_list(up, cur);
        pos = up_find(up, m, ids[0]);
        placed = 0;
        if (noop) placed = 1;
        else if (pos >= 0 && pos + n <= m)
        {
            placed = 1;
            for (int i = 0; i < n; i++) if (up[pos + i].id != ids[i]) placed = 0;
            if (placed && by_before) placed = pos + n < m && up[pos + n].id == tid;
            else if (placed) placed = after_cur ? pos == 0 : pos > 0 && up[pos - 1].id == tid;
        }
        if (placed || FAILED(hr) || GetTickCount() - t1 >= 1000) break;
    }
    LOG("API move id=%s %s=%s -> %08lx, placed %d", list, by_before ? "before" : "after", target, hr, placed);
    r->status = SUCCEEDED(hr) ? 200 : 500;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"moved\":%d,\"placed\":%s}",
             SUCCEEDED(hr) ? "true" : "false", hr, noop ? 0 : n, placed ? "true" : "false");
}

/* POST /shuffle?mode=off|tracks|albums and POST /repeat?mode=off|all|one */
static void api_mode(struct sreq *r)
{
    int shuffle = !strcmp(r->path, "/shuffle"), got = 0; char m[16]; void *act = NULL; HRESULT hr; struct player_status st;
    srv_param(r, "mode", m, sizeof(m));
    hr = shuffle ? player_set_shuffle(m, &act) : player_set_repeat(m, &act);
    if (hr == E_INVALIDARG)
    { reply(r, 400, shuffle ? "{\"ok\":false,\"error\":\"need mode=off|tracks|albums\"}" : "{\"ok\":false,\"error\":\"need mode=off|all|one\"}"); return; }
    api_command(r, hr, act);   /* waits for the async action and logs the line */
    for (int i = 0; i < 20; i++)
    {
        player_status(&st);
        got = !strcmp(shuffle ? shuffle_name(st.shuffle) : repeat_name(st.repeat), m);
        player_status_free(&st);
        if (got || FAILED(hr)) break;
        pump(50);
    }
    player_status(&st);
    r->status = FAILED(hr) ? 500 : got ? 200 : 202;
    snprintf(r->body, sizeof(r->body), "{\"ok\":%s,\"hresult\":\"%08lx\",\"%s\":\"%s\"%s}", SUCCEEDED(hr) ? "true" : "false", hr,
             shuffle ? "shuffle" : "repeat", shuffle ? shuffle_name(st.shuffle) : repeat_name(st.repeat),
             SUCCEEDED(hr) && !got ? ",\"pending\":true" : "");
    player_status_free(&st);
}

/* POST /pause /resume /stop /previous: IPlayer methods without arguments (/next: api_next()) */
static const struct { const char *path; int slot; } simple_cmds[] = {
    { "/resume", 12 }, { "/pause", 13 }, { "/stop", 14 }, { "/previous", 16 },
};

/* Answer a player command once AMP.Services has run it (a few ms, on its own threads; 0.5 s at most):
 * commands in flight together reach the agent in any order, so the next request must not start before
 * (of several /volume queued behind an /enqueue the last one did not always win). */
static void api_command(struct sreq *r, HRESULT hr, void *act)
{
    HRESULT err = S_OK; INT32 as = 1; DWORD t0 = GetTickCount(); char arg[32] = "", v[32], how[32] = "";
    api_result(r, hr);
    if (SUCCEEDED(hr) && act) { as = await_async(act, 5, 100, &err); IUnknown_Release((IUnknown *)act); }
    /* one line per command, with the arguments as parsed (not the query as sent) */
    if (!strcmp(r->path, "/seek")) snprintf(arg, sizeof(arg), " %I64d ms", _atoi64(srv_param(r, "ms", v, sizeof(v))));
    else if (!strcmp(r->path, "/volume"))
    {
        double d = atof(srv_param(r, "v", v, sizeof(v)));
        snprintf(arg, sizeof(arg), " %.3f", d < 0 ? 0 : d > 1 ? 1 : d);
    }
    if (as == 0) strcpy(how, ", still running");
    else if (as != 1) snprintf(how, sizeof(how), ", async %d %08lx", as, err);
    if (!strcmp(r->path, "/volume") && SUCCEEDED(hr) && as == 1 && GetTickCount() - t0 <= 100 && !server_enqueue_running())
    {   /* a volume drag sends one per step: api_idle() logs the last of them once they stop */
        volume_log.v = atof(arg); volume_log.n++; volume_log.tick = GetTickCount64();
        return;
    }
    LOG("API %s%s -> %08lx (%lu ms%s)%s", r->path + 1, arg, hr, GetTickCount() - t0, how,
        server_enqueue_running() ? " during an enqueue" : "");
}

void api_handle(struct sreq *r)
{
    void *player = get_player(), *act = NULL; char v[32]; HRESULT hr;
    if (!strcmp(r->method, "GET") && !strcmp(r->path, "/status")) { api_status(r); return; }
    if (!strcmp(r->method, "GET") && !strcmp(r->path, "/queue")) { api_queue(r); return; }
    if (!strcmp(r->method, "GET") && !strcmp(r->path, "/lyrics")) { api_lyrics(r); return; }
    if (strcmp(r->method, "POST")) { reply(r, 405, "{\"error\":\"use POST (GET only for /status, /queue, /lyrics)\"}"); return; }
    if (!strcmp(r->path, "/quit")) { api_quit_requested = 1; server_set_rev(++api_rev); reply(r, 200, "{\"ok\":true}"); return; }
    /* requests queued behind a /quit must not start anything: the engine is being stopped */
    if (api_quit_requested) { reply(r, 503, "{\"error\":\"the service is quitting\"}"); return; }
    if (!player) { reply(r, 503, "{\"error\":\"player not ready\"}"); return; }
    for (int i = 0; i < (int)ARRAY_SIZE(simple_cmds); i++)
        if (!strcmp(r->path, simple_cmds[i].path))
        {
            hr = CALL1(player, simple_cmds[i].slot, &act);
            api_command(r, hr, act);
            return;
        }
    if (!strcmp(r->path, "/next")) api_next(r, player);
    else if (!strcmp(r->path, "/play")) api_play(r);
    else if (!strcmp(r->path, "/quality")) api_quality(r);
    else if (!strcmp(r->path, "/atmos")) api_atmos(r);
    else if (!strcmp(r->path, "/crossfade")) api_crossfade(r);
    else if (!strcmp(r->path, "/autoplay")) api_autoplay(r);
    else if (!strcmp(r->path, "/enqueue")) api_enqueue(r);
    else if (!strcmp(r->path, "/dequeue")) api_dequeue(r);
    else if (!strcmp(r->path, "/move")) api_move(r);
    else if (!strcmp(r->path, "/shuffle") || !strcmp(r->path, "/repeat")) api_mode(r);
    else if (!strcmp(r->path, "/seek"))
    {
        INT64 ticks = _atoi64(srv_param(r, "ms", v, sizeof(v))) * 10000;     /* TimeSpan: 100 ns units */
        /* a seek while a track that was just started is still at 0 ms is answered and lost (seen
         * with a /play and a /seek 16 ms after it): wait for it to start, 1.5 s at most */
        struct player_status st; DWORD t1 = GetTickCount(); int waited = 0;
        for (;;)
        {
            int starting;
            player_status(&st); starting = st.has_item && st.playing && st.position_ms <= 0; player_status_free(&st);
            if (!starting || GetTickCount() - t1 >= START_MOVE_MS) break;
            waited = 1; pump(20);
        }
        if (waited) LOG("API seek: waited %lu ms for the track to start", GetTickCount() - t1);
        hr = ((HRESULT (WINAPI *)(void *, INT64, boolean, void **))VT(player)[22])(player, ticks, FALSE, &act);
        api_command(r, hr, act);
    }
    else if (!strcmp(r->path, "/volume"))
    {
        double vol = atof(srv_param(r, "v", v, sizeof(v)));
        if (vol < 0) vol = 0;
        if (vol > 1) vol = 1;
        hr = ((HRESULT (WINAPI *)(void *, double, void **))VT(player)[27])(player, vol, &act);
        if (SUCCEEDED(hr)) volume_save(vol);
        api_command(r, hr, act);
    }
    else reply(r, 404, "{\"error\":\"unknown endpoint\"}");
}
