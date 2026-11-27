/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Logging: every line goes to stderr in a single WriteFile, stamped with the local wall time. */
#include <stdarg.h>
#include "common.h"

void out(const char *fmt, ...)
{
    char buf[4096]; va_list ap; DWORD n; int len, pre; SYSTEMTIME t;
    GetLocalTime(&t);
    pre = snprintf(buf, sizeof(buf), "\n%02u:%02u:%02u.%03u ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_start(ap, fmt); len = vsnprintf(buf + pre, sizeof(buf) - pre - 1, fmt, ap); va_end(ap);
    if (len < 0 || len > (int)sizeof(buf) - pre - 24) len = sizeof(buf) - pre - 24;
    {   /* AM_TS=1: append milliseconds since the first message, for timing startup */
        static DWORD t0; static int ts = -1;
        if (ts < 0) { ts = GetEnvironmentVariableA("AM_TS", NULL, 0) != 0; t0 = GetTickCount(); }
        if (ts) len += snprintf(buf + pre + len, 20, "  @%lums", GetTickCount() - t0);
    }
    buf[pre + len] = '\n';
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, pre + len + 1, &n, NULL);
}

void say(const char *what, HRESULT hr) { LOG("%s -> %08lx", what, hr); }
