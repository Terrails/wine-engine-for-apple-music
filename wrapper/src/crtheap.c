/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Routes the HeapAlloc/HeapFree/HeapReAlloc/HeapSize imports of Wine's ucrtbase.dll (the app's malloc)
 * to a private heap created with a maximum size, which Wine's ntdll serves without the low-fragmentation
 * front end. On the process heap that front end keeps a group of 31 blocks in use while one of them
 * is live, and the app's JavaScript engine frees in a pattern that leaves most groups like that: each
 * album page grew the process by ~1.6 MB, on the private heap ~0.5 MB (measured 2026-11-30, 160 pages).
 * The cost is one lock for every allocation (in the test /play took ~0.8 s instead of ~0.6 s).
 *
 * The heap is one reserved region (4 GB of address space, committed as used), so a block's owner is
 * an address range test. Blocks of 256 KB and more, blocks from before the patch, and anything that
 * does not fit go to the heap the caller named, as before. */
#include "common.h"
#include "iat.h"
#include "crtheap.h"

#define CRTHEAP_MAX 0xfff00000u
#define CRTHEAP_BIG 0x40000

static HANDLE ph;
static char *lo, *hi;
static volatile LONG n_alloc, n_free, n_fallback;

static int mine(const void *p) { return (const char *)p >= lo && (const char *)p < hi; }

static void *WINAPI m_alloc(HANDLE h, DWORD f, SIZE_T n)
{
    if (n < CRTHEAP_BIG)
    {
        void *p = HeapAlloc(ph, f, n);
        if (p) { InterlockedIncrement(&n_alloc); return p; }
        InterlockedIncrement(&n_fallback);
    }
    return HeapAlloc(h, f, n);
}

static BOOL WINAPI m_free(HANDLE h, DWORD f, void *p)
{
    if (mine(p)) { InterlockedIncrement(&n_free); return HeapFree(ph, f, p); }
    return HeapFree(h, f, p);
}

static SIZE_T WINAPI m_size(HANDLE h, DWORD f, const void *p) { return HeapSize(mine(p) ? ph : h, f, p); }

static void *WINAPI m_realloc(HANDLE h, DWORD f, void *p, SIZE_T n)
{
    void *q; SIZE_T o;
    if (!mine(p)) return HeapReAlloc(h, f, p, n);
    if ((q = HeapReAlloc(ph, f, p, n)) || (f & HEAP_REALLOC_IN_PLACE_ONLY)) return q;
    /* does not fit there any more: move it to the caller's heap */
    if (!(q = HeapAlloc(h, f & HEAP_ZERO_MEMORY, n))) return NULL;
    o = HeapSize(ph, 0, p);
    memcpy(q, p, o < n ? o : n);
    InterlockedIncrement(&n_free);
    HeapFree(ph, 0, p);
    return q;
}

void crtheap_install(void)
{
    HMODULE u; MEMORY_BASIC_INFORMATION mb; int n = 0; char v[4];
    if (GetEnvironmentVariableA("AM_CRTHEAP", v, sizeof(v)) && v[0] == '0') { LOG("crtheap: off (AM_CRTHEAP=0)"); return; }
    if (!(u = LoadLibraryA("ucrtbase.dll"))) { LOG("crtheap: no ucrtbase.dll"); return; }
    if (!(ph = HeapCreate(0, 0x100000, CRTHEAP_MAX))) { LOG("crtheap: HeapCreate failed %lu", GetLastError()); return; }
    VirtualQuery(ph, &mb, sizeof(mb));
    lo = mb.AllocationBase; hi = lo + CRTHEAP_MAX;
    /* the frees first, so that no block of the private heap reaches the caller's heap's free */
    n += iat_patch(u, "kernel32.dll", "HeapFree", m_free);
    n += iat_patch(u, "kernel32.dll", "HeapSize", m_size);
    n += iat_patch(u, "kernel32.dll", "HeapReAlloc", m_realloc);
    n += iat_patch(u, "kernel32.dll", "HeapAlloc", m_alloc);
    LOG("crtheap: heap %p, range %p-%p, imports patched %d (4 expected)", ph, lo, hi, n);
}

void crtheap_log(void)
{
    if (ph) LOG("crtheap: allocs %ld frees %ld live %ld fallbacks %ld", n_alloc, n_free, n_alloc - n_free, n_fallback);
}
