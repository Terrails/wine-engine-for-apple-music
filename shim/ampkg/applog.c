/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* ampkg, optional (AM_AGENT_OSLOG=1, or =play for the "play>" lines only): show the process's own
 * os_log messages (AMP.Utils.dll) in the Wine log as "HH:MM:SS.mmm applog[type]: ...". Arguments
 * are private data unless marked {public}, so they are only expanded when AM_OSLOG_ARGS is also set
 * (debugging runs), and otherwise only for the playback lines about leases, keys and sleep
 * (PLAY_ARGS below), with anything that looks like an e-mail address or a long number masked. */
#include "ampkg.h"

struct oslog_sv { const char *ptr; size_t len; };   /* std::string_view, by reference on x64 */
static int oslog_enabled, oslog_play_only, oslog_args;

/* format strings whose arguments are shown (masked) without AM_OSLOG_ARGS */
static const char *const PLAY_ARGS[] = { "play> lease>", "play> avcff>", "play> cm>", "play> stop>", "play> license>" };

static int oslog_contains(const char *s, const char *word)   /* ASCII case-insensitive strstr */
{
    size_t n = strlen(word);
    for (; *s; s++) if (!_strnicmp(s, word, n)) return 1;
    return 0;
}

static int oslog_play_args(const char *f)
{
    size_t i;
    for (i = 0; i < ARRAY_SIZE(PLAY_ARGS); i++)
        if (!strncmp(f, PLAY_ARGS[i], strlen(PLAY_ARGS[i]))) return 1;
    return 0;
}

static void oslog_mask(char *msg)   /* as wrapper/src/oslog.c: e-mail-like words, numbers of 9+ digits */
{
    char *p, *q;
    for (p = msg; (p = strchr(p, '@')); p++)
    {
        for (q = p; q > msg && !strchr(" \t'\"<>(),;:=", q[-1]); q--) ;
        for (; *q && !strchr(" \t'\"<>(),;:", *q); q++) *q = '#';
        p = q - 1;
        if (!*q) break;
    }
    for (p = msg; *p; p++)
    {
        for (q = p; *q >= '0' && *q <= '9'; q++) ;
        if (q - p >= 9) memset(p, '#', q - p);
        if (q > p) p = q - 1;   /* the loop's p++ then lands on q, never past the end */
    }
}

/* One line per message, written straight to the debug output with __wine_dbg_write: MESSAGE() goes
 * through ntdll's ~1 KB per-thread line buffer, and a longer line raised "debug buffer overflow" and
 * killed the agent's logging thread. Kept under PIPE_BUF so a line is never split by other threads. */
static void oslog_emit(int type, struct oslog_sv *fmt, va_list ap, int formatted)
{
    char f[1024], msg[3000], line[3100];
    size_t i, n = 0;
    int len, expand;
    SYSTEMTIME t;
    char *p;

    if (!fmt || !fmt->ptr) return;
    for (i = 0; i < fmt->len && n < sizeof(f) - 4; i++)
    {
        f[n++] = fmt->ptr[i];
        if (fmt->ptr[i] == '%' && i + 1 < fmt->len && fmt->ptr[i + 1] == '{')
            while (i + 1 < fmt->len && fmt->ptr[i] != '}') i++;      /* "%{public}s" -> "%s" */
    }
    f[n] = 0;
    if (oslog_play_only && strncmp(f, "play>", 5)) return;
    expand = formatted && (oslog_args || oslog_play_args(f)) && !strstr(f, "%@") && !oslog_contains(f, "assword");
    if (i < fmt->len)   /* format cut short: mark it, and never expand a cut-off conversion */
    {
        memcpy(f + n, "...", 4);
        expand = 0;
    }
    if (expand)
    {
        __try { vsnprintf(msg, sizeof(msg), f, ap); }
        __except (EXCEPTION_EXECUTE_HANDLER) { snprintf(msg, sizeof(msg), "%s (unformatted)", f); }
        msg[sizeof(msg) - 1] = 0;
        if (!oslog_args) oslog_mask(msg);
    }
    else snprintf(msg, sizeof(msg), "%s", f);
    for (p = msg; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';   /* one message, one line */

    GetLocalTime(&t);
    len = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u applog[%d]: %s", t.wHour, t.wMinute, t.wSecond,
                   t.wMilliseconds, type, msg);
    if (len < 0) return;
    if ((size_t)len > sizeof(line) - 2) len = sizeof(line) - 2;
    line[len++] = '\n';
    line[len] = 0;
    __wine_dbg_write(line, len);
}

static void my_os_log_impl(int log, int type, struct oslog_sv *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    oslog_emit(type, fmt, ap, 1);
    va_end(ap);
}

static void my_os_log_impl_noformat(int log, int type, struct oslog_sv *fmt)
{
    va_list ap;
    memset(&ap, 0, sizeof(ap));
    oslog_emit(type, fmt, ap, 0);
}

void applog_init(void)
{
    char v[16];
    DWORD n;
    oslog_enabled = GetEnvironmentVariableA("AM_AGENT_OSLOG", NULL, 0) != 0;
    n = GetEnvironmentVariableA("AM_AGENT_OSLOG", v, sizeof(v));
    oslog_play_only = n && n < sizeof(v) && !_stricmp(v, "play");
    oslog_args = GetEnvironmentVariableA("AM_OSLOG_ARGS", NULL, 0) != 0;
}

void *applog_hook(const char *name)
{
    if (!oslog_enabled || strncmp(name, "?os_log_with_type_impl", 22)) return NULL;
    return !strncmp(name, "?os_log_with_type_impl_noformat@@", 33) ? (void *)my_os_log_impl_noformat : (void *)my_os_log_impl;
}
