/* Arena checks against a model. Standalone: link with rg_arena.c.

   (no argument)  Random allocate / pop / save / restore / shrink / clear sequences on fixed and growable arenas next to
                  a list of the live allocations: alignment, no overlap, contents kept, Used / Save / Restore arithmetic,
                  clean failure. The fingerprint folds in WHERE each allocation landed relative to the earlier ones
                  (which earlier address it reuses, the used-byte count after it), so it is the same on every run and
                  changes if a rewind ever selects a different block or position than before.
   commitlimit    Runs the process under a job commit cap and checks that an arena can use the whole budget: the
                  geometric commit step must fall back to the pages actually needed when the step is refused. */
#include "../include/rg_memory/rg_memory.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long long checks, failures;
static uint64_t fingerprint = 1469598103934665603ull;
#define CHECK(c) do { ++checks; if (!(c)) { if (failures < 20) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
static void digest(uint64_t v) { fingerprint = (fingerprint ^ v) * 1099511628211ull; }
static uint64_t state = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return (uint32_t)(state >> 20); }

typedef struct Live { uint8_t* p; uint64_t size, usedBefore, usedAfter; uint8_t seed; } Live;

static uint64_t stride(const Live* l) { return l->size > 4096 ? 509 : 1; }
static void fill(Live* l)
{
    for (uint64_t i = 0; i < l->size; i += stride(l)) l->p[i] = (uint8_t)(l->seed + i);
    l->p[l->size - 1] = (uint8_t)(l->seed ^ 0x5a);
}
static int intact(const Live* l)
{
    for (uint64_t i = 0; i + 1 < l->size; i += stride(l)) if (l->p[i] != (uint8_t)(l->seed + i)) return 0;
    return l->p[l->size - 1] == (uint8_t)(l->seed ^ 0x5a);
}

enum { kMaxLive = 512, kMaxSeen = 4096 };
static Live     live[kMaxLive];
static uint8_t* seen[kMaxSeen];   /* every address handed out in this round, in order */

