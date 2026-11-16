/*
 * Imagus Engine - Memory Management Library.
 * Copyright (c) 2025-2026 Milos Tosic, Rudji Games. All rights reserved.
 * License: https://github.com/RudjiGames/rg_memory/blob/master/LICENSE
 *
 * Arena allocator.
 *
 * Design notes:
 *   - Each arena reserves a contiguous range of virtual address space up
 *     front (VirtualAlloc MEM_RESERVE on Windows, mmap PROT_NONE on POSIX)
 *     and commits physical pages lazily as the bump pointer advances. A
 *     1 GiB reservation therefore costs only address space, not RAM, until
 *     it is touched.
 *   - Allocations carry no per-block header. The arena stores nothing but
 *     a bump pointer; rgArenaPop rewinds it by a caller-supplied size, so
 *     freeing by pointer / reallocing in place are not supported.
 *   - Bulk reclamation happens via rgArenaClear / rgArenaDestroy /
 *     rgArenaRestore.
 *   - The Arena struct is caller-owned (see rg_memory.h). A zero-initialised
 *     Arena is inert: every API call on it is a safe no-op. rgArenaCreate
 *     populates the struct in place; rgArenaDestroy releases the VM and
 *     puts the struct back into the inert state. Use rgArenaSave /
 *     rgArenaRestore for scratch-style temporary scopes.
 *   - Single-threaded by convention. Callers needing cross-thread sharing
 *     must serialize their own access.
 */

/* Expose madvise / MADV_* / MAP_ANONYMOUS / ftruncate under strict ISO C
 * (-std=c99 / -std=c11), where glibc hides them. Feature-test macros only
 * take effect before the first system header of the translation unit, so
 * they must precede every #include below. Harmless on Windows and macOS. */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#   define _DEFAULT_SOURCE 1
#endif
#if !defined(_WIN32) && defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#   define _DARWIN_C_SOURCE 1
#endif

#include "../include/rg_memory/rg_memory.h"
#include "rg_memory_platform.h"
#include <stdlib.h> /* block-chain metadata; atexit for the Windows temp-arena sweep */

/* -------------------------------------------------------------------------
 * Small inline helpers (no CRT calls).
 * ------------------------------------------------------------------------- */

/* Round _value up to a multiple of _align (which must be a power of two). */
static uint64_t rgm_align_up(uint64_t _value, uint64_t _align)
{
    return (_value + (_align - 1)) & ~(_align - 1);
}

/* 1 when rgm_align_up(_value, _align) would wrap past UINT64_MAX (it would silently return 0). */
static int rgm_align_up_wraps(uint64_t _value, uint64_t _align)
{
    return _value > UINT64_MAX - (_align - 1);
}

/* Returns the smallest non-negative padding such that (_addr + padding) % _align == 0.
 * _align must be a power of two. */
static uint64_t rgm_align_padding(uintptr_t _addr, uint64_t _align)
{
    return (uint64_t)((~_addr + 1) & (_align - 1));
}

/* -------------------------------------------------------------------------
 * Virtual memory primitives.
 * ------------------------------------------------------------------------- */

/* Atomic: arenas are single-threaded per instance, but DIFFERENT arenas are used from different threads
 * concurrently (one-arena-per-thread HashTrie MT model), and the first commit on each races this lazy init.
 * Both racers compute the same value, so the race was value-benign - but a plain read-check-write is still a
 * formal data race (UB, and TSan flags it). Atomic load/store makes it well-defined at zero practical cost. */
static rgm_atomic_i64 s_pageSize = 0;

/* Query the OS page size; cached after the first call. */
static uint64_t rgm_page_size(void)
{
    int64_t ps = rgm_atomic_load_i64(&s_pageSize);
    if (ps == 0)
    {
#if RGM_PLATFORM_WINDOWS
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        ps = (int64_t)si.dwPageSize;
#else
        /* sysconf(_SC_PAGESIZE) supersedes the XSI-deprecated getpagesize();
         * keep the result in a signed type so a sysconf failure (-1) is
         * caught by the > 0 check below before we cast to unsigned. 4 KiB
         * is the safe floor on every Linux/BSD/Darwin target. */
        long pageSize = sysconf(_SC_PAGESIZE);
        ps = pageSize > 0 ? (int64_t)pageSize : 4096;
#endif
        rgm_atomic_store_i64(&s_pageSize, ps);
    }
    return (uint64_t)ps;
}

/* Result from rgm_vm_reserve: base, size actually reserved (may exceed
 * the request after page round-up), and bytes already committed (non-
 * zero only on the eager-commit huge-pages path on Windows). */
typedef struct rgm_vm_result
{
    void*    base;
    uint64_t reserved;
    uint64_t committed;
    uint64_t file;      /* Windows writable file mappings: kept file HANDLE; 0 otherwise. */
    uint32_t large;     /* Windows: eager-commit MEM_LARGE_PAGES reservation (never partially decommitted). */
} rgm_vm_result;

/* Reserve _bytes of virtual address space without committing any pages.
 *
 * On POSIX, MAP_NORESERVE keeps the reservation out of the kernel's commit
 * accounting under strict overcommit (vm.overcommit_memory=2). Without it
 * a multi-GiB PROT_NONE reservation can be rejected on servers that disable
 * overcommit, even though we won't touch most of those pages.
 *
 * When RGM_ARENA_FLAG_HUGE_PAGES is set the function tries to back the
 * reservation with large / huge pages. The flag is advisory: failure to
 * obtain huge pages (privilege missing, OS support absent, contiguous
 * physical block unavailable) silently degrades to the normal-pages path.
 *
 * The returned struct has .base == 0 on hard failure (no normal-pages
 * fallback succeeded either). */
#if RGM_PLATFORM_WINDOWS
/* MEM_LARGE_PAGES needs SeLockMemoryPrivilege ENABLED in the process token;
 * merely being granted "Lock pages in memory" leaves it disabled. Enable it
 * once, best-effort. advapi32 is resolved at runtime so the library adds no
 * link dependency. Racy first calls from several threads are harmless: the
 * adjustment is idempotent. */
typedef BOOL (WINAPI* rgm_OpenProcessToken_fn)(HANDLE, DWORD, PHANDLE);
typedef BOOL (WINAPI* rgm_LookupPrivilegeValueA_fn)(LPCSTR, LPCSTR, PLUID);
typedef BOOL (WINAPI* rgm_AdjustTokenPrivileges_fn)(HANDLE, BOOL, PTOKEN_PRIVILEGES, DWORD,
                                                    PTOKEN_PRIVILEGES, PDWORD);

