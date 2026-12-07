/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* libampulse.so: names the agent's audio stream after the track being played, keeps a muted
 * stream muted on the next track (pa_stream_connect_playback, below), and logs what the stream
 * does (diagnostics, below).
 *
 * Linux library, preloaded (LD_PRELOAD) into the Wine session by bin/amd. Wine's
 * winepulse.so names every stream after the program; mixers show the client name (application.name,
 * "Apple Music" through PULSE_PROP_OVERRIDE) and the stream name (media.name), e.g. Plasma:
 * "Apple Music · <media.name>". amd.exe writes "<artist> - <title>" to the file named by
 * AM_MEDIA_NAME_FILE (src/medianame.c); this library uses it as media.name:
 *   - pa_stream_new: a new stream starts with the current name (Wine's own name when the file is
 *     empty or missing);
 *   - the mainloop's poll function (wrapped through pa_mainloop_set_poll_func) re-reads the file
 *     at most every 250 ms while streams exist and renames them with pa_stream_set_name.
 * winepulse holds its lock around pa_stream_new and while its mainloop thread runs (its poll
 * function drops it only around poll()), so all libpulse calls here are made under that lock.
 * Without AM_MEDIA_NAME_FILE the names are passed through untouched.
 * pa_stream_connect_playback drops winepulse's PA_STREAM_START_UNMUTED, so a muted stream stays
 * muted on the next track (see the function).
 * AM_AUDIO_RATE sets the mix format's sample rate winepulse probes (see mix_rate).
 *
 * Diagnostics (AM_AUDIO_DIAG: 0 off, 1 events and summaries (default), 2 also each stream's peak
 * level once a second). Lines go to stderr (amd.log) as "HH:MM:SS.mmm ampulse: stream N ...",
 * one write each, on events only:
 *   - connected (format), corked / uncorked, underflow #k (winepulse's underflow callback,
 *     chained), moved to another sink, sink suspended / resumed, ended (the stream's totals);
 *   - silent for 2 s while uncorked (every sample written below -80 dBFS) and audio again;
 *   - write gap: two pa_stream_write calls of an uncorked stream further apart than
 *     AM_AUDIO_DIAG_GAP_MS (default 60; winepulse writes about every 10 ms and the server holds
 *     about 70 ms), at most one line a second; no writes for 2 s while uncorked;
 *   - a summary every 10 minutes (writes, uncorked time, underflows, gaps, silence, peak).
 * pa_stream_write only updates counters (one pass over the buffer for its peak, no allocation, no
 * I/O); the lines are written from the mainloop's poll function, which runs at least every 250 ms
 * while streams exist. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <pulse/def.h>
#include <pulse/error.h>
#include <pulse/mainloop.h>
#include <pulse/sample.h>
#include <pulse/stream.h>

#define EXPORT __attribute__((visibility("default")))

#define SILENT       1e-4f            /* peak below this (-80 dBFS) counts as silence */
#define SILENT_MS    2000             /* report silence / no writes after this long */
#define SUMMARY_MS   (10 * 60 * 1000)

struct stats { unsigned long writes; unsigned underflows, gaps; int64_t uncorked_ms, silent_ms, max_gap; float peak; };
struct chained { pa_stream_notify_cb_t cb; void *ud; int set; };

struct tracked
{
    pa_stream *s; char *orig; char *applied;
    unsigned id; pa_sample_format_t fmt;
    struct chained underflow, moved, suspended;
    struct stats st;
    int corked;
    int64_t uncorked_at;              /* when the current uncorked span began, 0 while corked */
    int64_t counted_to;               /* uncorked time is counted up to here */
    int64_t last_write, silent_since, sec_start;
    int silent_reported, nowrite_reported, pend_silent;
    int64_t pend_audio_ms;            /* "audio again" after this much silence, 0 = none */
    unsigned gap_n; int64_t gap_max, gap_logged;
    float sec_peak, last_sec_peak; unsigned sec_seq, sec_logged;
};
struct pollwrap { pa_poll_func fn; void *ud; };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct tracked **streams;
static size_t nstreams, cap;
static char want[1024];               /* current name from the file, "" = Wine's own */
static struct timespec last_read;
static unsigned next_id;
static struct stats per;              /* since the last summary */
static int64_t per_start; static unsigned per_new;

static void *real(const char *name)
{
    void *p = dlsym(RTLD_NEXT, name), *h;
    /* winepulse.so's libpulse is a local dependency, not in the global scope RTLD_NEXT searches */
    if (!p && (h = dlopen("libpulse.so.0", RTLD_LAZY | RTLD_NOLOAD))) { p = dlsym(h, name); dlclose(h); }
    return p;
}

static const char *name_file(void)
{
    static const char *path; static int done;
    if (!done) { path = getenv("AM_MEDIA_NAME_FILE"); if (path && !*path) path = NULL; done = 1; }
    return path;
}

static int diag(void)
{
    static int level = -1;
    if (level < 0) { const char *v = getenv("AM_AUDIO_DIAG"); level = v && *v ? atoi(v) : 1; if (level < 0) level = 0; }
    return level;
}

static int64_t gap_ms(void)
{
    static int64_t ms;
    if (!ms) { const char *v = getenv("AM_AUDIO_DIAG_GAP_MS"); ms = v && atoi(v) > 0 ? atoi(v) : 60; }
    return ms;
}

static int tracking(void) { return name_file() || diag(); }

static int64_t now_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* one line to stderr, stamped with the local wall time like wrapper/src/log.c; never in the write path */
static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
    char buf[512]; struct timespec ts; struct tm tm; va_list ap; int pre, len;
    clock_gettime(CLOCK_REALTIME, &ts); localtime_r(&ts.tv_sec, &tm);
    pre = snprintf(buf, sizeof(buf), "\n%02d:%02d:%02d.%03ld ampulse: ", tm.tm_hour, tm.tm_min, tm.tm_sec,
                   ts.tv_nsec / 1000000);
    va_start(ap, fmt); len = vsnprintf(buf + pre, sizeof(buf) - pre - 1, fmt, ap); va_end(ap);
    if (len < 0) len = 0;
    if (len > (int)sizeof(buf) - pre - 1) len = sizeof(buf) - pre - 1;
    buf[pre + len] = '\n';
    if (write(2, buf, pre + len + 1) < 0) { /* nothing to do */ }
}

