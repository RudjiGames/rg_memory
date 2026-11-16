/* Pointer-stable growth regression: link the shipped arena/hash implementations. */
#include <rg_memory/include/rg_memory/rg_memory.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static void lifecycle(void)
{
    Arena a = {0}; HashMap map = {0};
    CHECK(!rgArenaIsGrowable(&a) && rgArenaCommitted(&a) == 0);
    CHECK(rgArenaCreateEx(&a, 4096, RGM_ARENA_FLAG_GROWABLE | RGM_ARENA_FLAG_HUGE_PAGES) == RGM_ERROR_OK);
    CHECK(rgArenaIsGrowable(&a) && rgArenaCapacity(&a) == 4096 && rgArenaCommitted(&a) == 0);
    CHECK(rgHashMapInit(&map, &a) == RGM_ERROR_ERR_INVALID);
    CHECK(rgHashMapOpen(&map, &a) == RGM_ERROR_ERR_INVALID);
    CHECK(!map.m_arena && rgArenaUsed(&a) == 0);
    uint8_t* p = (uint8_t*)rgArenaAllocFast(&a, 3500);
    CHECK(p); memset(p, 0xA1, 3500);
    const ArenaSavePoint mark = rgArenaSave(&a);
    uint8_t* q = (uint8_t*)rgArenaAllocAligned(&a, 4097, 256);
    CHECK(q && !((uintptr_t)q & 255u)); memset(q, 0xB2, 4097);
    const ArenaSavePoint second = rgArenaSave(&a);
    uint8_t* big = (uint8_t*)rgArenaAllocAligned(&a, 200003, 4096);
    CHECK(big && !((uintptr_t)big & 4095u)); memset(big, 0xC3, 200003);
    const uint64_t capacity = rgArenaCapacity(&a), committed = rgArenaCommitted(&a);
    CHECK(capacity > 200003 && committed >= rgArenaUsed(&a));
    CHECK(rgArenaUsed(&a) == 3500 + 4097 + 200003);
    CHECK(p[0] == 0xA1 && p[3499] == 0xA1 && q[0] == 0xB2 && q[4096] == 0xB2);

    /* Arithmetic rejection and an OS-impossible reservation both preserve every
     * old pointer, current position, and retained reservation/commit totals. */
    const ArenaSavePoint full = rgArenaSave(&a);
    CHECK(!rgArenaAlloc(&a, UINT64_MAX));
    CHECK(!rgArenaAllocFast(&a, UINT64_MAX));
    CHECK(!rgArenaAllocAligned(&a, 64, 3));
    CHECK(!rgArenaAllocAligned(&a, UINT64_MAX - 7u, 4096));
#if UINTPTR_MAX > UINT32_MAX
    CHECK(!rgArenaAlloc(&a, UINT64_C(1) << 62));
    CHECK(!rgArenaAllocAligned(&a, 8, UINT64_C(1) << 63));
#endif
    CHECK(rgArenaSave(&a) == full && rgArenaCapacity(&a) == capacity && rgArenaCommitted(&a) == committed);
    CHECK(p[3499] == 0xA1 && q[4096] == 0xB2 && big[200002] == 0xC3);
    CHECK(rgArenaCreateEx(&a, UINT64_MAX, RGM_ARENA_FLAG_GROWABLE) == RGM_ERROR_ERR_OVERFLOW);
    CHECK(rgArenaSave(&a) == full && p[0] == 0xA1);

    /* Logical save points cross block boundaries, retain the earlier data and
     * make later blocks available again without expanding the reservation. */
    rgArenaRestore(&a, second);
    CHECK(rgArenaUsed(&a) == second);
    CHECK(rgArenaAllocAligned(&a, 200003, 4096) == big);
    rgArenaRestore(&a, mark);
    CHECK(rgArenaUsed(&a) == 3500 && p[3499] == 0xA1);
    rgArenaShrink(&a);
    CHECK(rgArenaCapacity(&a) == capacity && rgArenaCommitted(&a) == 4096);
    CHECK(rgArenaAllocAligned(&a, 4097, 256) == q);
    CHECK(rgArenaAllocAligned(&a, 200003, 4096) == big);
    memset(q, 0xB2, 4097); memset(big, 0xC3, 200003);
    CHECK(rgArenaDecommitRange(&a, 0, 4096) == 0);
    rgArenaDecommitFront(&a, UINT64_MAX); /* offset APIs must never decommit the active block */
    CHECK(p[0] == 0xA1 && q[0] == 0xB2 && big[0] == 0xC3);

    rgArenaClear(&a);
    CHECK(rgArenaUsed(&a) == 0 && rgArenaCapacity(&a) == capacity);
    for (unsigned pass = 0; pass < 3; ++pass)
    {
        CHECK(rgArenaAllocFast(&a, 3500) == p);
        CHECK(rgArenaAllocAligned(&a, 4097, 256) == q);
        CHECK(rgArenaAllocAligned(&a, 200003, 4096) == big);
        CHECK(rgArenaCapacity(&a) == capacity);
        rgArenaClear(&a);
    }
    rgArenaShrinkKeep(&a, 4096);
    CHECK(rgArenaCommitted(&a) == 4096);
    rgArenaShrink(&a);
    CHECK(rgArenaCommitted(&a) == 0);
    CHECK(rgArenaAllocFast(&a, 3500) == p);
    rgArenaDestroy(&a); rgArenaDestroy(&a);
    CHECK(!rgArenaIsValid(&a) && !rgArenaIsGrowable(&a));
    CHECK(!rgArenaUsed(&a) && !rgArenaCapacity(&a) && !rgArenaCommitted(&a));
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION info;
    CHECK(VirtualQuery(p, &info, sizeof(info)) && info.State == MEM_FREE);
    CHECK(VirtualQuery(q, &info, sizeof(info)) && info.State == MEM_FREE);
    CHECK(VirtualQuery(big, &info, sizeof(info)) && info.State == MEM_FREE);
#endif
}