static void rgm_enable_lock_memory_privilege(void)
{
    static volatile LONG s_done = 0;
    if (s_done)
    {
        return;
    }
    HMODULE adv = LoadLibraryA("advapi32.dll");
    if (adv != 0)
    {
        rgm_OpenProcessToken_fn      openTok = (rgm_OpenProcessToken_fn)(void*)GetProcAddress(adv, "OpenProcessToken");
        rgm_LookupPrivilegeValueA_fn lookup  = (rgm_LookupPrivilegeValueA_fn)(void*)GetProcAddress(adv, "LookupPrivilegeValueA");
        rgm_AdjustTokenPrivileges_fn adjust  = (rgm_AdjustTokenPrivileges_fn)(void*)GetProcAddress(adv, "AdjustTokenPrivileges");
        HANDLE tok = 0;
        if (openTok && lookup && adjust
         && openTok(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        {
            TOKEN_PRIVILEGES tp;
            tp.PrivilegeCount           = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (lookup(0, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid))
            {
                (void)adjust(tok, FALSE, &tp, 0, 0, 0);
            }
            CloseHandle(tok);
        }
        /* advapi32 stays loaded for the process lifetime anyway. */
    }
    s_done = 1;
}
#endif

static rgm_vm_result rgm_vm_reserve(uint64_t _bytes, uint32_t _flags)
{
    rgm_vm_result r;
    r.base      = 0;
    r.reserved  = 0;
    r.committed = 0;
    r.file      = 0;
    r.large     = 0;

#if SIZE_MAX < UINT64_MAX
    /* 32-bit target: the OS calls below take size_t/SIZE_T, so a >4GB request would silently truncate at the
     * call while the bookkeeping recorded the full 64-bit value - capacity lies, and allocations bound-checked
     * against m_reserved land in unreserved space. Reject instead. */
    if (_bytes > (uint64_t)SIZE_MAX)
    {
        return r;
    }
#endif

#if RGM_PLATFORM_WINDOWS
    /* Try huge pages first. They require eager commit on Windows -- the
     * reservation is fully physically backed at create time. Falls back
     * silently to the lazy reserve path on failure (no SeLockMemoryPrivilege,
     * no contiguous large-page-aligned block, etc.). */
    if (_flags & RGM_ARENA_FLAG_HUGE_PAGES)
    {
        rgm_enable_lock_memory_privilege();
        SIZE_T lp = GetLargePageMinimum();
        /* Skip when the large-page round-up wraps or (32-bit) outgrows SIZE_T: the (SIZE_T) cast below would
         * hand VirtualAlloc a truncated size while r.reserved recorded the full one. */
        if (lp != 0 && !rgm_align_up_wraps(_bytes, (uint64_t)lp)
         && rgm_align_up(_bytes, (uint64_t)lp) <= (uint64_t)SIZE_MAX)
        {
            uint64_t hugeBytes = rgm_align_up(_bytes, (uint64_t)lp);
            void*    p = VirtualAlloc(0, (SIZE_T)hugeBytes,
                                      MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES,
                                      PAGE_READWRITE);
            if (p != 0)
            {
                r.base      = p;
                r.reserved  = hugeBytes;
                r.committed = hugeBytes;
                r.large     = 1;
                return r;
            }
            /* Fall through to normal lazy reserve. */
        }
    }

    {
        void* p = VirtualAlloc(0, (SIZE_T)_bytes,
                              MEM_RESERVE | ((_flags & RGM_ARENA_FLAG_TOP_DOWN) ? MEM_TOP_DOWN : 0), PAGE_NOACCESS);
        if (!p && (_flags & RGM_ARENA_FLAG_TOP_DOWN))
            p = VirtualAlloc(0, (SIZE_T)_bytes, MEM_RESERVE, PAGE_NOACCESS);
        if (p != 0)
        {
            r.base     = p;
            r.reserved = _bytes;
        }
    }
#else
    {
        void* p = mmap(0, (uint64_t)_bytes, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p != MAP_FAILED)
        {
            r.base     = p;
            r.reserved = _bytes;

#   if defined(MADV_HUGEPAGE)
            /* Linux: hint the kernel to back this region with transparent
             * huge pages. Lazy commit semantics are unchanged -- mprotect
             * still drives the actual fault-in -- the kernel just picks
             * 2 MiB pages instead of 4 KiB when defrag allows. macOS lacks
             * MADV_HUGEPAGE and silently falls through with normal pages. */
            if (_flags & RGM_ARENA_FLAG_HUGE_PAGES)
            {
                (void)madvise(p, (uint64_t)_bytes, MADV_HUGEPAGE);
            }
#   else
            (void)_flags;
#   endif
        }
    }
#endif
    return r;
}

/* Commit physical backing for [_base, _base + _bytes). Returns 1 on success. */
static int rgm_vm_commit(void* _base, uint64_t _bytes)
{
#if RGM_PLATFORM_WINDOWS
    return VirtualAlloc(_base, (SIZE_T)_bytes, MEM_COMMIT, PAGE_READWRITE) != 0;
#else
    return mprotect(_base, (uint64_t)_bytes, PROT_READ | PROT_WRITE) == 0;
#endif
}

/* Arena backing kind, stored in Arena::m_backing. Picks the teardown path
 * (and disables decommit, which is meaningless for a file view). */
#define RGM_ARENA_BACKING_ANON 0u
#define RGM_ARENA_BACKING_FILE 1u
/* Windows eager-commit MEM_LARGE_PAGES reservation: anonymous teardown, but never partially decommitted. A
 * successful MEM_DECOMMIT there could not be re-committed by rgm_vm_commit (normal pages into a large-page
 * range), which would turn the next growth into a spurious out-of-memory. */
#define RGM_ARENA_BACKING_ANON_LARGE 2u
#define RGM_ARENA_BACKING_GROWABLE 3u

/* The public Arena retains its ABI and its allocation fast path: its hot fields
 * mirror the ACTIVE block. Frozen blocks own ordinary anonymous Arenas. Only a
 * slow allocation, rewind, query or teardown touches this chain. m_prefix counts
 * bytes used before this block, not reserved tails, so Save/Restore/Pop stay useful
 * without making callers encode a block number in their save points. */
typedef struct rgm_arena_block
{
    uint8_t* base;
    uint64_t reserved, committed, pos;
    struct rgm_arena_block* next;
    uint64_t prefix;
} rgm_arena_block;

typedef struct rgm_arena_chain
{
    rgm_arena_block* first;
    rgm_arena_block* active;
    rgm_arena_block* last;
    uint64_t reserved;
    uint64_t initial;
    uint64_t growth;
    uint32_t flags;
} rgm_arena_chain;

static rgm_arena_chain* rgm_arena_chain_of(const Arena* _a)
{
    return (rgm_arena_chain*)(uintptr_t)_a->m_file;
}

static void rgm_arena_chain_store(const Arena* _a, rgm_arena_chain* _c)
{
    _c->active->pos = _a->m_pos;
    _c->active->committed = _a->m_committed;
}

static void rgm_arena_chain_select(Arena* _a, rgm_arena_chain* _c, rgm_arena_block* _b)
{
    _c->active = _b;
    _a->m_base = _b->base;
    _a->m_reserved = _b->reserved;
    _a->m_committed = _b->committed;
    _a->m_pos = _b->pos;
}

static Arena rgm_arena_block_view(const rgm_arena_block* _b)
{
    Arena a = {0};
    a.m_base = _b->base; a.m_reserved = _b->reserved;
    a.m_committed = _b->committed; a.m_pos = _b->pos;
    return a;
}

/* Release the reservation/mapping at _base. Anonymous arenas hand the VM
 * range back to the OS; file-backed arenas unmap the view (the underlying
 * file persists). */
static void rgm_vm_release(void* _base, uint64_t _bytes, uint32_t _backing, uint64_t _file)
{
#if RGM_PLATFORM_WINDOWS
    (void)_bytes;
    if (_backing == RGM_ARENA_BACKING_FILE)
    {
        UnmapViewOfFile(_base);
        if (_file != 0)
        {
            CloseHandle((HANDLE)(uintptr_t)_file);
        }
    }
    else
    {
        VirtualFree(_base, 0, MEM_RELEASE);
    }
#else
    /* munmap releases both anonymous and file-backed mappings; the file
     * itself is unaffected. */
    (void)_backing;
    (void)_file;
    munmap(_base, (uint64_t)_bytes);
#endif
}

#if RGM_PLATFORM_WINDOWS
/* File paths reach the file-backed arenas in either narrow encoding a host carries on Windows: ANSI (the active code
 * page - CLI argv, getenv, rg_utrace's callers) or UTF-8 (GUI paths, and a scratch dir outside the ANSI code page).
 * CreateFileA reads every path in the ANSI code page, so a UTF-8 path with non-ASCII characters never opened. Decided
 * per string, the same rule as Omni's loader/pathutf8.h: non-ASCII AND well-formed UTF-8 is UTF-8; anything else is
 * decoded exactly as CreateFileA would (the file-API code page), so an ASCII or ANSI path opens what it always did. */
static int rgm_path_is_utf8(const char* _s)
{
    const unsigned char* p = (const unsigned char*)_s;
    int high = 0;
    while (*p)
    {
        const unsigned char c = *p;
        uint32_t n, k;
        if (c < 0x80) { ++p; continue; }
        high = 1;
        if      ((c >= 0xC2) && (c <= 0xDF)) n = 1;
        else if ((c >= 0xE0) && (c <= 0xEF)) n = 2;
        else if ((c >= 0xF0) && (c <= 0xF4)) n = 3;
        else return 0;                                /* stray continuation byte, C0/C1 overlong lead, or F5..FF */
        for (k = 1; k <= n; ++k)
        {
            if ((p[k] & 0xC0) != 0x80) return 0;      /* also stops at the NUL */
        }
        if ((c == 0xE0) && (p[1] < 0xA0)) return 0;   /* overlong 3-byte */
        if ((c == 0xED) && (p[1] > 0x9F)) return 0;   /* UTF-16 surrogate range */
        if ((c == 0xF0) && (p[1] < 0x90)) return 0;   /* overlong 4-byte */
        if ((c == 0xF4) && (p[1] > 0x8F)) return 0;   /* > U+10FFFF */
        p += n + 1;
    }
    return high;
}

/* UTF-16 form of _path (rule above) into _out; 0 when it does not fit (the caller then keeps the narrow A call). */
static int rgm_path_to_wide(const char* _path, wchar_t* _out, int _cap)
{
    const UINT cp = rgm_path_is_utf8(_path) ? CP_UTF8 : (AreFileApisANSI() ? CP_ACP : CP_OEMCP);
    return MultiByteToWideChar(cp, 0, _path, -1, _out, _cap) > 0;
}

static void rgm_delete_file(const char* _path, const wchar_t* _wpath)
{
    if (_wpath) DeleteFileW(_wpath);
    else        DeleteFileA(_path);
}

/* Registry of TEMP arena files (Windows only): base -> path, so rgArenaDestroy can unlink the file after the unmap.
 * Replaces FILE_FLAG_DELETE_ON_CLOSE, which corrupts writable mapped temps under memory pressure (see the note inside
 * rgm_vm_map_file). An unlink that fails in rgArenaDestroy (another process - AV, indexer - briefly holds the file)
 * keeps its entry with m_base = 0, and an atexit sweep retries those on a normal exit. The sweep can NOT remove the
 * file of an arena that is still live at exit: its writable view and file handle (opened without FILE_SHARE_DELETE)
 * make DeleteFile fail - such a file leaks like on a hard kill. Tiny linked list behind a one-time-init critical
 * section: temp arenas number in the dozens, create/destroy is not hot. The path bytes follow the entry: UTF-16 when
 * m_wide, else the narrow path as given (too long to convert). */
typedef struct rgm_temp_ent
{
    struct rgm_temp_ent* m_next;
    void*                m_base;   /* live view base; 0 = arena destroyed, unlink pending a retry at exit */
    uint64_t             m_wide;
} rgm_temp_ent;
/* Head read without the lock by the rgm_temp_take fast path (the critical section may not even be initialised),
 * so it is accessed atomically; every write happens under g_rgm_temp_cs. */
static rgm_atomic_ptr    g_rgm_temp_head = 0;
static CRITICAL_SECTION  g_rgm_temp_cs;
static INIT_ONCE         g_rgm_temp_once = INIT_ONCE_STATIC_INIT;
static int rgm_temp_delete(const rgm_temp_ent* _e)
{
    return (_e->m_wide ? DeleteFileW((const wchar_t*)(_e + 1)) : DeleteFileA((const char*)(_e + 1))) != 0;
}
/* Not static: also the unit tests' hook to run the exit sweep in-process (declared there, not in the public header). */
void rgm_arena_temp_sweep(void);
void rgm_arena_temp_sweep(void)
{
    /* No lock: atexit runs after main; a worker still creating arenas at that point is already broken. */
    rgm_temp_ent* e = (rgm_temp_ent*)rgm_atomic_load_ptr(&g_rgm_temp_head);
    for (; e; e = e->m_next)
    {
        (void)rgm_temp_delete(e);   /* best-effort; fails harmlessly while the view is still mapped */
    }
}
static BOOL CALLBACK rgm_temp_init(PINIT_ONCE _o, PVOID _p, PVOID* _c)
{
    (void)_o; (void)_p; (void)_c;
    InitializeCriticalSection(&g_rgm_temp_cs);
    atexit(rgm_arena_temp_sweep);
    return TRUE;
}
/* Absolute form of _wpath in a HeapAlloc'd buffer (0 on failure). The registry keys on the absolute path: a relative
 * temp path deleted later - after the process changed its current directory, or in the atexit sweep - would
 * otherwise name a different file, and rgm_temp_forget_path must match a path spelled differently. */
static wchar_t* rgm_full_path_alloc(const wchar_t* _wpath)
{
    const DWORD n = GetFullPathNameW(_wpath, 0, 0, 0);
    wchar_t*    out;
    if (n == 0)
    {
        return 0;
    }
    out = (wchar_t*)HeapAlloc(GetProcessHeap(), 0, (size_t)n * sizeof(wchar_t));
    if (out && (GetFullPathNameW(_wpath, n, out, 0) - 1u) >= n - 1u)
    {
        HeapFree(GetProcessHeap(), 0, out);   /* 0 (failure) or a grown requirement (cwd changed in between) */
        out = 0;
    }
    return out;
}
static void rgm_temp_register(void* _base, const char* _path, const wchar_t* _wpath)
{
    rgm_temp_ent*  e;
    wchar_t*       full  = _wpath ? rgm_full_path_alloc(_wpath) : 0;
    const wchar_t* wsrc  = full ? full : _wpath;
    const uint8_t* src   = wsrc ? (const uint8_t*)wsrc : (const uint8_t*)_path;
    const size_t   bytes = wsrc ? ((size_t)lstrlenW(wsrc) + 1u) * sizeof(wchar_t) : (size_t)lstrlenA(_path) + 1u;
    uint8_t*       dst;
    size_t         i;
    InitOnceExecuteOnce(&g_rgm_temp_once, rgm_temp_init, 0, 0);
    e = (rgm_temp_ent*)HeapAlloc(GetProcessHeap(), 0, sizeof(rgm_temp_ent) + bytes);
    if (!e)
    {
        if (full) HeapFree(GetProcessHeap(), 0, full);
        return;   /* worst case: this file is never unlinked (a leak, never corruption) */
    }
    e->m_base = _base;
    e->m_wide = wsrc ? 1u : 0u;
    dst = (uint8_t*)(e + 1);
    for (i = 0; i < bytes; ++i)
    {
        dst[i] = src[i];
    }
    if (full) HeapFree(GetProcessHeap(), 0, full);
    EnterCriticalSection(&g_rgm_temp_cs);
    e->m_next = (rgm_temp_ent*)g_rgm_temp_head;
    rgm_atomic_store_ptr(&g_rgm_temp_head, e);
    LeaveCriticalSection(&g_rgm_temp_cs);
}
/* Detach the registry entry of the temp view at _base. Must run BEFORE the view is unmapped: once it is, another
 * thread can map a new temp at the same address and register it, and a by-base lookup after the unmap could take
 * THAT entry - unlinking the wrong file (refused while mapped) and leaking both. */
static rgm_temp_ent* rgm_temp_take(void* _base)
{
    rgm_temp_ent*  prev = 0;
    rgm_temp_ent*  e;
    if (rgm_atomic_load_ptr(&g_rgm_temp_head) == 0)
    {
        return 0;   /* fast path: no temp arena registered (the once-init may not have run) */
    }
    EnterCriticalSection(&g_rgm_temp_cs);
    for (e = (rgm_temp_ent*)g_rgm_temp_head; e != 0; prev = e, e = e->m_next)
    {
        if (e->m_base == _base)
        {
            if (prev) prev->m_next = e->m_next;
            else      rgm_atomic_store_ptr(&g_rgm_temp_head, e->m_next);
            break;
        }
    }
    LeaveCriticalSection(&g_rgm_temp_cs);
    return e;
}
/* After the unmap + handle close: unlink the detached temp's file. A refused unlink re-queues the entry (m_base = 0,
 * never matched by rgm_temp_take again) for the atexit retry instead of dropping the path. */
static void rgm_temp_finish(rgm_temp_ent* _e)
{
    if (rgm_temp_delete(_e) || GetLastError() == ERROR_FILE_NOT_FOUND)
    {
        HeapFree(GetProcessHeap(), 0, _e);
        return;
    }
    _e->m_base = 0;
    EnterCriticalSection(&g_rgm_temp_cs);
    _e->m_next = (rgm_temp_ent*)g_rgm_temp_head;
    rgm_atomic_store_ptr(&g_rgm_temp_head, _e);
    LeaveCriticalSection(&g_rgm_temp_cs);
}
/* A persistent arena (rgArenaCreateShared / rgArenaOpenShared) now owns _path: drop any refused-unlink entry
 * (m_base == 0) queued for the same file, or the atexit retry would delete the persistent file. Live temp entries
 * are left alone (their path cannot be opened here anyway: the create is exclusive and the handle holds it). */
static void rgm_temp_forget_path(const char* _path, const wchar_t* _wpath)
{
    wchar_t*      full = 0;
    rgm_temp_ent* prev = 0;
    rgm_temp_ent* e;
    rgm_temp_ent* next;
    rgm_temp_ent* drop = 0;
    if (rgm_atomic_load_ptr(&g_rgm_temp_head) == 0)
    {
        return;
    }
    full = _wpath ? rgm_full_path_alloc(_wpath) : 0;
    EnterCriticalSection(&g_rgm_temp_cs);
    for (e = (rgm_temp_ent*)g_rgm_temp_head; e != 0; e = next)
    {
        int match = 0;
        next = e->m_next;
        if (e->m_base == 0)
        {
            if (e->m_wide)
            {
                const wchar_t* w = full ? full : _wpath;
                match = w != 0 && CompareStringOrdinal((const wchar_t*)(e + 1), -1, w, -1, TRUE) == CSTR_EQUAL;
            }
            else
            {
                match = _wpath == 0 && lstrcmpiA((const char*)(e + 1), _path) == 0;
            }
        }
        if (match)
        {
            if (prev) prev->m_next = next;
            else      rgm_atomic_store_ptr(&g_rgm_temp_head, next);
            e->m_next = drop;
            drop      = e;
        }
        else
        {
            prev = e;
        }
    }
    LeaveCriticalSection(&g_rgm_temp_cs);
    while (drop)
    {
        next = drop->m_next;
        HeapFree(GetProcessHeap(), 0, drop);
        drop = next;
    }
    if (full) HeapFree(GetProcessHeap(), 0, full);
}
#endif

/* Map a file as a shared, eagerly-backed arena region. Unlike the anonymous
 * reserve/commit path, the whole file is mapped and resident-on-demand from
 * disk, so m_committed == m_reserved == file size and no later commit step
 * runs. The OS file / mapping handles are closed immediately: on both
 * platforms the view stays valid after the handle is closed, so the Arena
 * carries no handle and teardown needs only the base pointer.
 *
 * _openExisting == 0 creates / truncates the file to _bytes; != 0 maps an
 * existing file at its current size (_bytes ignored).
 *
 * _deleteOnClose != 0 (create path only) makes the file a self-cleaning
 * temporary: POSIX unlink()s the path right after open so the inode is
 * reclaimed when the mapping is released. Windows must NOT use
 * FILE_FLAG_DELETE_ON_CLOSE for a writable mapping (see the note in the body);
 * the file is a plain sparse file there, unlinked by rgArenaDestroy after the
 * unmap (rgm_temp_register) and by a best-effort atexit sweep.
 *
 * Returns .base == 0 on any failure (open, size query, truncate, or map). */
static rgm_vm_result rgm_vm_map_file(const char* _path, uint64_t _bytes,
                                     int _openExisting, int _readOnly,
                                     int _deleteOnClose)
{
    rgm_vm_result r;
    r.base      = 0;
    r.reserved  = 0;
    r.committed = 0;
    r.file      = 0;
    r.large     = 0;

#if SIZE_MAX < UINT64_MAX
    /* 32-bit target: the view length is a SIZE_T / size_t, so a >4GB create can never map. Reject it BEFORE the
     * open: CREATE_ALWAYS / O_TRUNC would otherwise truncate (and the failure path then delete) a pre-existing
     * file at _path for a call that was bound to fail. The open-existing size is checked after the size query. */
    if (!_openExisting && _bytes > (uint64_t)SIZE_MAX)
    {
        return r;
    }
#endif

#if RGM_PLATFORM_WINDOWS
    {
        DWORD  access = _readOnly ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
        /* Always permit a concurrent writer (FILE_SHARE_WRITE), even for a read-only map: this lets us open + map a
         * file another process is actively writing (e.g. tailing an UnrealTraceServer store .utrace, or any live
         * capture). Harmless for files we own. The view is the size at map time; a concurrent append-only writer
         * never touches our mapped pages. */
        DWORD  share  = FILE_SHARE_READ | (DWORD)FILE_SHARE_WRITE;
        /* Temp files are created exclusively (CREATE_NEW): never adopt or
         * truncate a file someone else planted at _path. */
        DWORD  disp   = _openExisting ? OPEN_EXISTING
                      : (_deleteOnClose ? CREATE_NEW : CREATE_ALWAYS);
        DWORD  attr   = FILE_ATTRIBUTE_NORMAL;
        HANDLE f;
        /* TEMP FILES ARE *NOT* OPENED FILE_FLAG_DELETE_ON_CLOSE (2026-08-30; the flag came back with a library sync on
         * 2026-09-24 and was removed again on 2026-10-01 - keep it out). Windows DISCARDS dirty pages of such a file's
         * mapped sections under memory pressure instead of writing them back - the file is going away, so the mapped
         * page writer skips it - and the page then faults back in as ZEROES (sparse) or stale file bytes. Measured on
         * this exact path (12 arenas x 3.5GB, 70GB of anonymous pressure, Win11 26200):
         * DELETE_ON_CLOSE alone    -> 7,291,845 corrupt pages of 10.7M written;
         * DELETE_ON_CLOSE + SPARSE ->   674,267 corrupt pages;
         * SPARSE only / plain      ->         0.
         * That silently corrupted every mmap-backed op/chain column on captures big enough to feel pressure (the
         * 0x0000FFFFFFFF0000 chainPrev crash: a 6-byte OpIndex48 straddling a dropped page). Deletion is handled by
         * rgm_temp_register below: unlink on rgArenaDestroy + an atexit sweep. A hard kill can leak the temp file -
         * callers with stronger needs keep their own registry (Omni's opStoreTempRegister) or sweep their scratch
         * dir; a leaked file is recoverable, a silently zeroed page is not. */
        /* UTF-8 or ANSI path (rgm_path_to_wide); a path too long for the stack buffer keeps the narrow call. */
        wchar_t        wbuf[2048];
        const wchar_t* wpath = rgm_path_to_wide(_path, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0]))) ? wbuf : 0;
        f = wpath ? CreateFileW(wpath, access, share, 0, disp, attr, 0)
                  : CreateFileA(_path, access, share, 0, disp, attr, 0);
        if (f == INVALID_HANDLE_VALUE && _deleteOnClose && !_openExisting && GetLastError() == ERROR_FILE_EXISTS)
        {
            /* A temp of this name leaked by a hard kill (nothing unlinks it then). The delete fails while any
             * process still maps or holds the file, so a live file is never adopted or truncated - only a dead
             * leftover makes way for the exclusive create. */
            rgm_delete_file(_path, wpath);
            f = wpath ? CreateFileW(wpath, access, share, 0, disp, attr, 0)
                      : CreateFileA(_path, access, share, 0, disp, attr, 0);
        }
        if (f == INVALID_HANDLE_VALUE)
        {
            return r;
        }

        if (_deleteOnClose && !_openExisting)
        {
            /* OPSCALE NTFS caveat hardening: mark scratch temp files SPARSE before the mapping sizes
             * them, so a huge lazy reserve (8-64 GB per arena) costs zero physical disk until pages are
             * actually written - including on volumes where CreateFileMapping would otherwise eagerly
             * allocate the full reserve. Best-effort: filesystems without sparse support (exFAT/FAT32)
             * fail the ioctl and keep the eager behavior (OMNI_OPS_MMAP=0 remains the opt-out there).
             * Persistent shared files (_deleteOnClose == 0, e.g. the PDB cache) are left non-sparse. */
            DWORD br = 0;
            DeviceIoControl(f, FSCTL_SET_SPARSE, 0, 0, 0, 0, &br, 0);
        }

        uint64_t size = _bytes;
        if (_openExisting)
        {
            LARGE_INTEGER li;
            if (!GetFileSizeEx(f, &li) || li.QuadPart <= 0)
            {
                CloseHandle(f);
                return r;
            }
            size = (uint64_t)li.QuadPart;
        }

#if SIZE_MAX < UINT64_MAX
        /* 32-bit target: MapViewOfFile takes a SIZE_T view size - a >4GB file would map a truncated view while
         * m_reserved/m_committed recorded the full size, and offset walks past the view would fault. Reject
         * (only an existing file can get here: the create size was checked before the open). */
        if (size > (uint64_t)SIZE_MAX)
        {
            CloseHandle(f);
            return r;
        }
#endif

        {
            DWORD  prot = _readOnly ? PAGE_READONLY : PAGE_READWRITE;
            /* On create, the max-size args grow the file to `size`; on open,
             * 0/0 maps the whole existing file. */
            HANDLE map = CreateFileMappingA(f, 0, prot,
                            _openExisting ? 0u : (DWORD)(size >> 32),
                            _openExisting ? 0u : (DWORD)(size & 0xffffffffu),
                            0);
            if (map == 0)
            {
                CloseHandle(f);
                /* Don't leave a zero/partial file behind on a failed create (DELETE_ON_CLOSE
                 * self-cleans when active; open-existing never created anything). */
                if (!_openExisting && !(attr & FILE_FLAG_DELETE_ON_CLOSE))
                {
                    rgm_delete_file(_path, wpath);
                }
                return r;
            }
            {
                DWORD viewAccess = _readOnly ? FILE_MAP_READ : FILE_MAP_ALL_ACCESS;
                void* base = MapViewOfFile(map, viewAccess, 0, 0, (SIZE_T)size);
                /* The mapping handle can go now -- the view keeps the file mapped.
                 * A writable view keeps the FILE handle: FlushViewOfFile only
                 * starts the write-back, and FlushFileBuffers (rgArenaFlush)
                 * needs the handle to make it durable. */
                CloseHandle(map);
                if (base == 0 || _readOnly)
                {
                    CloseHandle(f);
                    f = INVALID_HANDLE_VALUE;
                }
                if (base == 0)
                {
                    if (!_openExisting && !(attr & FILE_FLAG_DELETE_ON_CLOSE))
                    {
                        rgm_delete_file(_path, wpath);
                    }
                    return r;
                }
                r.base      = base;
                r.reserved  = size;
                r.committed = size;
                r.file      = (f != INVALID_HANDLE_VALUE) ? (uint64_t)(uintptr_t)f : 0;
                if (_deleteOnClose && !_openExisting)
                {
                    rgm_temp_register(base, _path, wpath);   /* unlink on rgArenaDestroy / atexit (replaces DELETE_ON_CLOSE) */
                }
                else
                {
                    rgm_temp_forget_path(_path, wpath);      /* a persistent arena owns the path now */
                }
            }
        }
    }
