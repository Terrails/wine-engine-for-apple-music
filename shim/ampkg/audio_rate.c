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
 * name, so the import is replaced like any other hook) before that. The newest live queue's rate is
 * the hint; GetMixFormat (vtable slot 8) answers with it instead of Wine's mix format. Initialize
 * (slot 3) remembers the rate a client was opened with: Wine's own Initialize checks the format
 * against GetMixFormat of the same client, and a later GetMixFormat of that client must not change.
 * No live queue (the AAC player, ITPlayer, uses AudioUnits directly) or a rate outside the list:
 * Wine's mix format, as without this file.
 *
 * A track can start on a lower rendition (AAC at 48 kHz) and switch to lossless a few seconds in:
 * CoreMedia then starts a second queue at the new rate on the device that is already open, without
 * asking GetMixFormat again. When such a queue takes over (the old one is disposed) and the open
 * client runs at another rate, tell CoreAudioToolbox's IMMNotificationClients that the device format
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
static LONG hint;               /* the rate GetMixFormat answers with, 0 = Wine's */
static CRITICAL_SECTION rate_cs;
static CRITICAL_SECTION_DEBUG rate_cs_debug =
{
    0, 0, &rate_cs, { &rate_cs_debug.ProcessLocksList, &rate_cs_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)"ampkg rate_cs" }
};
static CRITICAL_SECTION rate_cs = { &rate_cs_debug, -1, 0, 0, 0, 0 };
static ULONG seq;               /* orders queues and clients, newest = highest */
/* live AudioQueues: started = AudioQueueStart seen, notified = a format change was signalled for it */
static struct { void *aq; DWORD rate; ULONG seq; BOOL started, notified; } queues[32];
/* clients opened in shared mode by the agent (not the idle one), with their rate */
static struct { void *client; DWORD rate; ULONG seq; } clients[32];
static LONG last_output;
/* CoreAudioToolbox's notification clients (our reference held), with the default render device's id */
static struct { void *nc; WCHAR id[256]; } notifiers[8];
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
    char buf[400];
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

/* the hint: the newest live queue's rate, started or not (a new track's queue exists before the
 * engine asks GetMixFormat); 0 = none, or not one of ours */
static void update_hint(void)
{
    ULONG best = 0;
    DWORD rate = 0;
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq && queues[i].seq >= best) { best = queues[i].seq; rate = queues[i].rate; }
    InterlockedExchange(&hint, rate_ok(rate) ? rate : 0);
}

static DWORD client_rate_locked(void *client)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(clients); i++)
        if (clients[i].client == client) return clients[i].rate;
    return 0;
}

/* the rate of the newest live client (0 = none) */
static DWORD output_rate_locked(void)
{
    ULONG best = 0;
    DWORD rate = 0;
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(clients); i++)
        if (clients[i].client && clients[i].seq >= best) { best = clients[i].seq; rate = clients[i].rate; }
    return rate;
}

/* The newest started queue runs at another rate than the newest client: pick the notification
 * clients to tell (once per queue), each with a reference; the caller calls them after the lock. */
static unsigned int take_format_change(void **ncs, WCHAR (*ids)[256], DWORD *from, DWORD *to)
{
    ULONG best = 0;
    unsigned int i, n = 0, newest = ARRAY_SIZE(queues);
    DWORD out;

    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq && queues[i].started && queues[i].seq >= best) { best = queues[i].seq; newest = i; }
    if (newest == ARRAY_SIZE(queues) || queues[newest].notified || !rate_ok(queues[newest].rate)) return 0;
    if (!(out = output_rate_locked()) || out == queues[newest].rate) return 0;
    queues[newest].notified = TRUE;
    for (i = 0; i < ARRAY_SIZE(notifiers); i++)
        if (notifiers[i].nc && notifiers[i].id[0])
        {
            ncs[n] = notifiers[i].nc;
            ((ULONG (WINAPI *)(void *))(*(void ***)ncs[n])[1])(ncs[n]);
            memcpy(ids[n], notifiers[i].id, sizeof(ids[n]));
            n++;
        }
    *from = out;
    *to = queues[newest].rate;
    return n;
}

/* --- outside rate_cs ------------------------------------------------------------------------ */