static void rewind_and_reuse(void)
{
    Arena a = {0};
    CHECK(rgArenaCreateEx(&a, 4096, RGM_ARENA_FLAG_GROWABLE) == RGM_ERROR_OK);
    uint8_t* first = (uint8_t*)rgArenaAllocFast(&a, 17);
    CHECK(first); first[0] = 42;
    uint8_t* q = (uint8_t*)rgArenaAllocAligned(&a, 5000, 64);
    CHECK(q && !((uintptr_t)q & 63u));
    rgArenaPopAligned(&a, 5000, 64);
    CHECK(rgArenaUsed(&a) == 17 && first[0] == 42);
    CHECK(rgArenaAllocFast(&a, 32) == q);
    rgArenaPop(&a, 32); rgArenaPop(&a, 17);
    CHECK(rgArenaUsed(&a) == 0 && rgArenaAllocFast(&a, 17) == first);
    const ArenaSavePoint mark = rgArenaSave(&a);
    CHECK(rgArenaAllocFast(&a, 20000));
    rgArenaRestore(&a, mark);
    /* Reuse skips the small retained block for a large allocation, then a later
     * restore must still locate the right logical position through that gap. */
    CHECK(rgArenaAllocAligned(&a, 19000, 16));
    CHECK(rgArenaUsed(&a) == 19017);
    rgArenaRestore(&a, 10017);
    CHECK(rgArenaUsed(&a) == 10017 && first[0] == 42);
    rgArenaRestore(&a, mark);
    CHECK(rgArenaAllocAligned(&a, 5000, 64) == q);
    rgArenaDestroy(&a);
}

static void mixed_allocations(void)
{
    enum { N = 1000 };
    Arena a = {0}; uint8_t* ptr[N]; uint32_t size[N]; ArenaSavePoint marks[N];
    CHECK(rgArenaCreateEx(&a, 4096, RGM_ARENA_FLAG_GROWABLE | RGM_ARENA_FLAG_TOP_DOWN) == RGM_ERROR_OK);
    for (unsigned i = 0; i < N; ++i)
    {
        size[i] = 1u + (i * 7919u) % 8191u;
        const uint64_t alignment = UINT64_C(1) << (3u + i % 10u);
        marks[i] = rgArenaSave(&a);
        ptr[i] = (uint8_t*)rgArenaAllocAligned(&a, size[i], alignment);
        CHECK(ptr[i] && !((uintptr_t)ptr[i] & (alignment - 1u)));
        memset(ptr[i], (int)(i % 251u), size[i]);
    }
    const uint64_t capacity = rgArenaCapacity(&a);
    for (unsigned i = 0; i < N; ++i)
        for (unsigned j = 0; j < size[i]; ++j) CHECK(ptr[i][j] == i % 251u);
    for (unsigned i = N; i-- > 0;)
    {
        rgArenaRestore(&a, marks[i]);
        CHECK(rgArenaUsed(&a) == marks[i] && rgArenaCapacity(&a) == capacity);
        if (i) CHECK(ptr[i - 1][size[i - 1] - 1] == (i - 1) % 251u);
    }
    CHECK(rgArenaUsed(&a) == 0);
    for (unsigned i = 0; i < N; ++i)
        CHECK(rgArenaAllocAligned(&a, size[i], UINT64_C(1) << (3u + i % 10u)) == ptr[i]);
    CHECK(rgArenaCapacity(&a) == capacity);
    rgArenaDestroy(&a);
}

int main(void)
{
    lifecycle(); rewind_and_reuse(); mixed_allocations();
    printf("Growable arena: %u checks PASS\n", checks);
    return 0;
}