static void model(int growable, unsigned rounds)
{
    for (unsigned round = 0; round < rounds; ++round) {
        Arena a; memset(&a, 0, sizeof(a));
        const uint64_t initial = (uint64_t)(1 + rnd() % 64) * 4096u * (growable ? 1u : 16u);
        CHECK(rgArenaCreateEx(&a, initial, (growable ? RGM_ARENA_FLAG_GROWABLE : 0) | ((rnd() & 1) ? RGM_ARENA_FLAG_TOP_DOWN : 0)) == RGM_ERROR_OK);
        CHECK(rgArenaIsGrowable(&a) == growable && rgArenaUsed(&a) == 0);
        unsigned n = 0, nseen = 0, nsaves = 0;
        uint64_t saves[16];
        for (unsigned op = 0; op < 400; ++op) {
            const unsigned what = rnd() % 100;
            const uint64_t used = rgArenaUsed(&a);
            CHECK(n == 0 || used >= live[n - 1].usedAfter);
            CHECK(rgArenaCommitted(&a) <= rgArenaCapacity(&a));
            if (what < 62 && n < kMaxLive) {
                static const uint64_t aligns[] = {0, 1, 8, 16, 32, 64, 256, 4096, 65536, 3, 24};
                const uint64_t align = aligns[rnd() % 11];
                const unsigned big = rnd() % 40;
                const uint64_t size = big == 0 ? 1 + rnd() % (growable ? 3000000u : 200000u) : big < 4 ? 1 + rnd() % 20000u : 1 + rnd() % 300;
                const int aligned = (rnd() & 1) || align != 0;
                const int inlined = !aligned && (rnd() & 1);
                uint8_t* p = (uint8_t*)(aligned ? rgArenaAllocAligned(&a, size, align) : inlined ? rgArenaAllocFast(&a, size) : rgArenaAlloc(&a, size));
                const uint64_t effective = !aligned || align == 0 ? 16 : align < 8 ? 8 : align;
                if (aligned && (align == 3 || align == 24)) { CHECK(p == 0 && rgArenaUsed(&a) == used); continue; }   /* not a power of two */
                if (!p) {
                    /* A fixed arena refuses only what cannot fit; a growable one never refuses these sizes. */
                    const uint64_t pad = (0 - ((uintptr_t)a.m_base + a.m_pos)) & (effective - 1);
                    CHECK(!growable && a.m_pos + pad + size > a.m_reserved && rgArenaUsed(&a) == used);
                    digest(0xdead);
                    continue;
                }
                Live* l = &live[n];
                l->p = p; l->size = size; l->usedBefore = used; l->usedAfter = rgArenaUsed(&a); l->seed = (uint8_t)rnd();
                CHECK(((uintptr_t)p & (effective - 1)) == 0);
                CHECK(l->usedAfter >= used + size);
                if (!growable) CHECK(l->usedAfter == (uint64_t)(p - a.m_base) + size);
                for (unsigned i = 0; i < n; ++i) CHECK(p + size <= live[i].p || live[i].p + live[i].size <= p);
                fill(l); ++n;
                unsigned first = nseen;
                for (unsigned i = 0; i < nseen; ++i) if (seen[i] == p) { first = i; break; }
                if (nseen < kMaxSeen) seen[nseen++] = p;
                digest(first); digest(l->usedAfter);
            } else if (what < 70 && n > 0 && used == live[n - 1].usedAfter) {   /* pop exactly the latest allocation */
                const Live* l = &live[n - 1];
                CHECK(intact(l));
                if (rnd() & 1) rgArenaPop(&a, l->size); else rgArenaPopAligned(&a, l->size, 1);
                CHECK(rgArenaUsed(&a) == l->usedAfter - l->size && rgArenaUsed(&a) >= l->usedBefore);
                --n;
                while (nsaves && saves[nsaves - 1] > rgArenaUsed(&a)) --nsaves;
            } else if (what < 78 && nsaves < 16) {
                saves[nsaves] = rgArenaSave(&a);
                CHECK(saves[nsaves] == used);
                ++nsaves;
            } else if (what < 86 && nsaves > 0) {
                const unsigned pick = rnd() % nsaves;
                const uint64_t save = saves[pick];
                nsaves = pick + (rnd() & 1);
                for (unsigned i = 0; i < n; ++i) CHECK(intact(&live[i]));
                rgArenaRestore(&a, save);
                CHECK(rgArenaUsed(&a) == save && rgArenaSave(&a) == save);
                while (n && live[n - 1].usedAfter > save) --n;
                for (unsigned i = 0; i < n; ++i) CHECK(intact(&live[i]));
                digest(save);
            } else if (what < 92) {
                const uint64_t before = rgArenaCommitted(&a);
                if (rnd() & 1) rgArenaShrink(&a); else rgArenaShrinkKeep(&a, (rnd() & 3) ? rnd() % 300000u : UINT64_MAX - rnd() % 3);
                CHECK(rgArenaCommitted(&a) <= before && rgArenaUsed(&a) == used);
                for (unsigned i = 0; i < n; ++i) CHECK(intact(&live[i]));
            } else if (what < 94) {
                for (unsigned i = 0; i < n; ++i) CHECK(intact(&live[i]));
                rgArenaClear(&a); n = 0; nsaves = 0;
                CHECK(rgArenaUsed(&a) == 0);
            } else {
                /* Refused requests change nothing: the invalid save point, zero and wrapping sizes, a save point
                   that is ahead of the position. */
                rgArenaRestore(&a, RGM_ARENA_INVALID_SAVE_POINT);
                rgArenaRestore(&a, used + 1 + rnd() % 100000);
                CHECK(rgArenaAlloc(&a, 0) == 0 && rgArenaAllocAligned(&a, 0, 64) == 0 && rgArenaAllocFast(&a, 0) == 0);
                CHECK(rgArenaAlloc(&a, UINT64_MAX - rnd() % 64) == 0);
                CHECK(rgArenaAllocAligned(&a, UINT64_MAX - rnd() % 5000, 4096) == 0);
                CHECK(rgArenaUsed(&a) == used);
                for (unsigned i = 0; i < n; ++i) CHECK(intact(&live[i]));
            }
        }
        for (unsigned i = 0; i < n; ++i) CHECK(intact(&live[i]));
        rgArenaDestroy(&a);
        CHECK(!rgArenaIsValid(&a) && rgArenaUsed(&a) == 0 && rgArenaAlloc(&a, 8) == 0);
        rgArenaDestroy(&a);
    }
}