static void signal_format_change(void)
{
    static const struct propkey device_format =
        { {0xf19f064d,0x082c,0x4e27,{0xbc,0x73,0x68,0x82,0xa1,0xbb,0x8e,0x4c}}, 0 };   /* PKEY_AudioEngine_DeviceFormat */
    void *ncs[ARRAY_SIZE(notifiers)];
    WCHAR ids[ARRAY_SIZE(notifiers)][256];
    DWORD from = 0, to = 0;
    unsigned int i, n;

    EnterCriticalSection(&rate_cs);
    n = take_format_change(ncs, ids, &from, &to);
    LeaveCriticalSection(&rate_cs);
    if (!n) return;
    for (i = 0; i < n; i++)
    {
        /* PROPERTYKEY by value: the callee gets a pointer to a copy it may change */
        struct propkey key = device_format;
        ((HRESULT (WINAPI *)(void *, const WCHAR *, void *))(*(void ***)ncs[i])[7])(ncs[i], ids[i], &key);
        ((ULONG (WINAPI *)(void *))(*(void ***)ncs[i])[2])(ncs[i]);
    }
    say("a queue at %lu Hz took over the output at %lu Hz: device format change signalled to %u engine(s)", to, from, n);
}

static int WINAPI my_AudioQueueNewOutput(const struct asbd *fmt, void *cb, void *ud, void *rl, void *mode, DWORD flags, void **aq)
{
    static int (WINAPI *real)(const struct asbd *, void *, void *, void *, void *, DWORD, void **);
    char where[80], id[5];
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
            queues[i].seq = ++seq;
            queues[i].started = queues[i].notified = FALSE;
            break;
        }
    update_hint();
    LeaveCriticalSection(&rate_cs);
    fourcc(fmt->format_id, id);
    if (rate_mode == 1)
        say("AudioQueueNewOutput aq %p '%s' %.0f Hz %lu ch from %s -> hint %ld", *aq, id, fmt->rate, fmt->channels,
            caller(__builtin_return_address(0), where, sizeof(where)), hint);
    return st;
}

static int WINAPI my_AudioQueueStart(void *aq, const void *start)
{
    static int (WINAPI *real)(void *, const void *);
    unsigned int i;
    if (!real && !(real = real_fn("AudioQueueStart"))) return -50;
    EnterCriticalSection(&rate_cs);     /* a started queue counts as the newest */
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq == aq) { queues[i].seq = ++seq; queues[i].started = TRUE; update_hint(); break; }
    LeaveCriticalSection(&rate_cs);
    if (rate_mode == 1) say("AudioQueueStart aq %p -> hint %ld", aq, hint);
    return real(aq, start);
}

static int WINAPI my_AudioQueueDispose(void *aq, BOOLEAN immediate)
{
    static int (WINAPI *real)(void *, BOOLEAN);
    unsigned int i;
    int st;
    if (!real && !(real = real_fn("AudioQueueDispose"))) return -50;
    /* off the list before the queue is freed: a new queue may get the same value at once */
    EnterCriticalSection(&rate_cs);
    for (i = 0; i < ARRAY_SIZE(queues); i++)
        if (queues[i].aq == aq) { queues[i].aq = NULL; break; }
    update_hint();
    LeaveCriticalSection(&rate_cs);
    st = real(aq, immediate);
    if (rate_mode == 2) signal_format_change();
    if (rate_mode == 1) say("AudioQueueDispose aq %p -> hint %ld", aq, hint);
    return st;
}

static DWORD client_rate(void *client)
{
    DWORD r;
    EnterCriticalSection(&rate_cs);
    r = client_rate_locked(client);
    LeaveCriticalSection(&rate_cs);
    return r;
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
    DWORD want, real_rate;
    const char *why;
    char where[80];

    if (FAILED(hr) || !out || !*out || !pcm_or_float(*out)) return hr;
    real_rate = (*out)->nSamplesPerSec;
    if ((want = client_rate(client))) why = "client";
    else if ((want = (DWORD)hint)) why = "hint";
    else why = "none";
    if (rate_mode == 1)
        say("GetMixFormat client %p from %s: %lu Hz, would return %lu (%s)", client,
            caller(__builtin_return_address(0), where, sizeof(where)), real_rate, want ? want : real_rate, why);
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
    if (rate_mode != 2 || real_RegisterNotify || !VirtualProtect(vtbl, 8 * sizeof(void *), PAGE_READWRITE, &old)) return;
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
}

void *rate_hook(const char *name)
{
    if (!rate_mode || strncmp(name, "AudioQueue", 10)) return NULL;
    if (!strcmp(name, "AudioQueueNewOutput")) return my_AudioQueueNewOutput;
    if (!strcmp(name, "AudioQueueStart")) return my_AudioQueueStart;
    if (!strcmp(name, "AudioQueueDispose")) return my_AudioQueueDispose;
    return NULL;
}