#else
    {
        int flags = _readOnly ? O_RDONLY
                              : (O_RDWR | (_openExisting ? 0 : (O_CREAT | O_TRUNC)));
        int mode  = 0644;
        if (_deleteOnClose && !_openExisting)
        {
            /* Temp files: create exclusively (O_EXCL also refuses to follow a
             * symlink at _path) and owner-only, so a file or symlink planted
             * at a shared-directory path can neither be truncated through nor
             * read while the name briefly exists. */
            flags = O_RDWR | O_CREAT | O_EXCL;
#if defined(O_NOFOLLOW)
            flags |= O_NOFOLLOW;
#endif
            mode  = 0600;
        }
#if defined(O_CLOEXEC)
        flags |= O_CLOEXEC;
#endif
        int fd = open(_path, flags, mode);
        if (fd < 0)
        {
            return r;
        }

        /* Self-cleaning temp: drop the name now -- the open fd (and the mmap
         * below, which takes its own reference) keep the inode alive until the
         * mapping is released or the process dies, then the OS reclaims it. */
        if (_deleteOnClose && !_openExisting)
        {
            unlink(_path);
        }

        uint64_t size = _bytes;
        if (_openExisting)
        {
            struct stat st;
            if (fstat(fd, &st) != 0 || st.st_size <= 0)
            {
                close(fd);
                return r;
            }
            size = (uint64_t)st.st_size;
        }
        else if (ftruncate(fd, (off_t)size) != 0)
        {
            close(fd);
            if (!_deleteOnClose)   /* don't leave a zero/partial file behind on a failed create */
            {
                unlink(_path);
            }
            return r;
        }

#if SIZE_MAX < UINT64_MAX
        /* 32-bit target: mmap takes a size_t length - a >4GB file would map a truncated view while
         * m_reserved/m_committed recorded the full size. Reject (open-existing only: the create size was
         * checked before the open). */
        if (size > (uint64_t)SIZE_MAX)
        {
            close(fd);
            return r;
        }
#endif

        {
            int   prot = PROT_READ | (_readOnly ? 0 : PROT_WRITE);
            void* base = mmap(0, (uint64_t)size, prot, MAP_SHARED, fd, 0);
            /* mmap keeps its own reference; closing fd does not unmap. */
            close(fd);
            if (base == MAP_FAILED)
            {
                if (!_openExisting && !_deleteOnClose)
                {
                    unlink(_path);
                }
                return r;
            }
            r.base      = base;
            r.reserved  = size;
            r.committed = size;
        }
    }