static struct tracked *find(const pa_stream *s)
{
    size_t i;
    for (i = 0; i < nstreams; i++) if (streams[i]->s == s) return streams[i];
    return NULL;
}

/* re-read the file into want; called with lock held */
static void read_name(void)
{
    char buf[sizeof(want)]; ssize_t n = 0; int fd;
    clock_gettime(CLOCK_MONOTONIC, &last_read);
    if ((fd = open(name_file(), O_RDONLY | O_CLOEXEC)) >= 0) { n = read(fd, buf, sizeof(buf) - 1); close(fd); }
    if (n < 0) n = 0;
    buf[n] = 0;
    strcpy(want, buf);
}

static int due(void)
{
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - last_read.tv_sec) * 1000 + (now.tv_nsec - last_read.tv_nsec) / 1000000 >= 250;
}

/* peak of one buffer, 0..1; -1 for a format not metered */
static float peak_of(const void *data, size_t bytes, pa_sample_format_t f)
{
    size_t i, n; int64_t m = 0;
    switch (f)
    {
    case PA_SAMPLE_FLOAT32NE:
    {
        const float *p = data; float fm = 0;
        for (i = 0, n = bytes / 4; i < n; i++) { float v = p[i] < 0 ? -p[i] : p[i]; if (v > fm) fm = v; }
        return fm;
    }
    case PA_SAMPLE_S16NE:
    {
        const int16_t *p = data;
        for (i = 0, n = bytes / 2; i < n; i++) { int v = p[i] < 0 ? -p[i] : p[i]; if (v > m) m = v; }
        return m / 32768.f;
    }
    case PA_SAMPLE_S32NE:
    {
        const int32_t *p = data;
        for (i = 0, n = bytes / 4; i < n; i++) { int64_t v = p[i] < 0 ? -(int64_t)p[i] : p[i]; if (v > m) m = v; }
        return m / 2147483648.f;
    }
    case PA_SAMPLE_S24_32NE:
    {
        const uint32_t *p = data;
        for (i = 0, n = bytes / 4; i < n; i++)
        { int32_t v = (int32_t)(p[i] << 8) >> 8; if (v < 0) v = -v; if (v > m) m = v; }
        return m / 8388608.f;
    }
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    case PA_SAMPLE_S24LE:
    {
        const uint8_t *p = data;
        for (i = 0, n = bytes / 3; i < n; i++, p += 3)
        {
            int32_t v = (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8) >> 8;
            if (v < 0) v = -v;
            if (v > m) m = v;
        }
        return m / 8388608.f;
    }
#endif
    case PA_SAMPLE_U8:
    {
        const uint8_t *p = data;
        for (i = 0; i < bytes; i++) { int v = p[i] - 128; if (v < 0) v = -v; if (v > m) m = v; }
        return m / 128.f;
    }
    default: return -1;
    }
}