/* Scratch scopes on a growable arena, the cases the in-block rewind has to get right. */
static void scratch(void)
{
    Arena a; memset(&a, 0, sizeof(a));
    CHECK(rgArenaCreateEx(&a, 4096, RGM_ARENA_FLAG_GROWABLE) == RGM_ERROR_OK);
    uint8_t* first = (uint8_t*)rgArenaAlloc(&a, 4000);              /* block 0: 96 bytes left */
    CHECK(first != 0);
    const ArenaSavePoint boundary = rgArenaSave(&a);                /* == the start of whatever block comes next */
    uint8_t* second = (uint8_t*)rgArenaAlloc(&a, 1000);             /* opens block 1 */
    CHECK(second != 0 && (second < first || second >= first + 4096));
    const ArenaSavePoint inside = rgArenaSave(&a);
    CHECK(inside == boundary + 1000);
    uint8_t* third = (uint8_t*)rgArenaAlloc(&a, 500);
    CHECK(third == second + 1008);                                  /* 16-byte aligned, same block */
    /* Strictly inside the active block: a plain rewind, and the next allocation reuses the address. */
    rgArenaRestore(&a, inside);
    CHECK(rgArenaUsed(&a) == inside && rgArenaAlloc(&a, 500) == third);
    rgArenaRestore(&a, inside + 8);
    CHECK(rgArenaUsed(&a) == inside + 8 && rgArenaAlloc(&a, 16) == third);
    /* Exactly at the start of the active block: the earlier block that ends there becomes current again, so a
       request that fits its tail is served from it and a larger one goes back to the retained block. */
    rgArenaRestore(&a, boundary);
    CHECK(rgArenaUsed(&a) == boundary);
    uint8_t* tail = (uint8_t*)rgArenaAlloc(&a, 64);
    CHECK(tail == first + 4000);
    CHECK(rgArenaAlloc(&a, 1000) == second && rgArenaUsed(&a) == boundary + 64 + 1000);
    /* A save point ahead of the position is refused in both directions of the comparison. */
    const uint64_t used = rgArenaUsed(&a);
    rgArenaRestore(&a, used + 1);
    rgArenaRestore(&a, UINT64_MAX - 1);
    CHECK(rgArenaUsed(&a) == used);
    /* Rewinding across several blocks, then nested scopes that stay in one block. */
    const ArenaSavePoint low = rgArenaSave(&a);
    for (unsigned i = 0; i < 2000; ++i) CHECK(rgArenaAlloc(&a, 3000) != 0);
    const uint64_t capacity = rgArenaCapacity(&a);
    for (unsigned depth = 0; depth < 200; ++depth) {
        const ArenaSavePoint outer = rgArenaSave(&a);
        uint8_t* p = (uint8_t*)rgArenaAlloc(&a, 100);
        const ArenaSavePoint inner = rgArenaSave(&a);
        uint8_t* q = (uint8_t*)rgArenaAlloc(&a, 100);
        CHECK(p && q);
        rgArenaRestore(&a, inner);
        CHECK(rgArenaAlloc(&a, 100) == q);
        rgArenaRestore(&a, outer);
        CHECK(rgArenaUsed(&a) == outer && rgArenaAlloc(&a, 100) == p);
    }
    rgArenaRestore(&a, low);
    CHECK(rgArenaUsed(&a) == low && rgArenaCapacity(&a) == capacity);
    CHECK(rgArenaAlloc(&a, 8) == second + 1008);
    rgArenaDestroy(&a);
}