#endif
    return r;
}

/* -------------------------------------------------------------------------
 * Internal helpers.
 * ------------------------------------------------------------------------- */

#define RGM_ARENA_DEFAULT_ALIGN 16

/* Minimum bytes to commit at once, to amortize the syscall cost. Picked at
 * 64 KiB to match Windows' allocation granularity; on POSIX mprotect costs
 * the same regardless of size, so any reasonable value works. */
#define RGM_COMMIT_MIN_CHUNK (64ull * 1024ull)

/* Cap on the geometric commit step. Pure doubling is ideal for small arenas (O(log N)
 * commit syscalls), but on a multi-GB arena the final 2x over-commits up to ~1 GB that is
 * never touched (e.g. a 3 GB op-store column doubles 2->4 GB). Past this cap the arena
 * grows LINEARLY by RGM_COMMIT_MAX_STEP, so committed stays within one step of the high
 * water mark. 64 MB keeps the extra commit syscalls negligible (a few dozen on a 3 GB
 * arena) while bounding wasted commit to <64 MB per arena. */
#define RGM_COMMIT_MAX_STEP  (64ull * 1024ull * 1024ull)

/* An Arena with m_base == 0 is treated as uninitialised: queries report
 * zero, Alloc returns 0, Destroy / Clear do nothing. */
