/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Local control API server: HTTP/1.1 + JSON on 127.0.0.1 (endpoints: api.c).
 *
 * A socket thread accepts connections (one short-lived thread each, at most 16) and queues
 * their requests for the main (UI) thread, which is the only thread allowed to talk to
 * AMP.Services; server_process() runs there, from the message loop, one request at a time in
 * order. The one exception: while a /enqueue runs, GET /status and POST /quit are answered, and so are
 * POST /pause, /resume and /volume when no other POST is queued ahead of them (server.c).
 * Every request must carry "Authorization: Bearer <token>"; the token is random per start and written to %LOCALAPPDATA%\AppleMusicWrapper\token (so only local programs
 * that can read the user's files get in, and web pages cannot drive it cross-site: there are
 * no CORS headers and the custom header forces a preflight that is refused).
 *
 *   GET  /status                              state + now playing
 *   GET  /status?wait=<ms>&rev=<n>            the same, but not before the status changed from that rev (or wait ms passed)
 *   GET  /queue[?history=<n>]                 every queue item
 *   GET  /lyrics[?song=<id>]                  lyrics of the playing or of a catalogue song
 *   POST /play?song=<id>&album=<id>[&storefront=<cc>][&queue=single][&next=<id>&nextAlbum=<id>]   play a catalogue song
 *   POST /play?album=<id>[&storefront=<cc>]             play a catalogue album
 *   POST /pause  /resume  /stop  /previous
 *   POST /next[?next=<id>&nextAlbum=<id>[&storefront=<cc>]]
 *   POST /seek?ms=<position>
 *   POST /volume?v=<0..1>
 *   POST /quality?q=aac|lossless|hires
 *   POST /crossfade?on=0|1[&s=<seconds>]       POST /autoplay?on=0|1
 *   POST /enqueue?song=<id>&album=<id>[&storefront=<cc>][&at=next|end]   Play Next / Add to Queue
 *   POST /dequeue[?id=<queueItemId>]
 *   POST /move?id=<queueItemId>[,<id>...]&before=<queueItemId> | &after=<queueItemId>
 *   POST /shuffle?mode=off|tracks|albums      POST /repeat?mode=off|all|one
 *   POST /quit                                shut the wrapper down
 */
#pragma once
#include <windows.h>
#include <stddef.h>

struct sreq
{
    struct sreq *next;
    char method[8], path[64], query[512];
    char body[8192];        /* response JSON */
    char *big;              /* heap response JSON, sent instead of body when set; freed with the request */
    int status;
    HANDLE done;
    int taken, finished, abandoned;   /* hand-over between the socket thread and the main thread, under srv_cs */
};

/* runs on the main thread, fills r->status and r->body */
typedef void (*server_handler)(struct sreq *r);

/* start listening; returns 0 on failure. token_path receives where the token was written. */
int server_start(int port, server_handler handler, WCHAR *token_path, size_t token_path_len);
/* run queued requests; called from the message loop on the main thread */
void server_process(void);
/* while held, server_process() takes no request (api_idle() runs a recovery of its own, which pumps) */
void server_hold(int on);
/* 1 while a POST /enqueue handler runs (main thread; also true in the requests answered inside it) */
int server_enqueue_running(void);
/* the status revision long polls wait on (set by api.c whenever the status changed) and how many of them wait now */
void server_set_rev(LONG rev);
int server_waiters(void);
/* value of a query parameter ("a=1&b=2"), or "" */
const char *srv_param(const struct sreq *r, const char *name, char *buf, size_t size);

/* building a JSON response in a fixed buffer */
struct json { char *b; size_t n, cap; int grow, failed; };
#define JSON_MAX (4u << 20)     /* a growing JSON gets no bigger than this */
void json_init(struct json *j, char *buf, size_t cap);
/* the same on the heap: grows up to JSON_MAX; failed is set on OOM or at the limit (b is then NULL or incomplete;
 * free it when done or hand it to the request's `big`) */
void json_init_heap(struct json *j, size_t cap);
void json_raw(struct json *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void json_str(struct json *j, const char *utf8);     /* a quoted, escaped string literal */