/* count the uncorked time up to now (in the stream's totals and in this summary period) */
static void count_uncorked(struct tracked *t, int64_t now)
{
    if (t->corked || !t->counted_to) return;
    t->st.uncorked_ms += now - t->counted_to;
    per.uncorked_ms += now - (t->counted_to > per_start ? t->counted_to : per_start);
    t->counted_to = now;
}

static void set_corked(struct tracked *t, int corked, int64_t now)
{
    if (corked == t->corked) return;
    if (corked) count_uncorked(t, now);
    t->corked = corked;
    t->uncorked_at = t->counted_to = corked ? 0 : now;
    t->silent_since = 0; t->silent_reported = 0; t->nowrite_reported = 0;
}

/* pa_stream_write's bookkeeping: counters only, called with lock held */
static void on_write(struct tracked *t, const void *data, size_t bytes)
{
    int64_t now = now_ms(), prev = t->last_write;
    float pk = data ? peak_of(data, bytes, t->fmt) : -1;

    t->last_write = now; t->nowrite_reported = 0;
    t->st.writes++; per.writes++;
    if (pk > t->st.peak) t->st.peak = pk;
    if (pk > per.peak) per.peak = pk;
    if (pk > t->sec_peak) t->sec_peak = pk;
    if (!t->sec_start) t->sec_start = now;
    else if (now - t->sec_start >= 1000)
    { t->last_sec_peak = t->sec_peak; t->sec_peak = 0; t->sec_start = now; t->sec_seq++; }
    if (t->corked) return;

    if (prev && prev >= t->uncorked_at)     /* the previous write was in this uncorked span */
    {
        int64_t gap = now - prev;
        if (gap > t->st.max_gap) t->st.max_gap = gap;
        if (gap > per.max_gap) per.max_gap = gap;
        if (gap >= gap_ms())
        { t->st.gaps++; per.gaps++; t->gap_n++; if (gap > t->gap_max) t->gap_max = gap; }
        if (pk >= 0 && pk < SILENT) { t->st.silent_ms += gap; per.silent_ms += gap; }
    }
    if (pk < 0) return;
    if (pk < SILENT)
    {
        if (!t->silent_since) t->silent_since = now;
        else if (!t->silent_reported && now - t->silent_since >= SILENT_MS) t->silent_reported = t->pend_silent = 1;
    }
    else
    {
        if (t->silent_reported) t->pend_audio_ms = now - t->silent_since;
        t->silent_since = 0; t->silent_reported = 0;
    }
}

static void say_stats(const char *what, const struct stats *s)
{
    say("%s: %lu writes, %lld s uncorked, %u underflows, %u write gaps >= %lld ms (longest %lld ms), "
        "%.1f s silent, peak %.3f", what, s->writes, (long long)(s->uncorked_ms / 1000), s->underflows,
        s->gaps, (long long)gap_ms(), (long long)s->max_gap, s->silent_ms / 1000.0, s->peak < 0 ? 0 : s->peak);
}