static int rgm_arena_is_live(const Arena* _a)
{
    return _a != 0 && _a->m_base != 0;
}

/* Ensure pages covering [0 .. _required_pos) are committed. Grows the
 * committed region geometrically (at least 2x previous) and never below
 * RGM_COMMIT_MIN_CHUNK, so a stream of small allocations only triggers
 * O(log N) commit syscalls instead of one per page crossed. Returns 1
 * on success. */
static int rgm_arena_ensure_committed(Arena* _a, uint64_t _required_pos)
{
    if (_required_pos <= _a->m_committed)
    {
        return 1;
    }
    if (_required_pos > _a->m_reserved)
    {
        return 0;
    }

    uint64_t target = _a->m_committed * 2;
    if (target > _a->m_committed + RGM_COMMIT_MAX_STEP)	/* cap the doubling on large arenas (see RGM_COMMIT_MAX_STEP) */
    {
        target = _a->m_committed + RGM_COMMIT_MAX_STEP;
    }
    if (target < _required_pos)
    {
        target = _required_pos;
    }
    if (target < RGM_COMMIT_MIN_CHUNK)
    {
        target = RGM_COMMIT_MIN_CHUNK;
    }
    target = rgm_align_up(target, rgm_page_size());
    if (target > _a->m_reserved)
    {
        target = _a->m_reserved;
    }

    uint64_t extra = target - _a->m_committed;
    if (!rgm_vm_commit(_a->m_base + _a->m_committed, extra))
    {
        /* The geometric step is an amortisation, not a requirement. Near the commit limit (system commit charge,
         * a job / container memory cap) the step can be refused while the pages this allocation actually needs
         * would still fit: failing here turned up to RGM_COMMIT_MAX_STEP of available memory into a spurious
         * out-of-memory (MEASURED: a 160 MB budget stopped at 128 MB and refused even a 4 KiB allocation).
         * Retry with exactly the pages required; only that failing is a real exhaustion. */
        uint64_t exact = rgm_align_up(_required_pos, rgm_page_size());
        if (exact > _a->m_reserved)
        {
            exact = _a->m_reserved;
        }
        if (exact >= target || !rgm_vm_commit(_a->m_base + _a->m_committed, exact - _a->m_committed))
        {
            return 0;
        }
        target = exact;
    }
    _a->m_committed = target;
    return 1;
}

/* Core aligned bump-allocation. Advances pos and returns the user pointer.
 * Returns 0 on out-of-memory or invalid args. */
static void* rgm_arena_grow_alloc(Arena* _a, uint64_t _size, uint64_t _align);

static void* rgm_arena_alloc_internal(Arena* _a, uint64_t _size, uint64_t _align)
{
    /* Callers pass a validated power of two (>= 8); see rgArenaAllocAligned. */
    RGM_ASSERT(_align >= 8 && (_align & (_align - 1)) == 0);

    if (_size == 0)
    {
        return 0;
    }

    /* Align pos up so the returned pointer satisfies _align. */
    uintptr_t user_target = (uintptr_t)_a->m_base + (uintptr_t)_a->m_pos;
    uint64_t  padding     = rgm_align_padding(user_target, _align);

    uint64_t user_off = _a->m_pos + padding;
    uint64_t new_pos  = user_off + _size;

    /* new_pos < user_off catches a uint64_t wrap when _size is pathologically
     * large; without it the wrapped value would compare under _a->m_reserved. */
    if (user_off < _a->m_pos || new_pos < user_off)
    {
        return 0;
    }
    if (new_pos > _a->m_reserved)
    {
        return _a->m_backing == RGM_ARENA_BACKING_GROWABLE
            ? rgm_arena_grow_alloc(_a, _size, _align) : 0;
    }
    if (!rgm_arena_ensure_committed(_a, new_pos))
    {
        return 0;
    }

    _a->m_pos = new_pos;
    return _a->m_base + user_off;
}

/* Only capacity exhaustion grows the chain. A commit failure is a real resource
 * failure, not a reason to reserve another block and retry indefinitely. Neither
 * failure publishes a new active block or invalidates any earlier allocation. */
static void* rgm_arena_grow_alloc(Arena* _a, uint64_t _size, uint64_t _align)
{
    rgm_arena_chain* c = rgm_arena_chain_of(_a);
    if (_align > (uint64_t)SIZE_MAX || _size > (uint64_t)SIZE_MAX - (_align - 1u)) return 0;
    const uint64_t used = c->active->prefix + _a->m_pos;
    rgm_arena_chain_store(_a, c);
    for (rgm_arena_block* b = c->active->next; b; b = b->next)
    {
        const uint64_t pad = rgm_align_padding((uintptr_t)b->base, _align);
        if (_size > b->reserved || pad > b->reserved - _size) continue;
        Arena view = rgm_arena_block_view(b);
        void* p = rgm_arena_alloc_internal(&view, _size, _align);
        if (!p) return 0;
        b->pos = view.m_pos; b->committed = view.m_committed; b->prefix = used;
        rgm_arena_chain_select(_a, c, b);
        return p;
    }

    const uint64_t cap = c->initial > RGM_COMMIT_MAX_STEP ? c->initial : RGM_COMMIT_MAX_STEP;
    const uint64_t next = c->growth > cap / 2u ? cap : c->growth * 2u;
    const uint64_t need = _size + (_align - 1u);
    const uint64_t request = need > next ? need : next;
    const uint64_t page = rgm_page_size();
    if (rgm_align_up_wraps(request, page)) return 0;
    const uint64_t rounded = rgm_align_up(request, page);
    /* UINT64_MAX is the invalid-save sentinel, so the logical address space
     * must stay strictly below it, even on a platform able to reserve more. */
    if (rounded > (uint64_t)SIZE_MAX || rounded >= UINT64_MAX - c->reserved) return 0;
    Arena fresh = {0};
    if (rgArenaCreateEx(&fresh, rounded, c->flags) != RGM_ERROR_OK) return 0;
    void* p = rgm_arena_alloc_internal(&fresh, _size, _align);
    rgm_arena_block* b = p ? (rgm_arena_block*)calloc(1, sizeof(*b)) : 0;
    if (!b) { rgArenaDestroy(&fresh); return 0; }
    b->base = fresh.m_base; b->reserved = fresh.m_reserved;
    b->committed = fresh.m_committed; b->pos = fresh.m_pos; b->prefix = used;
    c->last->next = b; c->last = b; c->reserved += b->reserved; c->growth = next;
    rgm_arena_chain_select(_a, c, b);
    return p;
}

static int32_t rgm_arena_create_growable(Arena* _arena, uint64_t _size, uint32_t _flags)
{
    /* Ordinary blocks preserve lazy commitment; huge-page hints would eagerly
     * commit whole reservations on Windows. TOP_DOWN remains a useful hint. */
    const uint32_t flags = _flags & RGM_ARENA_FLAG_TOP_DOWN;
    const uint64_t page = rgm_page_size();
    if (rgm_align_up_wraps(_size, page) || rgm_align_up(_size, page) > (uint64_t)SIZE_MAX)
        return RGM_ERROR_ERR_OVERFLOW;
    Arena first = {0};
    const int32_t rc = rgArenaCreateEx(&first, _size, flags);
    if (rc != RGM_ERROR_OK) return rc;
    rgm_arena_chain* c = (rgm_arena_chain*)calloc(1, sizeof(*c));
    rgm_arena_block* b = c ? (rgm_arena_block*)calloc(1, sizeof(*b)) : 0;
    if (!b) { free(c); rgArenaDestroy(&first); return RGM_ERROR_ERR_NO_MEMORY; }
    b->base = first.m_base; b->reserved = first.m_reserved; b->committed = first.m_committed;
    c->first = c->active = c->last = b; c->reserved = c->initial = c->growth = b->reserved; c->flags = flags;
    first.m_backing = RGM_ARENA_BACKING_GROWABLE; first.m_file = (uint64_t)(uintptr_t)c;
    *_arena = first;
    return RGM_ERROR_OK;
}

/* -------------------------------------------------------------------------
 * Public API.
 * ------------------------------------------------------------------------- */

/* Reserve _arenaSize bytes of virtual address space and populate *_arena. */
int32_t rgArenaCreate(Arena* _arena, uint64_t _arenaSize)
{
    return rgArenaCreateEx(_arena, _arenaSize, RGM_ARENA_FLAG_NONE);
}

