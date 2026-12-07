/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* ampkg, optional (AM_AUDIO_RATE=track, or =trace to only log): open each track's audio client at
 * the track's own sample rate, so the agent does not resample.
 *
 * The agent's audio goes AVFoundationCF -> CoreMedia (FigAudioQueue) -> CoreAudioToolbox (AudioQueue,
 * AUWASAPI/CAWASAPIEngine) -> IAudioClient. CAWASAPIEngine takes the device format from
 * IAudioClient::GetMixFormat (a temporary client on one thread), then Initializes the real client
 * with exactly that format (on another thread) and resamples every source to it. On each format
 * change the engine is made anew, so GetMixFormat is asked again.
 *
 * CoreMedia creates the track's AudioQueue with the source format (AudioQueueNewOutput, imported by
 * name, so the import is replaced like any other hook) before that. GetMixFormat (vtable slot 8)
 * answers with a queue's rate instead of Wine's mix format; which queue depends on who asks, see
 * decide_locked: a new engine registers its IMMNotificationClient and asks GetMixFormat on the
 * thread that just created its queue; a re-open after our signal comes on a dispatch thread and
 * takes the newest STARTED queue (an unstarted one is often the next track's preload, at another
 * rate). Initialize (slot 3) remembers the rate a client was opened with: Wine's own Initialize
 * checks the format against GetMixFormat of the same client, and a later GetMixFormat of that client
 * must not change. A rate outside the list: Wine's mix format, as without this file.
 *
 * The AAC player (ITPlayer, in the agent exe) uses AudioUnits directly, no AudioQueue: its output unit
 * (AudioComponentInstanceNew called from the exe) gets AAC_RATE (Apple Music's AAC is 44.1 kHz), so its
 * mixer and converters run at the track's rate, whatever lossless rate came before. That engine is
 * never signalled: the unit may be crossfading two tracks into one output stream.
 *
 * A track can start on a lower rendition (AAC at 48 kHz) and switch to lossless a few seconds in:
 * CoreMedia then starts a second queue at the new rate on the device that is already open, without
 * asking GetMixFormat again. When such a queue takes over (the old one is disposed) and the open
 * client runs at another rate (also when a queue starts on an engine kept open by a preload), tell
 * CoreAudioToolbox's IMMNotificationClients that the device format
 * changed (OnPropertyValueChanged, PKEY_AudioEngine_DeviceFormat): CAWASAPIEngine then re-reads
 * GetMixFormat and re-opens its client, asynchronously on its own dispatch queue. The clients are
 * captured from IMMDeviceEnumerator::RegisterEndpointNotificationCallback.
 *
 * Locks: rate_cs is taken after ac_cs (audio.c, via rate_client_gone) and never held across a call
 * into Wine, CoreAudioToolbox or a notification client. */
#include "ampkg.h"

/* ASBD, CoreAudio's AudioStreamBasicDescription */
struct propkey { GUID fmtid; DWORD pid; };   /* PROPERTYKEY */
struct asbd { double rate; DWORD format_id, flags, bytes_per_packet, frames_per_packet, bytes_per_frame, channels, bits, reserved; };

static int rate_mode;           /* 0 off, 1 trace (log, change nothing), 2 track */
#define AAC_RATE 44100          /* the AAC player's (ITPlayer) output unit: Apple Music's AAC is 44.1 kHz */
static CRITICAL_SECTION rate_cs;
static CRITICAL_SECTION_DEBUG rate_cs_debug =
{
    0, 0, &rate_cs, { &rate_cs_debug.ProcessLocksList, &rate_cs_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)"ampkg rate_cs" }
};
static CRITICAL_SECTION rate_cs = { &rate_cs_debug, -1, 0, 0, 0, 0 };
static ULONG seq;               /* orders queues and clients, newest = highest */
/* live AudioQueues: tid/born = the creating thread and time; started = AudioQueueStart seen */
static struct { void *aq; DWORD rate, tid; ULONGLONG born; ULONG seq; BOOL started; } queues[32];
/* clients opened in shared mode by the agent (not the idle one), with their rate */
static struct { void *client; DWORD rate; ULONG seq; } clients[32];
static LONG last_output;
/* CoreAudioToolbox's notification clients, one per CAWASAPIEngine (our reference held), with the
 * default render device's id; au = the engine of an output unit the agent made itself (ITPlayer),
 * tid/born = registering thread and time, rate = the format the engine was last given (0 unknown) */