/* the event lines the write path left pending; called on the mainloop thread with lock held */
static void report(struct tracked *t, int64_t now)
{
    if (t->pend_silent) { t->pend_silent = 0; say("stream %u silent for %d s while uncorked", t->id, SILENT_MS / 1000); }
    if (t->pend_audio_ms)
    { say("stream %u audio again after %.1f s of silence", t->id, t->pend_audio_ms / 1000.0); t->pend_audio_ms = 0; }
    if (t->gap_n && now - t->gap_logged >= 1000)
    {
        if (t->gap_n == 1) say("stream %u write gap %lld ms", t->id, (long long)t->gap_max);
        else say("stream %u %u write gaps, longest %lld ms", t->id, t->gap_n, (long long)t->gap_max);
        t->gap_n = 0; t->gap_max = 0; t->gap_logged = now;
    }
    if (!t->corked && !t->nowrite_reported
        && now - (t->last_write > t->uncorked_at ? t->last_write : t->uncorked_at) >= SILENT_MS)
    { t->nowrite_reported = 1; say("stream %u no writes for %d s while uncorked", t->id, SILENT_MS / 1000); }
    if (diag() >= 2 && t->sec_seq != t->sec_logged)
    { t->sec_logged = t->sec_seq; say("stream %u peak %.3f", t->id, t->last_sec_peak < 0 ? 0 : t->last_sec_peak); }
}

static void summary(int64_t now)
{
    char what[64]; size_t i;
    if (!per_start) { per_start = now; return; }
    if (now - per_start < SUMMARY_MS) return;
    for (i = 0; i < nstreams; i++) count_uncorked(streams[i], now);
    if (nstreams || per.writes || per.underflows)
    {
        snprintf(what, sizeof(what), "last %lld min, %zu streams (%u new)", (long long)((now - per_start) / 60000),
                 nstreams, per_new);
        say_stats(what, &per);
    }
    memset(&per, 0, sizeof(per)); per_new = 0; per_start = now;
}

/* rename what is ready, forget what has ended; called on the mainloop thread with lock held */
static void apply(void)
{
    static pa_stream_state_t (*get_state)(const pa_stream *);
    static pa_operation *(*set_name)(pa_stream *, const char *, pa_stream_success_cb_t, void *);
    static void (*op_unref)(pa_operation *);
    static void (*s_unref)(pa_stream *);
    int64_t now = now_ms();
    size_t i = 0;

    if (!get_state && (!(get_state = real("pa_stream_get_state")) || !(set_name = real("pa_stream_set_name"))
                       || !(op_unref = real("pa_operation_unref")) || !(s_unref = real("pa_stream_unref"))))
    { get_state = NULL; return; }
    while (i < nstreams)
    {
        struct tracked *t = streams[i];
        pa_stream_state_t st = get_state(t->s);
        if (diag()) report(t, now);
        if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED)
        {
            if (diag() && t->st.writes)
            {
                char what[32];
                count_uncorked(t, now);
                snprintf(what, sizeof(what), "stream %u ended", t->id);
                say_stats(what, &t->st);
            }
            s_unref(t->s); free(t->orig); free(t->applied); free(t);
            streams[i] = streams[--nstreams];
            continue;
        }
        if (name_file() && st == PA_STREAM_READY)
        {
            const char *name = want[0] ? want : t->orig;
            if (!t->applied || strcmp(t->applied, name))
            {
                pa_operation *op = set_name(t->s, name, NULL, NULL);
                if (op) { op_unref(op); free(t->applied); t->applied = strdup(name); }
            }
        }
        i++;
    }
    if (diag()) summary(now);
}

static int poll_wrapper(struct pollfd *fds, unsigned long nfds, int timeout, void *ud)
{
    struct pollwrap *w = ud;
    pthread_mutex_lock(&lock);
    if (nstreams)
    {
        if (name_file() && due()) read_name();
        apply();
        if (nstreams && (timeout < 0 || timeout > 250)) timeout = 250;   /* keep checking while paused */
    }
    pthread_mutex_unlock(&lock);
    if (w->fn) return w->fn(fds, nfds, timeout, w->ud);
    return poll(fds, nfds, timeout);
}

EXPORT void pa_mainloop_set_poll_func(pa_mainloop *m, pa_poll_func fn, void *ud)
{
    static void (*orig)(pa_mainloop *, pa_poll_func, void *);
    struct pollwrap *w;
    if (!orig && !(orig = real("pa_mainloop_set_poll_func"))) abort();
    if (!tracking() || !(w = malloc(sizeof(*w)))) { orig(m, fn, ud); return; }
    w->fn = fn; w->ud = ud;                           /* kept for the mainloop's lifetime */
    orig(m, poll_wrapper, w);
}

/* Chained stream callbacks: ours runs first, then winepulse's. They run on the mainloop thread,
 * outside the poll function, so they may log; libpulse drops them when the stream ends, before
 * apply() frees the struct. */