/* Reserve _arenaSize bytes with caller-supplied flags. See rg_memory.h
 * for the RGM_ARENA_FLAG_* set. Hint-style flags (huge pages) never fail
 * the creation -- they degrade to the normal-pages path silently. */
int32_t rgArenaCreateEx(Arena* _arena, uint64_t _arenaSize, uint32_t _flags)
{
    if (_arena == 0 || _arenaSize == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }
    if (_flags & RGM_ARENA_FLAG_GROWABLE)
    {
        return rgm_arena_create_growable(_arena, _arenaSize, _flags);
    }

    uint64_t      page    = rgm_page_size();
    if (rgm_align_up_wraps(_arenaSize, page))
    {
        return RGM_ERROR_ERR_OVERFLOW;   /* page round-up would wrap to 0 */
    }
    uint64_t      request = rgm_align_up(_arenaSize, page);
    rgm_vm_result r       = rgm_vm_reserve(request, _flags);
    if (r.base == 0)
    {
        return RGM_ERROR_ERR_NO_MEMORY;
    }

    _arena->m_base      = (uint8_t*)r.base;
    _arena->m_reserved  = r.reserved;
    _arena->m_committed = r.committed; /* non-zero on the eager-commit huge-pages path. */
    _arena->m_pos       = 0;
    _arena->m_backing   = r.large ? RGM_ARENA_BACKING_ANON_LARGE : RGM_ARENA_BACKING_ANON;
    _arena->m_file      = 0;
    _arena->m_readOnly  = 0;
    return RGM_ERROR_OK;
}

/* Create an arena backed by a file mapping (shared memory / persistence).
 *
 * The whole file is created at _arenaSize bytes and mapped MAP_SHARED, so
 * allocations land directly in the file and survive process exit. Combined
 * with the offset-based HashMap (rgHashMapSave / rgHashMapOpen) this gives a
 * persistent, position-independent on-disk hash map. See rg_memory.h. */
/* Validate the rounded size before any create can truncate an existing file.
 * File lengths use signed LARGE_INTEGER / off_t even on 64-bit targets. */
static int rgm_shared_size_overflows(uint64_t _size)
{
    const uint64_t page = rgm_page_size();
    if (rgm_align_up_wraps(_size, page)) return 1;
    const uint64_t rounded = rgm_align_up(_size, page);
#if RGM_PLATFORM_WINDOWS
    const uint64_t fileMax = (uint64_t)INT64_MAX;
#else
    const uint64_t fileMax = (UINT64_C(1) << (sizeof(off_t) * 8u - 1u)) - 1u;
#endif
    return rounded > fileMax || rounded > (uint64_t)SIZE_MAX;
}

int32_t rgArenaCreateShared(Arena* _arena, const char* _path, uint64_t _arenaSize)
{
    if (_arena == 0 || _path == 0 || _arenaSize == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }

    if (rgm_shared_size_overflows(_arenaSize))
    {
        return RGM_ERROR_ERR_OVERFLOW;   /* checked before the create truncates anything at _path */
    }
    uint64_t      size = rgm_align_up(_arenaSize, rgm_page_size());
    rgm_vm_result r    = rgm_vm_map_file(_path, size, 0 /*create*/, 0 /*rw*/, 0 /*keep file*/);
    if (r.base == 0)
    {
        return RGM_ERROR_ERR_IO;
    }

    _arena->m_base      = (uint8_t*)r.base;
    _arena->m_reserved  = r.reserved;
    _arena->m_committed = r.committed; /* whole file is backed; no later commit step. */
    _arena->m_pos       = 0;
    _arena->m_backing   = RGM_ARENA_BACKING_FILE;
    _arena->m_file      = r.file;
    _arena->m_readOnly  = 0;
    return RGM_ERROR_OK;
}

/* Create a shared file-backed arena whose file is an auto-deleting temporary
 * (see the header). Identical to rgArenaCreateShared except for the delete-on-
 * close request, so the file cannot outlive the process. */
int32_t rgArenaCreateSharedTemp(Arena* _arena, const char* _path, uint64_t _arenaSize)
{
    if (_arena == 0 || _path == 0 || _arenaSize == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }

    if (rgm_shared_size_overflows(_arenaSize))
    {
        return RGM_ERROR_ERR_OVERFLOW;
    }
    uint64_t      size = rgm_align_up(_arenaSize, rgm_page_size());
    rgm_vm_result r    = rgm_vm_map_file(_path, size, 0 /*create*/, 0 /*rw*/, 1 /*delete on close*/);
    if (r.base == 0)
    {
        return RGM_ERROR_ERR_IO;
    }

    _arena->m_base      = (uint8_t*)r.base;
    _arena->m_reserved  = r.reserved;
    _arena->m_committed = r.committed;
    _arena->m_pos       = 0;
    _arena->m_backing   = RGM_ARENA_BACKING_FILE;
    _arena->m_file      = r.file;
    _arena->m_readOnly  = 0;
    return RGM_ERROR_OK;
}

/* Map an existing arena file (as written by a prior rgArenaCreateShared
 * session). The arena reports the whole file as used (m_pos == m_reserved);
 * rgHashMapOpen rewinds m_pos to the persisted high-water mark so a reopened
 * map can be appended to. Pass _readOnly != 0 for a read-only mapping. */
int32_t rgArenaOpenShared(Arena* _arena, const char* _path, int _readOnly)
{
    if (_arena == 0 || _path == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }

    rgm_vm_result r = rgm_vm_map_file(_path, 0, 1 /*open existing*/, _readOnly, 0 /*keep file*/);
    if (r.base == 0)
    {
        return RGM_ERROR_ERR_IO;
    }

    _arena->m_base      = (uint8_t*)r.base;
    _arena->m_reserved  = r.reserved;
    _arena->m_committed = r.committed;
    _arena->m_pos       = r.reserved; /* rgHashMapOpen resets to the stored high-water. */
    _arena->m_backing   = RGM_ARENA_BACKING_FILE;
    _arena->m_file      = r.file;
    _arena->m_readOnly  = _readOnly ? 1u : 0u;   /* every allocation fails (rgArenaAlloc*) */
    return RGM_ERROR_OK;
}

/* Flush a file-backed arena's dirty pages to disk. No-op on anonymous
 * arenas. Destroy also flushes via unmap; this is an explicit checkpoint. */
void rgArenaFlush(Arena* _arena)
{
    if (!rgm_arena_is_live(_arena) || _arena->m_backing != RGM_ARENA_BACKING_FILE)
    {
        return;
    }
#if RGM_PLATFORM_WINDOWS
    /* FlushViewOfFile only initiates the write-back of the view; the data is
     * durable once FlushFileBuffers returns. Read-only views keep no handle
     * and have nothing to flush. */
    if (_arena->m_file == 0)
    {
        return;
    }
    (void)FlushViewOfFile(_arena->m_base, (SIZE_T)_arena->m_committed);
    (void)FlushFileBuffers((HANDLE)(uintptr_t)_arena->m_file);
#else
    (void)msync(_arena->m_base, (uint64_t)_arena->m_committed, MS_SYNC);
#endif
}

/* Test whether _arena is initialised and holds a live VM reservation. */
int rgArenaIsValid(Arena* _arena)
{
    return rgm_arena_is_live(_arena) ? 1 : 0;
}

/* Sparse-file support for the volume holding _path. See the header: this is a
 * CAPABILITY query, not a filesystem-name check - ReFS and Dev Drives support
 * sparse files and must not be lumped in with exFAT. */
int32_t rgVmPathSupportsSparse(const char* _path)
{
#if RGM_PLATFORM_WINDOWS
    wchar_t wpath[1024];
    wchar_t root[MAX_PATH];
    DWORD   flags = 0;

    if (!_path || !_path[0])
    {
        return -1;
    }
    /* UTF-8 or ANSI path (rgm_path_to_wide): a GUI scratch folder under a non-ANSI user name must still resolve. */
    if (!rgm_path_to_wide(_path, wpath, (int)(sizeof(wpath) / sizeof(wpath[0]))))
    {
        return -1;
    }
    /* Resolve the mount point (works on a path that does not exist yet, as long
     * as an ancestor does - which is the case for a temp-file prefix). */
    if (!GetVolumePathNameW(wpath, root, (DWORD)(sizeof(root) / sizeof(root[0]))))
    {
        return -1;
    }
    if (!GetVolumeInformationW(root, 0, 0, 0, 0, &flags, 0, 0))
    {
        return -1;
    }
    return (flags & FILE_SUPPORTS_SPARSE_FILES) ? 1 : 0;
#elif defined(__linux__) || defined(__APPLE__)
    /* Most POSIX filesystems grow a truncated file sparsely, but FAT / exFAT
     * (and HFS+ on macOS) allocate or zero-fill the whole length, so ask the
     * filesystem rather than assuming. _path may not exist yet: strip trailing
     * components until statfs succeeds on an existing ancestor. */
    char           buf[4096];
    struct statfs  sfs;
    uint32_t       len = 0;

    if (!_path || !_path[0])
    {
        return -1;
    }
    while (_path[len] != 0)
    {
        if (len + 1u >= (uint32_t)sizeof(buf))
        {
            return -1;
        }
        buf[len] = _path[len];
        ++len;
    }
    buf[len] = 0;

    for (;;)
    {
        if (statfs(buf, &sfs) == 0)
        {
            break;
        }
        /* Drop the last path component. */
        while (len > 0 && buf[len - 1] == '/') --len;
        while (len > 0 && buf[len - 1] != '/') --len;
        while (len > 1 && buf[len - 1] == '/') --len;
        if (len == 0)
        {
            buf[0] = '.';
            buf[1] = 0;
            if (statfs(buf, &sfs) != 0)
            {
                return -1;
            }
            break;
        }
        buf[len] = 0;
    }

#   if defined(__linux__)
    switch ((uint64_t)(unsigned long)sfs.f_type)
    {
        case 0x4d44ull:     /* MSDOS_SUPER_MAGIC (FAT12/16/32, vfat) */
        case 0x2011bab0ull: /* EXFAT_SUPER_MAGIC                     */
        case 0x4244ull:     /* HFS_SUPER_MAGIC                       */
        case 0x482bull:     /* HFSPLUS_SUPER_MAGIC                   */
            return 0;
        default:
            return 1;
    }
#   else
    {
        /* macOS: APFS supports sparse files; HFS+, FAT and exFAT do not. */
        static const char* const s_noSparse[] = { "hfs", "msdos", "exfat" };
        uint32_t i;
        for (i = 0; i < (uint32_t)(sizeof(s_noSparse) / sizeof(s_noSparse[0])); ++i)
        {
            const char* a = sfs.f_fstypename;
            const char* b = s_noSparse[i];
            while (*a != 0 && *a == *b) { ++a; ++b; }
            if (*a == 0 && *b == 0)
            {
                return 0;
            }
        }
        return 1;
    }
#   endif
#else
    (void)_path;
    return -1;
#endif
}