static struct { void *nc; WCHAR id[256]; BOOL au; DWORD tid, rate; ULONGLONG born; } notifiers[8];
static DWORD au_tls = TLS_OUT_OF_INDEXES;   /* non-zero: in AudioComponentInstanceNew called by the agent */
static HRESULT (WINAPI *real_RegisterNotify)(void *, void *);
static HRESULT (WINAPI *real_UnregisterNotify)(void *, void *);

static HRESULT (WINAPI *real_ac_GetMixFormat)(void *, WAVEFORMATEX **);
static HRESULT (WINAPI *next_ac_Initialize)(void *, int, DWORD, LONGLONG, LONGLONG, const void *, const GUID *);

static BOOL rate_ok(DWORD r)
{
    return r == 44100 || r == 48000 || r == 88200 || r == 96000 || r == 176400 || r == 192000;
}

static void say(const char *fmt, ...)
{
    char buf[600];
    LARGE_INTEGER t, f;
    va_list ap;
    QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    MESSAGE("ampkg: rate %llu.%03llu tid %04lx: %s\n", t.QuadPart / f.QuadPart, (t.QuadPart % f.QuadPart) * 1000 / f.QuadPart,
            GetCurrentThreadId(), buf);
}

static HMODULE module_of(void *addr)
{
    HMODULE mod = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, addr, &mod);
    return mod;
}

static const char *caller(void *ra, char *buf, size_t size)
{
    HMODULE mod = module_of(ra);
    WCHAR name[MAX_PATH] = L"?";
    const WCHAR *n;
    if (mod) GetModuleFileNameW(mod, name, MAX_PATH);
    n = wcsrchr(name, '\\') ? wcsrchr(name, '\\') + 1 : name;
    snprintf(buf, size, "%ls+%#Ix", n, (ULONG_PTR)ra - (ULONG_PTR)mod);
    return buf;
}

static void fourcc(DWORD id, char out[5])
{
    int i;
    for (i = 0; i < 4; i++) { char c = (char)(id >> (24 - 8 * i)); out[i] = c >= 32 && c < 127 ? c : '?'; }
    out[4] = 0;
}

static void *real_fn(const char *name)
{
    ANSI_STRING str;
    void *fn = NULL;
    HMODULE mod = GetModuleHandleW(L"CoreAudioToolbox.dll");
    RtlInitAnsiString(&str, name);
    if (mod) LdrGetProcedureAddress(mod, &str, 0, &fn);
    return fn;
}

/* --- with rate_cs held ---------------------------------------------------------------------- */

/* the live queues, newest first, for the log: "96000 started, 48000" */
static void queue_list(char *buf, size_t size)
{
    ULONG below = ~0u;
    size_t len = 0;
    buf[0] = 0;
    for (;;)
    {
        ULONG best = 0;
        unsigned int i, n = ARRAY_SIZE(queues);
        for (i = 0; i < ARRAY_SIZE(queues); i++)
            if (queues[i].aq && queues[i].seq < below && queues[i].seq >= best) { best = queues[i].seq; n = i; }
        if (n == ARRAY_SIZE(queues) || len + 24 >= size) break;
        len += snprintf(buf + len, size - len, "%s%lu%s", len ? ", " : "", queues[n].rate, queues[n].started ? " started" : "");
        below = best;
    }
    if (!len) snprintf(buf, size, "none");
}