static void on_underflow(pa_stream *s, void *ud)
{
    struct tracked *t = ud; pa_stream_notify_cb_t cb; void *cud;
    pthread_mutex_lock(&lock);
    t->st.underflows++; per.underflows++;
    say("stream %u underflow #%u (%.1f s after uncork)", t->id, t->st.underflows,
        t->uncorked_at ? (now_ms() - t->uncorked_at) / 1000.0 : 0.0);
    cb = t->underflow.cb; cud = t->underflow.ud;
    pthread_mutex_unlock(&lock);
    if (cb) cb(s, cud);
}

static void on_moved(pa_stream *s, void *ud)
{
    static const char *(*dev)(const pa_stream *);
    struct tracked *t = ud; pa_stream_notify_cb_t cb; void *cud; const char *name = NULL;
    if (dev || (dev = real("pa_stream_get_device_name"))) name = dev(s);
    pthread_mutex_lock(&lock);
    say("stream %u moved to %s", t->id, name ? name : "?");
    cb = t->moved.cb; cud = t->moved.ud;
    pthread_mutex_unlock(&lock);
    if (cb) cb(s, cud);
}

static void on_suspended(pa_stream *s, void *ud)
{
    static int (*is_susp)(const pa_stream *);
    struct tracked *t = ud; pa_stream_notify_cb_t cb; void *cud; int susp = -1;
    if (is_susp || (is_susp = real("pa_stream_is_suspended"))) susp = is_susp(s);
    pthread_mutex_lock(&lock);
    say("stream %u sink %s", t->id, susp < 0 ? "suspend state changed" : susp ? "suspended" : "resumed");
    cb = t->suspended.cb; cud = t->suspended.ud;
    pthread_mutex_unlock(&lock);
    if (cb) cb(s, cud);
}

typedef void (*setter_t)(pa_stream *, pa_stream_notify_cb_t, void *);

/* winepulse sets a callback: keep it to chain, install ours instead (when diagnostics are on) */
static void set_chained(pa_stream *s, pa_stream_notify_cb_t cb, void *ud, setter_t orig,
                        size_t slot, pa_stream_notify_cb_t ours)
{
    struct tracked *t;
    pthread_mutex_lock(&lock);
    t = diag() ? find(s) : NULL;
    if (t)
    {
        struct chained *c = (struct chained *)((char *)t + slot);
        c->cb = cb; c->ud = ud; c->set = 1;
    }
    pthread_mutex_unlock(&lock);
    if (t) orig(s, ours, t);
    else orig(s, cb, ud);
}

EXPORT void pa_stream_set_underflow_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *ud)
{
    static setter_t orig;
    if (!orig && !(orig = (setter_t)real("pa_stream_set_underflow_callback"))) abort();
    set_chained(s, cb, ud, orig, offsetof(struct tracked, underflow), on_underflow);
}

EXPORT void pa_stream_set_moved_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *ud)
{
    static setter_t orig;
    if (!orig && !(orig = (setter_t)real("pa_stream_set_moved_callback"))) abort();
    set_chained(s, cb, ud, orig, offsetof(struct tracked, moved), on_moved);
}

EXPORT void pa_stream_set_suspended_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *ud)
{
    static setter_t orig;
    if (!orig && !(orig = (setter_t)real("pa_stream_set_suspended_callback"))) abort();
    set_chained(s, cb, ud, orig, offsetof(struct tracked, suspended), on_suspended);
}

/* AM_AUDIO_RATE (opt-in): the sample rate winepulse reports as every device's mix format.
 * winepulse probes each sink once per process with a "format test stream" connected with
 * PA_STREAM_FIX_RATE, so the mix format is whatever rate the sink ran at then (usually 48 kHz).
 * The agent opens each track's audio client in shared mode at exactly that format and resamples
 * in the app, so hi-res tracks reached PipeWire at 48 kHz. With AM_AUDIO_RATE the probe asks for
 * that rate without FIX_RATE and the agent outputs at it; PipeWire switches the sink to it when
 * the sink supports it and nothing else holds the graph, else resamples. Unset, 0 or out of range
 * (8000..768000, logged): Wine's own probe. Record probes are created at that rate too but keep
 * FIX_RATE, so they report the source's own rate. The probe list is used under winepulse's lock. */