/* Release the VM reservation and put *_arena back into the inert state.
 * Idempotent and 0-safe. */
void rgArenaDestroy(Arena* _arena)
{
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
#if RGM_PLATFORM_WINDOWS
    /* Temp arenas only (persistent shared files are not registered). Detached while the view is still ours - see
     * rgm_temp_take - and unlinked after the unmap + handle close below. */
    rgm_temp_ent* temp = (_arena->m_backing == RGM_ARENA_BACKING_FILE) ? rgm_temp_take(_arena->m_base) : 0;
#endif
    if (_arena->m_backing == RGM_ARENA_BACKING_GROWABLE)
    {
        rgm_arena_chain* c = rgm_arena_chain_of(_arena);
        for (rgm_arena_block* b = c->first; b;)
        {
            rgm_arena_block* next = b->next;
            rgm_vm_release(b->base, b->reserved, RGM_ARENA_BACKING_ANON, 0);
            free(b); b = next;
        }
        free(c);
    }
    else rgm_vm_release(_arena->m_base, _arena->m_reserved, _arena->m_backing, _arena->m_file);
#if RGM_PLATFORM_WINDOWS
    if (temp)
    {
        rgm_temp_finish(temp);
    }
#endif
    _arena->m_base      = 0;
    _arena->m_reserved  = 0;
    _arena->m_committed = 0;
    _arena->m_pos       = 0;
    _arena->m_backing   = RGM_ARENA_BACKING_ANON;
    _arena->m_file      = 0;
    _arena->m_readOnly  = 0;
}

/* Reset the bump pointer to 0; keeps committed pages hot for reuse. */
void rgArenaClear(Arena* _arena)
{
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
    if (_arena->m_backing == RGM_ARENA_BACKING_GROWABLE)
    {
        rgm_arena_chain* c = rgm_arena_chain_of(_arena);
        rgm_arena_chain_store(_arena, c);
        for (rgm_arena_block* b = c->first; b; b = b->next) { b->pos = 0; b->prefix = 0; }
        c->growth = c->initial;
        rgm_arena_chain_select(_arena, c, c->first);
    }
    else _arena->m_pos = 0;
    /* Committed pages are intentionally kept hot for reuse. */
}

/* Default-aligned (16-byte) bump allocation, with an inlined fast path for the common case. */
void* rgArenaAlloc(Arena* restrict _arena, uint64_t _size)
{
    if (!rgm_arena_is_live(_arena) || _size == 0 || _arena->m_readOnly)
    {
        return 0;
    }

    /* Fast path: the common case where the bump fits inside already-committed
     * pages. Avoids the function-call + reserved/commit checks of the cold path.
     * The new_pos >= user_off guard catches uint64_t wrap when _size is close
     * to SIZE_MAX -- without it the wrapped value would slip past the committed
     * check and we'd hand out an aliasing pointer while rewinding m_pos. */
    uint64_t  size     = (uint64_t)_size;
    uintptr_t target   = (uintptr_t)_arena->m_base + (uintptr_t)_arena->m_pos;
    uint64_t  pad      = rgm_align_padding(target, RGM_ARENA_DEFAULT_ALIGN);
    uint64_t  user_off = _arena->m_pos + pad;
    uint64_t  new_pos  = user_off + size;
    if (user_off >= _arena->m_pos && new_pos >= user_off && new_pos <= _arena->m_committed)
    {
        _arena->m_pos = new_pos;
        return _arena->m_base + user_off;
    }

    /* Slow path: needs more committed pages, hits the reserved cap, or
     * detected the overflow above and needs to bail out cleanly. */
    return rgm_arena_alloc_internal(_arena, size, RGM_ARENA_DEFAULT_ALIGN);
}

/* Bump allocation with a caller-specified power-of-two alignment. */
void* rgArenaAllocAligned(Arena* restrict _arena, uint64_t _size, uint64_t _alignment)
{
    if (!rgm_arena_is_live(_arena) || _size == 0 || _arena->m_readOnly)
    {
        return 0;
    }

    /* 0 means "default"; any other value must be a power of two. Reject
     * non-powers of two BEFORE clamping small values up to 8, or 3/5/6/7
     * would silently succeed with an 8-aligned pointer that does not honour
     * the request. The padding mask math is only valid for powers of two. */
    uint64_t align = (uint64_t)_alignment;
    if (align == 0)
    {
        align = RGM_ARENA_DEFAULT_ALIGN;
    }
    if (align > (uint64_t)SIZE_MAX || (align & (align - 1)))
    {
        return 0;
    }
    if (align < 8)
    {
        align = 8;
    }
    {
        uint64_t  size     = (uint64_t)_size;
        uintptr_t target   = (uintptr_t)_arena->m_base + (uintptr_t)_arena->m_pos;
        uint64_t  pad      = rgm_align_padding(target, align);
        uint64_t  user_off = _arena->m_pos + pad;
        uint64_t  new_pos  = user_off + size;
        /* See rgArenaAlloc for the new_pos >= user_off rationale. */
        if (user_off >= _arena->m_pos && new_pos >= user_off && new_pos <= _arena->m_committed)
        {
            _arena->m_pos = new_pos;
            return _arena->m_base + user_off;
        }
    }

    return rgm_arena_alloc_internal(_arena, (uint64_t)_size, align);
}

/* Rewind the bump pointer by _size bytes (LIFO; the value is unchecked). */
void rgArenaPop(Arena* _arena, uint64_t _size)
{
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
    if (_arena->m_backing == RGM_ARENA_BACKING_GROWABLE && _size > _arena->m_pos)
    {
        const uint64_t used = rgArenaUsed(_arena);
        if (_size > used) { RGM_FAIL("rgArenaPop: size exceeds current position"); return; }
        rgArenaRestore(_arena, used - _size);
        return;
    }
    if ((uint64_t)_size > _arena->m_pos)
    {
        RGM_FAIL("rgArenaPop: size exceeds current position");
        return;
    }
    _arena->m_pos -= (uint64_t)_size;
}

/* Like rgArenaPop, but debug-asserts the resulting position is _alignment-aligned. */
void rgArenaPopAligned(Arena* _arena, uint64_t _size, uint64_t _alignment)
{
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
    if ((uint64_t)_size > rgArenaUsed(_arena))
    {
        RGM_FAIL("rgArenaPopAligned: size exceeds current position");
        return;
    }
    rgArenaPop(_arena, _size);

    if (_alignment > 1)
    {
        uintptr_t addr = (uintptr_t)_arena->m_base + (uintptr_t)_arena->m_pos;
        (void)addr;
        RGM_ASSERT((addr & ((uintptr_t)_alignment - 1)) == 0
                   && "rgArenaPopAligned: position not aligned to the given alignment");
    }
}

/* Capture the current high-water mark for a later rgArenaRestore.
 * Returns RGM_ARENA_INVALID_SAVE_POINT for a 0 or uninitialised arena so
 * callers can distinguish that failure from an empty arena (which legitimately
 * returns 0). */
ArenaSavePoint rgArenaSave(Arena* _arena)
{
    return rgm_arena_is_live(_arena) ? rgArenaUsed(_arena) : RGM_ARENA_INVALID_SAVE_POINT;
}

/* Rewind to a previously captured save point.
 * The invalid-save-point sentinel is treated as a silent no-op so callers can
 * pair rgArenaSave / rgArenaRestore without an explicit validity check. */
