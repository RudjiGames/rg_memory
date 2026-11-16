/* Arena timings for the calls the rest of the code base makes: default and aligned bump allocation inside committed
   pages, first-use commit growth, growable block chains, and scratch Save / Restore.
   Prints "name,ns_per_op,checksum"; checksums must match between two builds before timings are compared. */
#include "../include/rg_memory/rg_memory.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static double frequency;
static double now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart / frequency; }
static int compareDouble(const void* a, const void* b) { const double x = *(const double*)a, y = *(const double*)b; return (x > y) - (x < y); }
static volatile uint64_t sink;

#define SAMPLES 9
#define REPORT(name, ops, sum) do { qsort(samples, SAMPLES, sizeof(double), compareDouble); sink += (sum); \
    printf("%s,%.3f,%llu\n", name, samples[SAMPLES / 2] * 1e9 / (double)(ops), (unsigned long long)(sum)); } while (0)

int main(void)
{
    DWORD_PTR processMask = 0, systemMask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask) && processMask)
        SetThreadAffinityMask(GetCurrentThread(), processMask & (~processMask + 1));
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); frequency = (double)f.QuadPart;
    double samples[SAMPLES];
    uint64_t sum = 0;

    {   /* steady state: every page already committed, the arena is cleared and refilled */
        enum { kOps = 4000000 };
        Arena a = {0};
        if (rgArenaCreate(&a, 512u << 20) != 0) return 2;
        for (unsigned i = 0; i < kOps; ++i) *(uint64_t*)rgArenaAllocAligned(&a, 24 + (i & 31), 64) = i;   /* commit + touch */
        for (unsigned s = 0; s < SAMPLES; ++s) {
            rgArenaClear(&a); sum = 0; const double start = now();
            for (unsigned i = 0; i < kOps; ++i) { uint64_t* p = (uint64_t*)rgArenaAlloc(&a, 24 + (i & 31)); *p = i; sum += (uintptr_t)p & 0xffff; }
            samples[s] = now() - start;
        }
        REPORT("alloc_default_24_55", kOps, sum);
        for (unsigned s = 0; s < SAMPLES; ++s) {
            rgArenaClear(&a); sum = 0; const double start = now();
            for (unsigned i = 0; i < kOps; ++i) { uint64_t* p = (uint64_t*)rgArenaAllocFast(&a, 24 + (i & 31)); *p = i; sum += (uintptr_t)p & 0xffff; }
            samples[s] = now() - start;
        }
        REPORT("alloc_inline_24_55", kOps, sum);
        for (unsigned s = 0; s < SAMPLES; ++s) {
            rgArenaClear(&a); sum = 0; const double start = now();
            for (unsigned i = 0; i < kOps; ++i) { uint64_t* p = (uint64_t*)rgArenaAllocAligned(&a, 24 + (i & 31), 64); *p = i; sum += (uintptr_t)p & 0xffff; }
            samples[s] = now() - start;
        }
        REPORT("alloc_aligned64_24_55", kOps, sum);
        for (unsigned s = 0; s < SAMPLES; ++s) {
            rgArenaClear(&a); sum = 0; const double start = now();
            for (unsigned i = 0; i < kOps; ++i) {
                const ArenaSavePoint mark = rgArenaSave(&a);
                uint64_t* p = (uint64_t*)rgArenaAlloc(&a, 256); *p = i; sum += rgArenaUsed(&a);
                rgArenaRestore(&a, mark);
            }
            samples[s] = now() - start;
        }
        REPORT("scratch_save_alloc_restore", kOps, sum);
        rgArenaDestroy(&a);
    }
    {   /* first use: reserve, then grow the commitment while allocating (pages are not touched) */
        enum { kChunks = 65536 };   /* 4 KiB each = 256 MiB */
        for (unsigned s = 0; s < SAMPLES; ++s) {
            Arena a = {0}; sum = 0; const double start = now();
            if (rgArenaCreate(&a, 1ull << 30) != 0) return 2;
            for (unsigned i = 0; i < kChunks; ++i) sum += (uintptr_t)rgArenaAlloc(&a, 4096) != 0;
            sum += rgArenaCommitted(&a);
            rgArenaDestroy(&a);
            samples[s] = now() - start;
        }
        REPORT("create_grow_256MiB_destroy", kChunks, sum);
        for (unsigned s = 0; s < SAMPLES; ++s) {
            Arena a = {0}; sum = 0; const double start = now();
            if (rgArenaCreateEx(&a, 65536, RGM_ARENA_FLAG_GROWABLE) != 0) return 2;
            for (unsigned i = 0; i < kChunks; ++i) sum += (uintptr_t)rgArenaAlloc(&a, 4096) != 0;
            sum += rgArenaUsed(&a);
            rgArenaDestroy(&a);
            samples[s] = now() - start;
        }
        REPORT("growable_grow_256MiB_destroy", kChunks, sum);
    }
    {   /* growable chain reused after Clear, and scratch scopes that end in an earlier block */
        enum { kOps = 1000000 };
        Arena a = {0};
        if (rgArenaCreateEx(&a, 65536, RGM_ARENA_FLAG_GROWABLE) != 0) return 2;
        for (unsigned i = 0; i < kOps; ++i) *(uint64_t*)rgArenaAlloc(&a, 200) = i;
        for (unsigned s = 0; s < SAMPLES; ++s) {
            rgArenaClear(&a); sum = 0; const double start = now();
            for (unsigned i = 0; i < kOps; ++i) { uint64_t* p = (uint64_t*)rgArenaAlloc(&a, 200); *p = i; sum += (uintptr_t)p & 0xff; }
            samples[s] = now() - start;
        }
        REPORT("growable_refill_200", kOps, sum);
        for (unsigned s = 0; s < SAMPLES; ++s) {
            sum = 0; const double start = now();
            for (unsigned i = 0; i < kOps; ++i) {
                const ArenaSavePoint mark = rgArenaSave(&a);
                uint64_t* p = (uint64_t*)rgArenaAlloc(&a, 256); *p = i; sum += rgArenaUsed(&a) & 0xfff;
                rgArenaRestore(&a, mark);
            }
            samples[s] = now() - start;
        }
        REPORT("growable_scratch_save_alloc_restore", kOps, sum);
        rgArenaDestroy(&a);
    }
    return 0;
}