static pa_stream *probes[16];
static int nprobes;
static unsigned mix_rate(void)
{
    static int done;
    static unsigned rate;
    if (!done)
    {
        const char *e = getenv("AM_AUDIO_RATE");
        char *end = NULL;
        unsigned long r = e && *e ? strtoul(e, &end, 10) : 0;
        rate = end && !*end && r >= 8000 && r <= 768000 ? (unsigned)r : 0;
        done = 1;
        if (rate) say("mix format rate %u Hz (AM_AUDIO_RATE)", rate);
        else if (e && *e && strcmp(e, "0") && strcasecmp(e, "track") && strcasecmp(e, "trace"))
            say("AM_AUDIO_RATE=%s ignored (8000 to 768000 Hz, or track)", e);   /* track/trace: ampkg's */
    }
    return rate;
}

/* a probe from pa_stream_new, taken off the list when it connects (playback or record) */
static int take_probe(pa_stream *s)
{
    for (int i = 0; i < nprobes; i++)
        if (probes[i] == s) { probes[i] = probes[--nprobes]; return 1; }
    return 0;
}

/* The app never records, but Wine's winepulse probes every capture device (a record stream each)
 * when a process first creates an MMDeviceEnumerator; in amd.exe that is the UI thread, at the
 * first playback. A source PipeWire left in its error state (a capture device whose start failed)
 * never answers the stream's creation, and libpulse gives up only after its 30 s reply timeout:
 * the UI thread hangs that long. Refuse record streams at once; winepulse then keeps its
 * default period for those devices. AM_AUDIO_CAPTURE=1 lets them through. */
EXPORT int pa_stream_connect_record(pa_stream *s, const char *dev, const pa_buffer_attr *attr, pa_stream_flags_t flags)
{
    static int (*orig)(pa_stream *, const char *, const pa_buffer_attr *, pa_stream_flags_t);
    static int allow = -1;
    if (allow < 0) { const char *e = getenv("AM_AUDIO_CAPTURE"); allow = e && *e == '1'; }
    take_probe(s);
    if (allow)
    {
        if (!orig && !(orig = real("pa_stream_connect_record"))) abort();
        return orig(s, dev, attr, flags);
    }
    if (diag()) say("record stream on '%s' refused (no capture)", dev ? dev : "(default)");
    return -PA_ERR_NOTSUPPORTED;
}

/* The agent opens a new stream for each track (or format), and winepulse asks for
 * PA_STREAM_START_UNMUTED. That flag makes the server skip the mute it saved for "Apple Music"
 * (WirePlumber's stream restore), so a stream muted in a mixer or a taskbar came back unmuted on
 * the next track. Without it the new stream starts muted when the last one was. */
EXPORT int pa_stream_connect_playback(pa_stream *s, const char *dev, const pa_buffer_attr *attr,
                                      pa_stream_flags_t flags, const pa_cvolume *volume, pa_stream *sync)
{
    static int (*orig)(pa_stream *, const char *, const pa_buffer_attr *, pa_stream_flags_t,
                       const pa_cvolume *, pa_stream *);
    if (!orig && !(orig = real("pa_stream_connect_playback"))) abort();
    if (take_probe(s)) flags &= ~PA_STREAM_FIX_RATE;   /* winepulse's mix format probe (see mix_rate) */
    if (diag())
    {
        static const char *(*fmt_name)(pa_sample_format_t);
        static const pa_sample_spec *(*get_spec)(const pa_stream *);
        static setter_t set_uf, set_mv, set_su;
        const pa_sample_spec *ss = NULL;
        struct tracked *t;
        if (!get_spec) get_spec = real("pa_stream_get_sample_spec");
        if (!fmt_name) fmt_name = real("pa_sample_format_to_string");
        if (!set_uf) set_uf = (setter_t)real("pa_stream_set_underflow_callback");
        if (!set_mv) set_mv = (setter_t)real("pa_stream_set_moved_callback");
        if (!set_su) set_su = (setter_t)real("pa_stream_set_suspended_callback");
        if (get_spec) ss = get_spec(s);
        pthread_mutex_lock(&lock);
        if ((t = find(s)))
        {
            set_corked(t, !!(flags & PA_STREAM_START_CORKED), now_ms());
            say("stream %u connected: %s %u Hz %u ch%s", t->id, ss && fmt_name ? fmt_name(ss->format) : "?",
                ss ? ss->rate : 0, ss ? ss->channels : 0, t->corked ? ", corked" : "");
            /* winepulse sets the underflow and moved callbacks itself; fill in what it left out */
            if (!t->underflow.set && set_uf) { t->underflow.set = 1; set_uf(s, on_underflow, t); }
            if (!t->moved.set && set_mv) { t->moved.set = 1; set_mv(s, on_moved, t); }
            if (!t->suspended.set && set_su) { t->suspended.set = 1; set_su(s, on_suspended, t); }
        }
        pthread_mutex_unlock(&lock);
    }
    return orig(s, dev, attr, flags & ~PA_STREAM_START_UNMUTED, volume, sync);
}