void rgArenaRestore(Arena* _arena, ArenaSavePoint _save)
{
    if (_save == RGM_ARENA_INVALID_SAVE_POINT)
    {
        return;
    }
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
    if (_arena->m_backing == RGM_ARENA_BACKING_GROWABLE)
    {
        rgm_arena_chain* c = rgm_arena_chain_of(_arena);
        const uint64_t activePrefix = c->active->prefix;
        if (_save > activePrefix + _arena->m_pos)
        {
            RGM_FAIL("rgArenaRestore: save point is ahead of current position");
            return;
        }
        /* A save point inside the active block - every scratch scope that did not cross a block boundary - is a
         * plain rewind of the mirrored position: the blocks after the active one are already empty and the ones
         * before it are untouched, so the chain walk below would select this same block with this same position.
         * STRICTLY inside: a save point equal to the block's start is left to the walk, which hands it to the
         * earlier block that ends there (unchanged behaviour). MEASURED: scratch save / alloc / restore on a
         * 14-block chain 11.2 -> 4.2 ns. */
        if (_save > activePrefix)
        {
            _arena->m_pos = _save - activePrefix;
            return;
        }
        rgm_arena_chain_store(_arena, c);
        uint64_t prefix = 0;
        for (rgm_arena_block* b = c->first; b; b = b->next)
        {
            if (_save <= prefix + b->pos)
            {
                b->prefix = prefix; b->pos = _save - prefix;
                for (rgm_arena_block* tail = b->next; tail; tail = tail->next) tail->pos = 0;
                rgm_arena_chain_select(_arena, c, b);
                return;
            }
            prefix += b->pos;
        }
    }
    else
    {
        if (_save > _arena->m_pos)
        {
            RGM_FAIL("rgArenaRestore: save point is ahead of current position");
            return;
        }
        _arena->m_pos = _save;
    }
}

/* Current high-water mark in bytes, including any alignment padding. */
uint64_t rgArenaUsed(Arena* _arena)
{
    if (!rgm_arena_is_live(_arena)) return 0;
    return _arena->m_pos + (_arena->m_backing == RGM_ARENA_BACKING_GROWABLE
        ? rgm_arena_chain_of(_arena)->active->prefix : 0);
}

/* Total reserved bytes (may exceed the create-time request after page round-up). */
uint64_t rgArenaCapacity(Arena* _arena)
{
    if (!rgm_arena_is_live(_arena)) return 0;
    return _arena->m_backing == RGM_ARENA_BACKING_GROWABLE
        ? rgm_arena_chain_of(_arena)->reserved : _arena->m_reserved;
}

uint64_t rgArenaCommitted(Arena* _arena)
{
    if (!rgm_arena_is_live(_arena)) return 0;
    if (_arena->m_backing != RGM_ARENA_BACKING_GROWABLE) return _arena->m_committed;
    rgm_arena_chain* c = rgm_arena_chain_of(_arena);
    rgm_arena_chain_store(_arena, c);
    uint64_t committed = 0;
    for (rgm_arena_block* b = c->first; b; b = b->next) committed += b->committed;
    return committed;
}

int32_t rgArenaIsGrowable(const Arena* _arena)
{
    return rgm_arena_is_live(_arena) && _arena->m_backing == RGM_ARENA_BACKING_GROWABLE;
}

/* Shared shrink core: decommit pages above the high-water mark plus _slackBytes
 * of retained slack. rgArenaShrink is exactly _slackBytes == 0, so its behaviour
 * is byte-for-byte unchanged. */
static void rgm_arena_shrink_keep(Arena* _arena, uint64_t _slackBytes)
{
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
    if (_arena->m_backing == RGM_ARENA_BACKING_GROWABLE)
    {
        if (_slackBytes > UINT64_MAX - rgArenaUsed(_arena)) return;
        rgm_arena_chain* c = rgm_arena_chain_of(_arena);
        rgm_arena_chain_store(_arena, c);
        int pastActive = 0;
        for (rgm_arena_block* b = c->first; b; b = b->next)
        {
            Arena view = rgm_arena_block_view(b);
            if (b == c->active) pastActive = 1;
            const uint64_t available = b->reserved - b->pos;
            const uint64_t slack = pastActive ? (_slackBytes < available ? _slackBytes : available) : 0;
            rgm_arena_shrink_keep(&view, slack);
            b->committed = view.m_committed;
            if (pastActive) _slackBytes -= slack;
        }
        rgm_arena_chain_select(_arena, c, c->active);
        return;
    }
    /* A file view is fully backed by the file; partial decommit does not
     * apply and would corrupt the mapping. Leave it intact. Eager-commit
     * large pages are left intact too (see RGM_ARENA_BACKING_ANON_LARGE). */
    if (_arena->m_backing != RGM_ARENA_BACKING_ANON)
    {
        return;
    }

    uint64_t page = rgm_page_size();
    /* Retain the high-water mark plus the requested slack, page-aligned. The two
     * overflow guards let a caller pass an arbitrarily large slack (up to
     * SIZE_MAX) to mean "keep everything" without wrapping into an over-decommit. */
    uint64_t keep = _arena->m_pos;
    if (_slackBytes > (uint64_t)-1 - keep)
    {
        return;                     /* keep + slack would overflow -> retain all */
    }
    uint64_t requested = keep + _slackBytes;
    uint64_t newCommitted = rgm_align_up(requested, page);
    if (newCommitted < requested)
    {
        return;                     /* align_up wrapped near the top -> retain all */
    }
    if (newCommitted >= _arena->m_committed)
    {
        return; /* nothing above the retained window is committed. */
    }

    uint8_t* decommitBase = _arena->m_base + newCommitted;
    uint64_t decommitLen  = _arena->m_committed - newCommitted;

#if RGM_PLATFORM_WINDOWS
    /* MEM_DECOMMIT returns pages to the reservation pool. Fails on
     * arenas backed by eager-commit huge pages (cannot be partially
     * decommitted); in that case we just leave the commitment as-is. */
    if (!VirtualFree(decommitBase, (SIZE_T)decommitLen, MEM_DECOMMIT))
    {
        return;
    }
#else
    /* madvise(DONTNEED) hints the kernel to discard the physical pages
     * immediately (Linux) or lazily (macOS). mprotect back to PROT_NONE
     * matches the initial reserve state -- any stray access traps
     * instead of silently faulting in zeroed pages. */
    (void)madvise(decommitBase, (uint64_t)decommitLen, MADV_DONTNEED);
    if (mprotect(decommitBase, (uint64_t)decommitLen, PROT_NONE) != 0)
    {
        return;
    }
#endif

    _arena->m_committed = newCommitted;
}

/* Decommit pages above the high-water mark. */
void rgArenaShrink(Arena* _arena)
{
    rgm_arena_shrink_keep(_arena, 0);
}

/* Decommit pages above the high-water mark, retaining _slackBytes of committed
 * slack as hysteresis for oscillating / streaming workloads. */
void rgArenaShrinkKeep(Arena* _arena, uint64_t _slackBytes)
{
    rgm_arena_shrink_keep(_arena, _slackBytes);
}

uint64_t rgArenaDecommitRange(Arena* _arena, uint64_t _beginOffset, uint64_t _endOffset)
{
    if (!rgm_arena_is_live(_arena) || _arena->m_backing != RGM_ARENA_BACKING_ANON
     || _beginOffset >= _endOffset || _endOffset > _arena->m_pos) return 0;
    const uint64_t page = rgm_page_size();
    const uint64_t begin = rgm_align_up(_beginOffset, page);
    const uint64_t end = _endOffset & ~(page - 1u);
    if (begin < _beginOffset || begin >= end || end > _arena->m_committed) return 0;
#if RGM_PLATFORM_WINDOWS
    if (!VirtualFree(_arena->m_base + begin, (SIZE_T)(end - begin), MEM_DECOMMIT)) return 0;
#else
    if (madvise(_arena->m_base + begin, (uint64_t)(end - begin), MADV_DONTNEED) != 0) return 0;
    if (mprotect(_arena->m_base + begin, (uint64_t)(end - begin), PROT_NONE) != 0) return 0;
#endif
    return end - begin;
}

void rgArenaDecommitFront(Arena* _arena, uint64_t _upToOffset)
{
    if (!rgm_arena_is_live(_arena))
    {
        return;
    }
    /* File views are fully backed by the file; partial decommit would corrupt the mapping. */
    if (_arena->m_backing == RGM_ARENA_BACKING_FILE || _arena->m_backing == RGM_ARENA_BACKING_GROWABLE)
    {
        return;
    }

    uint64_t page = rgm_page_size();
    /* Only release pages that are *entirely* below _upToOffset (round the boundary DOWN). */
    uint64_t end  = _upToOffset & ~(page - 1);
    if (end > _arena->m_committed)
    {
        end = _arena->m_committed & ~(page - 1);
    }
    if (end == 0)
    {
        return; /* nothing fully consumed yet */
    }

    /* Releases [m_base, m_base + end). This deliberately leaves a decommitted hole at the front and
     * does NOT maintain the contiguous-commit invariant: after a front-decommit the arena is valid
     * only to keep *reading past* _upToOffset until rgArenaDestroy (which releases the whole
     * reservation regardless of commit state). Intended for streaming filter-compaction, where the
     * source is consumed front-to-back and torn down once done - keeping peak commit ~= one arena. */
#if RGM_PLATFORM_WINDOWS
    /* MEM_DECOMMIT already makes the front pages inaccessible (a decommitted page traps on access). */
    (void)VirtualFree(_arena->m_base, (SIZE_T)end, MEM_DECOMMIT);
#else
    /* madvise(DONTNEED) only discards the physical pages; the mapping stays readable/writable and a stray
     * access would silently refault zeroed pages. mprotect(PROT_NONE) makes the hole actually trap, matching
     * the "valid only past _upToOffset" contract (and mirroring rgArenaShrink's decommit). */
    (void)madvise(_arena->m_base, (uint64_t)end, MADV_DONTNEED);
    (void)mprotect(_arena->m_base, (uint64_t)end, PROT_NONE);
#endif
}