/* newest live queue, started ones only if `started` (-1 = none) */
static int newest_queue(BOOL started)
{
    ULONG best = 0;
    int i, n = -1;
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq && (!started || queues[i].started) && queues[i].seq >= best) { best = queues[i].seq; n = i; }
    return n;
}

static BOOL au_engine_exists(void)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(notifiers); i++) if (notifiers[i].nc && notifiers[i].au) return TRUE;
    return FALSE;
}

/* A CoreAudioToolbox engine asks for the device format. A new engine registers its notification
 * client on the same thread just before (`fresh`): an output unit of the agent's (in_au) gets
 * AAC_RATE; an AudioQueue's engine gets the queue CoreMedia created on this thread just before
 * (not a newer one made meanwhile for the next track). A re-open after our signal (on the
 * engine's own dispatch queue): the newest started queue, then the newest queue. */
static DWORD decide_locked(int fresh, BOOL in_au, const char **why)
{
    DWORD tid = GetCurrentThreadId();
    ULONGLONG now = GetTickCount64();
    ULONG best = 0;
    int i, n = -1;

    if (fresh >= 0 && in_au) { *why = "the AAC player's output unit"; return AAC_RATE; }
    if (fresh >= 0)
    {
        for (i = 0; i < ARRAY_SIZE(queues); i++)
            if (queues[i].aq && queues[i].tid == tid && now - queues[i].born < 1000 && queues[i].seq >= best)
                { best = queues[i].seq; n = i; }
        if (n >= 0) { *why = "new engine, the queue just created on this thread"; return queues[n].rate; }
    }
    if ((n = newest_queue(TRUE)) >= 0) { *why = "newest started queue"; return queues[n].rate; }
    if ((n = newest_queue(FALSE)) >= 0) { *why = "newest queue (none started)"; return queues[n].rate; }
    if (au_engine_exists()) { *why = "no queue: the AAC player's rate"; return AAC_RATE; }
    *why = "no queue";
    return 0;
}

/* the notification client registered on this thread just before (a new engine), -1 = none */
static int fresh_notifier_locked(void)
{
    DWORD tid = GetCurrentThreadId();
    ULONGLONG now = GetTickCount64();
    int i;
    for (i = 0; i < ARRAY_SIZE(notifiers); i++)
        if (notifiers[i].nc && notifiers[i].tid == tid && !notifiers[i].rate && now - notifiers[i].born < 1000) return i;
    return -1;
}

static DWORD client_rate_locked(void *client)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(clients); i++)
        if (clients[i].client == client) return clients[i].rate;
    return 0;
}

/* The newest started queue (`only`: the only started one) runs at another rate than a queue
 * engine was given: pick those engines' notification clients (never an output unit's: the AAC
 * player keeps its rate, it may be crossfading), each with a reference; the caller calls them
 * after the lock. */
static unsigned int take_format_change(BOOL only, void **ncs, WCHAR (*ids)[256], DWORD *from, DWORD *to)
{
    unsigned int i, n = 0, started = 0;
    int q = newest_queue(TRUE);

    if (q < 0 || !rate_ok(queues[q].rate)) return 0;
    for (i = 0; i < ARRAY_SIZE(queues); i++) if (queues[i].aq && queues[i].started) started++;
    if (only && started > 1) return 0;
    for (i = 0; i < ARRAY_SIZE(notifiers); i++)
        if (notifiers[i].nc && notifiers[i].id[0] && !notifiers[i].au && notifiers[i].rate && notifiers[i].rate != queues[q].rate)
        {
            ncs[n] = notifiers[i].nc;
            ((ULONG (WINAPI *)(void *))(*(void ***)ncs[n])[1])(ncs[n]);
            memcpy(ids[n], notifiers[i].id, sizeof(ids[n]));
            *from = notifiers[i].rate;
            notifiers[i].rate = queues[q].rate;     /* what its re-open will ask for */
            n++;
        }
    *to = queues[q].rate;
    return n;
}