static int commitLimit(void)
{
#if defined(__SANITIZE_ADDRESS__)
    /* AddressSanitizer commits shadow memory behind every access; with the budget spent on purpose it aborts. */
    printf("Arena commit limit: SKIPPED (AddressSanitizer build)\n");
    return 0;
#else
    const uint64_t budget = (uint64_t)160 << 20;
    PROCESS_MEMORY_COUNTERS counters; counters.cb = sizeof(counters);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info; memset(&info, 0, sizeof(info));
    HANDLE job = CreateJobObjectA(0, 0);
    if (!job || !K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) { printf("Arena commit limit: SKIPPED (no job object)\n"); return 0; }
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    info.ProcessMemoryLimit = counters.PagefileUsage + (SIZE_T)budget;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) || !AssignProcessToJobObject(job, GetCurrentProcess())) {
        printf("Arena commit limit: SKIPPED (cannot join a job: %lu)\n", GetLastError());
        return 0;
    }
    /* Nothing below may allocate from the heap until the arenas are gone: the budget is spent on purpose. */
    Arena a; memset(&a, 0, sizeof(a));
    Arena g; memset(&g, 0, sizeof(g));
    if (rgArenaCreate(&a, 1ull << 30) != RGM_ERROR_OK) return 1;
    uint64_t megabytes = 0, pages = 0;
    uint8_t* firstByte = (uint8_t*)rgArenaAlloc(&a, 1u << 20);
    uint8_t* lastByte = firstByte;
    if (firstByte) { megabytes = 1; firstByte[0] = 0x11; }
    for (uint8_t* p; (p = (uint8_t*)rgArenaAlloc(&a, 1u << 20)) != 0; ++megabytes) lastByte = p + (1u << 20) - 1;
    const uint64_t usedAtRefusal = rgArenaUsed(&a);
    for (uint8_t* p; (p = (uint8_t*)rgArenaAlloc(&a, 4096)) != 0; ++pages) lastByte = p + 4095;
    if (lastByte) *lastByte = 0x22;
    const uint64_t used = rgArenaUsed(&a), committed = rgArenaCommitted(&a);
    const int refusedCleanly = rgArenaAlloc(&a, 4096) == 0 && rgArenaUsed(&a) == used && rgArenaCommitted(&a) == committed;
    const int kept = firstByte && firstByte[0] == 0x11 && *lastByte == 0x22;
    /* Give half back: the released commit is usable again, by this arena and by a growable one. */
    rgArenaRestore(&a, used / 2);
    rgArenaShrink(&a);
    const uint64_t afterShrink = rgArenaCommitted(&a);
    uint64_t growableBytes = 0;
    if (rgArenaCreateEx(&g, 65536, RGM_ARENA_FLAG_GROWABLE) == RGM_ERROR_OK)
        while (growableBytes < ((uint64_t)64 << 20) && rgArenaAlloc(&g, 65536)) growableBytes += 65536;
    rgArenaDestroy(&g);
    rgArenaDestroy(&a);

    CHECK(megabytes << 20 == usedAtRefusal);
    CHECK(usedAtRefusal >= budget - ((uint64_t)8 << 20));      /* was 128 MB of a 160 MB budget: the 64 MB step was all or nothing */
    CHECK(usedAtRefusal <= budget);
    CHECK(used <= budget && committed <= budget && committed >= used);
    CHECK(refusedCleanly && kept);
    CHECK(afterShrink < committed && afterShrink >= used / 2);
    CHECK(growableBytes == ((uint64_t)64 << 20));
    printf("Arena commit limit: %llu MB of a %llu MB budget in 1 MB steps, %llu more 4 KiB pages; %s\n", (unsigned long long)megabytes,
           (unsigned long long)(budget >> 20), (unsigned long long)pages, failures ? "FAIL" : "PASS");
    return failures != 0;
#endif
}

int main(int argc, char** argv)
{
    if (argc > 1 && !strcmp(argv[1], "commitlimit")) return commitLimit();
    model(0, 1200);
    model(1, 1200);
    scratch();
    printf("Arena checks: %llu checks, %llu failures; fingerprint=%016llx\n", checks, failures, (unsigned long long)fingerprint);
    return failures != 0;
}