EXPORT pa_operation *pa_stream_cork(pa_stream *s, int b, pa_stream_success_cb_t cb, void *ud)
{
    static pa_operation *(*orig)(pa_stream *, int, pa_stream_success_cb_t, void *);
    struct tracked *t;
    if (!orig && !(orig = real("pa_stream_cork"))) abort();
    if (diag())
    {
        pthread_mutex_lock(&lock);
        if ((t = find(s)) && !!b != t->corked)
        {
            int64_t now = now_ms(), silent = t->silent_reported ? now - t->silent_since : 0;
            set_corked(t, !!b, now);
            if (silent) say("stream %u corked (silent for the last %.1f s)", t->id, silent / 1000.0);
            else say("stream %u %s", t->id, b ? "corked" : "uncorked");
        }
        pthread_mutex_unlock(&lock);
    }
    return orig(s, b, cb, ud);
}

EXPORT int pa_stream_write(pa_stream *s, const void *data, size_t bytes, pa_free_cb_t free_cb,
                           int64_t offset, pa_seek_mode_t seek)
{
    static int (*orig)(pa_stream *, const void *, size_t, pa_free_cb_t, int64_t, pa_seek_mode_t);
    struct tracked *t;
    if (!orig && !(orig = real("pa_stream_write"))) abort();
    if (diag())
    {   /* before the write: with a free_cb, libpulse may free data during it */
        pthread_mutex_lock(&lock);
        if ((t = find(s))) on_write(t, data, bytes);
        pthread_mutex_unlock(&lock);
    }
    return orig(s, data, bytes, free_cb, offset, seek);
}

EXPORT pa_stream *pa_stream_new(pa_context *c, const char *name, const pa_sample_spec *ss, const pa_channel_map *map)
{
    static pa_stream *(*orig)(pa_context *, const char *, const pa_sample_spec *, const pa_channel_map *);
    static pa_stream *(*ref)(pa_stream *);
    pa_stream *s;
    pa_sample_spec probe_ss;
    int probe = 0;
    if (!orig && !(orig = real("pa_stream_new"))) abort();
    if (ss && name && !strcmp(name, "format test stream") && mix_rate() &&
        nprobes < (int)(sizeof(probes) / sizeof(*probes)))
    {
        probe_ss = *ss;
        probe_ss.rate = mix_rate();
        ss = &probe_ss;
        probe = 1;
    }
    if (!tracking())
    {
        s = orig(c, name, ss, map);
        if (s && probe) probes[nprobes++] = s;
        return s;
    }

    pthread_mutex_lock(&lock);
    if (name_file()) read_name();
    s = orig(c, want[0] ? want : name, ss, map);
    if (s && probe) probes[nprobes++] = s;
    if (nstreams == cap)
    {
        struct tracked **n = realloc(streams, (cap * 2 + 4) * sizeof(*streams));
        if (n) { streams = n; cap = cap * 2 + 4; }
    }
    if (s && nstreams < cap && (ref || (ref = real("pa_stream_ref"))))
    {
        struct tracked *t = calloc(1, sizeof(*t));
        if (t)
        {
            t->s = ref(s);                            /* our own reference: the pointer stays valid */
            t->orig = strdup(name ? name : "");
            t->applied = strdup(want[0] ? want : t->orig);
            t->id = ++next_id;
            t->fmt = ss ? ss->format : PA_SAMPLE_INVALID;
            t->corked = 1;                            /* nothing plays before the connect */
            streams[nstreams++] = t;
            per_new++;
        }
    }
    pthread_mutex_unlock(&lock);
    return s;
}