/* --- outside rate_cs ------------------------------------------------------------------------ */

static void signal_format_change(BOOL only, const char *when)
{
    static const struct propkey device_format =
        { {0xf19f064d,0x082c,0x4e27,{0xbc,0x73,0x68,0x82,0xa1,0xbb,0x8e,0x4c}}, 0 };   /* PKEY_AudioEngine_DeviceFormat */
    void *ncs[ARRAY_SIZE(notifiers)];
    WCHAR ids[ARRAY_SIZE(notifiers)][256];
    DWORD from = 0, to = 0;
    unsigned int i, n;

    EnterCriticalSection(&rate_cs);
    n = take_format_change(only, ncs, ids, &from, &to);
    LeaveCriticalSection(&rate_cs);
    if (!n) return;
    for (i = 0; i < n; i++)
    {
        /* PROPERTYKEY by value: the callee gets a pointer to a copy it may change */
        struct propkey key = device_format;
        ((HRESULT (WINAPI *)(void *, const WCHAR *, void *))(*(void ***)ncs[i])[7])(ncs[i], ids[i], &key);
        ((ULONG (WINAPI *)(void *))(*(void ***)ncs[i])[2])(ncs[i]);
    }
    say("%s: the queue at %lu Hz plays on an engine at %lu Hz: device format change signalled to %u engine(s)", when, to, from, n);
}

static int WINAPI my_AudioQueueNewOutput(const struct asbd *fmt, void *cb, void *ud, void *rl, void *mode, DWORD flags, void **aq)
{
    static int (WINAPI *real)(const struct asbd *, void *, void *, void *, void *, DWORD, void **);
    char where[80], id[5], list[200];
    unsigned int i;
    int st;
    if (!real && !(real = real_fn("AudioQueueNewOutput"))) return -50;   /* kAudio_ParamError */
    st = real(fmt, cb, ud, rl, mode, flags, aq);
    if (st || !aq || !*aq || !fmt) return st;
    EnterCriticalSection(&rate_cs);
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (!queues[i].aq)
        {
            queues[i].aq = *aq;
            queues[i].rate = (DWORD)fmt->rate;
            queues[i].tid = GetCurrentThreadId();
            queues[i].born = GetTickCount64();
            queues[i].seq = ++seq;
            queues[i].started = FALSE;
            break;
        }
    if (rate_mode == 1) queue_list(list, sizeof(list));
    LeaveCriticalSection(&rate_cs);
    fourcc(fmt->format_id, id);
    if (rate_mode == 1)
        say("queue %p '%s' %.0f Hz %lu ch from %s; queues: %s", *aq, id, fmt->rate, fmt->channels,
            caller(__builtin_return_address(0), where, sizeof(where)), list);
    return st;
}

static int WINAPI my_AudioQueueStart(void *aq, const void *start)
{
    static int (WINAPI *real)(void *, const void *);
    unsigned int i;
    BOOL first = FALSE;
    int st;
    if (!real && !(real = real_fn("AudioQueueStart"))) return -50;
    EnterCriticalSection(&rate_cs);     /* a started queue counts as the newest */
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq == aq) { first = !queues[i].started; queues[i].seq = ++seq; queues[i].started = TRUE; break; }
    LeaveCriticalSection(&rate_cs);
    st = real(aq, start);
    if (first && rate_mode == 1) say("queue %p started", aq);
    /* the only started queue, on an engine kept open at another rate (by a queue for the next track) */
    if (rate_mode == 2 && first) signal_format_change(TRUE, "start");
    return st;
}

static int WINAPI my_AudioQueueDispose(void *aq, BOOLEAN immediate)
{
    static int (WINAPI *real)(void *, BOOLEAN);
    char list[200];
    unsigned int i;
    int st;
    if (!real && !(real = real_fn("AudioQueueDispose"))) return -50;
    /* off the list before the queue is freed: a new queue may get the same value at once */
    EnterCriticalSection(&rate_cs);
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq == aq) { queues[i].aq = NULL; break; }
    queue_list(list, sizeof(list));
    LeaveCriticalSection(&rate_cs);
    st = real(aq, immediate);
    if (rate_mode == 1) say("queue %p disposed; queues: %s", aq, list);
    if (rate_mode == 2) signal_format_change(FALSE, "takeover");
    return st;
}

/* the agent's output units (ITPlayer's, made once at start-up): their engine is created inside */
static int WINAPI my_AudioComponentInstanceNew(void *comp, void **unit)
{
    static int (WINAPI *real)(void *, void **);
    BOOL agent = module_of(__builtin_return_address(0)) == GetModuleHandleW(NULL);
    int st;
    if (!real && !(real = real_fn("AudioComponentInstanceNew"))) return -50;
    if (agent) TlsSetValue(au_tls, (void *)1);
    st = real(comp, unit);
    if (agent) TlsSetValue(au_tls, NULL);
    return st;
}


/* remember (rate != 0) or forget (rate 0) a client; returns the entry's previous rate */
static DWORD set_client_rate(void *client, DWORD rate, ULONG *prev_seq)
{
    unsigned int i, free_slot = ARRAY_SIZE(clients);
    DWORD prev = 0;
    EnterCriticalSection(&rate_cs);
    for (i = 0; i < ARRAY_SIZE(clients); i++)
    {
        if (clients[i].client == client)
        {
            prev = clients[i].rate;
            if (prev_seq) *prev_seq = clients[i].seq;
            if (rate) { clients[i].rate = rate; clients[i].seq = ++seq; }
            else clients[i].client = NULL;
            break;
        }
        if (!clients[i].client && free_slot == ARRAY_SIZE(clients)) free_slot = i;
    }
    if (i == ARRAY_SIZE(clients) && rate && free_slot < ARRAY_SIZE(clients))
    {
        clients[free_slot].client = client;
        clients[free_slot].rate = rate;
        clients[free_slot].seq = ++seq;
    }
    LeaveCriticalSection(&rate_cs);
    return prev;
}

static void restore_client_rate(void *client, DWORD rate, ULONG old_seq)
{
    unsigned int i;
    set_client_rate(client, 0, NULL);
    if (!rate) return;
    set_client_rate(client, rate, NULL);
    EnterCriticalSection(&rate_cs);
    for (i = 0; i < ARRAY_SIZE(clients); i++)
        if (clients[i].client == client) clients[i].seq = old_seq;
    LeaveCriticalSection(&rate_cs);
}

static BOOL pcm_or_float(const WAVEFORMATEX *w)
{
    return w->wFormatTag == WAVE_FORMAT_PCM || w->wFormatTag == 3 /* IEEE_FLOAT */ || w->wFormatTag == 0xfffe /* EXTENSIBLE */;
}

static HRESULT WINAPI my_ac_GetMixFormat(void *client, WAVEFORMATEX **out)
{
    HRESULT hr = real_ac_GetMixFormat(client, out);
    BOOL cat = module_of(__builtin_return_address(0)) == GetModuleHandleW(L"CoreAudioToolbox.dll");
    DWORD want, real_rate;
    const char *why;
    char list[200] = "";
    BOOL logit = FALSE;
    int fresh;

    if (FAILED(hr) || !out || !*out || !pcm_or_float(*out)) return hr;
    real_rate = (*out)->nSamplesPerSec;
    EnterCriticalSection(&rate_cs);
    if ((want = client_rate_locked(client))) why = "client";
    else if (!cat) why = "not CoreAudioToolbox";
    else
    {
        fresh = fresh_notifier_locked();
        want = decide_locked(fresh, au_tls != TLS_OUT_OF_INDEXES && TlsGetValue(au_tls), &why);
        if (!rate_ok(want)) want = 0;
        if (fresh >= 0)
        {
            notifiers[fresh].rate = want ? want : real_rate;
            notifiers[fresh].au = au_tls != TLS_OUT_OF_INDEXES && TlsGetValue(au_tls);
        }
        queue_list(list, sizeof(list));
        logit = TRUE;
    }
    LeaveCriticalSection(&rate_cs);
    if (logit)
        say("%s %lu Hz (%s; Wine %lu Hz; queues: %s)", rate_mode == 2 ? "device format" : "device format would be",
            want ? want : real_rate, why, real_rate, list);
    if (rate_mode == 2 && want && want != real_rate)
    {
        (*out)->nSamplesPerSec = want;
        (*out)->nAvgBytesPerSec = want * (*out)->nBlockAlign;
    }
    return hr;
}

static HRESULT WINAPI my_rate_Initialize(void *client, int mode, DWORD flags, LONGLONG duration, LONGLONG period,
                                         const void *format, const GUID *session)
{
    const WAVEFORMATEX *wfx = format;
    /* any shared-mode PCM/float client of the agent; not the idle one (AUTOCONVERTPCM, audio_idle.c),
     * not exclusive mode (AC-3 passthrough) */
    BOOL ours = rate_mode == 2 && mode == 0 && wfx && pcm_or_float(wfx) && wfx->nSamplesPerSec
                && !(flags & 0x80000000);
    DWORD prev = 0, now;
    ULONG prev_seq = 0;
    HRESULT hr;

    /* before the call: Wine's Initialize checks the format against this client's GetMixFormat */
    if (ours) prev = set_client_rate(client, wfx->nSamplesPerSec, &prev_seq);
    hr = next_ac_Initialize(client, mode, flags, duration, period, format, session);
    if (ours && FAILED(hr)) restore_client_rate(client, prev, prev_seq);
    if (rate_mode == 1 || (ours && FAILED(hr)))
        say("Initialize client %p mode %d flags %#lx: %lu Hz, hr %#lx", client, mode, flags, wfx ? wfx->nSamplesPerSec : 0, hr);
    else if (ours && SUCCEEDED(hr))
    {
        now = wfx->nSamplesPerSec;
        if ((DWORD)InterlockedExchange(&last_output, now) != now) say("output %lu Hz (client %p)", now, client);
    }
    return hr;
}

/* IMMDeviceEnumerator::RegisterEndpointNotificationCallback (slot 6): keep CoreAudioToolbox's
 * clients (with a reference) and the default render device's id, which the engine compares with
 * its own. The slot is taken before the real call, so an Unregister racing with it finds it. */
static HRESULT WINAPI my_RegisterNotify(void *enumerator, void *nc)
{
    static void (WINAPI *task_free)(void *);
    HRESULT hr;
    void **dev = NULL;
    WCHAR *id = NULL;
    unsigned int i, slot = ARRAY_SIZE(notifiers);

    if (nc && module_of(__builtin_return_address(0)) == GetModuleHandleW(L"CoreAudioToolbox.dll"))
    {
        EnterCriticalSection(&rate_cs);
        for (i = 0; i < ARRAY_SIZE(notifiers); i++)
            if (!notifiers[i].nc)
            {
                ((ULONG (WINAPI *)(void *))(*(void ***)nc)[1])(nc);
                notifiers[i].nc = nc;
                notifiers[i].id[0] = 0;     /* not signalled until the id is known */
                notifiers[i].tid = GetCurrentThreadId();
                notifiers[i].born = GetTickCount64();
                notifiers[i].rate = 0;      /* set by the engine's first GetMixFormat */
                notifiers[i].au = FALSE;
                slot = i;
                break;
            }
        LeaveCriticalSection(&rate_cs);
    }
    hr = real_RegisterNotify(enumerator, nc);
    if (slot == ARRAY_SIZE(notifiers)) return hr;
    if (SUCCEEDED(hr)
        /* GetDefaultAudioEndpoint(eRender, eMultimedia), IMMDevice::GetId */
        && SUCCEEDED(((HRESULT (WINAPI *)(void *, int, int, void *))(*(void ***)enumerator)[4])(enumerator, 0, 1, &dev)) && dev)
    {
        ((HRESULT (WINAPI *)(void *, WCHAR **))(*(void ***)dev)[5])(dev, &id);
        ((ULONG (WINAPI *)(void *))(*(void ***)dev)[2])(dev);
    }
    EnterCriticalSection(&rate_cs);
    if (notifiers[slot].nc == nc)
    {
        if (FAILED(hr)) notifiers[slot].nc = NULL;
        else lstrcpynW(notifiers[slot].id, id ? id : L"", ARRAY_SIZE(notifiers[slot].id));
    }
    else nc = NULL;                 /* already unregistered: that dropped our reference */
    LeaveCriticalSection(&rate_cs);
    if (FAILED(hr) && nc) ((ULONG (WINAPI *)(void *))(*(void ***)nc)[2])(nc);
    if (id)
    {
        if (!task_free)
        {
            ANSI_STRING str;
            void *fn = NULL;
            RtlInitAnsiString(&str, "CoTaskMemFree");
            LdrGetProcedureAddress(GetModuleHandleW(L"combase.dll"), &str, 0, &fn);
            task_free = fn;
        }
        if (task_free) task_free(id);
    }
    return hr;
}

static HRESULT WINAPI my_UnregisterNotify(void *enumerator, void *nc)
{
    void *drop = NULL;
    unsigned int i;
    EnterCriticalSection(&rate_cs);
    for (i = 0; i < ARRAY_SIZE(notifiers); i++)
        if (notifiers[i].nc == nc) { drop = nc; notifiers[i].nc = NULL; break; }
    LeaveCriticalSection(&rate_cs);
    if (drop) ((ULONG (WINAPI *)(void *))(*(void ***)drop)[2])(drop);
    return real_UnregisterNotify(enumerator, nc);
}

void rate_patch_enum(void **vtbl)
{
    DWORD old;
    if (!rate_mode || real_RegisterNotify || !VirtualProtect(vtbl, 8 * sizeof(void *), PAGE_READWRITE, &old)) return;
    real_RegisterNotify = vtbl[6];   vtbl[6] = my_RegisterNotify;
    real_UnregisterNotify = vtbl[7]; vtbl[7] = my_UnregisterNotify;
    VirtualProtect(vtbl, 8 * sizeof(void *), old, &old);
}

void rate_client_gone(void *client)
{
    if (rate_mode) set_client_rate(client, 0, NULL);
}

void rate_patch_vtbl(void **vtbl)
{
    if (!rate_mode) return;
    real_ac_GetMixFormat = vtbl[8]; vtbl[8] = my_ac_GetMixFormat;
    next_ac_Initialize = vtbl[3];   vtbl[3] = my_rate_Initialize;
    MESSAGE("ampkg: per-track output rate %s\n", rate_mode == 2 ? "on (AM_AUDIO_RATE=track)" : "traced (AM_AUDIO_RATE=trace)");
}

void rate_init(void)
{
    char v[16];
    DWORD n = GetEnvironmentVariableA("AM_AUDIO_RATE", v, sizeof(v));
    rate_mode = n && n < sizeof(v) ? (!_stricmp(v, "track") ? 2 : !_stricmp(v, "trace") ? 1 : 0) : 0;
    if (rate_mode) au_tls = TlsAlloc();
}

void *rate_hook(const char *name)
{
    if (!rate_mode) return NULL;
    if (!strcmp(name, "AudioComponentInstanceNew")) return my_AudioComponentInstanceNew;
    if (strncmp(name, "AudioQueue", 10)) return NULL;
    if (!strcmp(name, "AudioQueueNewOutput")) return my_AudioQueueNewOutput;
    if (!strcmp(name, "AudioQueueStart")) return my_AudioQueueStart;
    if (!strcmp(name, "AudioQueueDispose")) return my_AudioQueueDispose;
    return NULL;
}
