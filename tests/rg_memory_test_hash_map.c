/*
 * Imagus Engine -  Memory Management Library.
 * Copyright (c) 2025-2026 Milos Tosic, Rudji Games. All rights reserved.
 * License: https://github.com/RudjiGames/rg_memory/blob/master/LICENSE
 */

#include <rg_memory_test_pch.h>

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>   /* remove */

/* -------------------------------------------------------------------------
 * Zero-init / NULL safety
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapZeroInitIsInert(void)
{
    HashMap m;
    memset(&m, 0, sizeof(m));
    TEST_ASSERT_NULL(rgHashMapPut(&m, "k", 1));
    TEST_ASSERT_NULL(rgHashMapGet(&m, "k", 1));
}

void rgMemoryTest_hashMapNullPointerIsSafe(void)
{
    TEST_ASSERT_EQUAL_INT(-1, rgHashMapInit(NULL, NULL));
    TEST_ASSERT_NULL(rgHashMapPut(NULL, "k", 1));
    TEST_ASSERT_NULL(rgHashMapGet(NULL, "k", 1));
}

/* -------------------------------------------------------------------------
 * Init
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapInitBasic(void)
{
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapInitNullArenaFails(void)
{
    HashMap m;
    TEST_ASSERT_EQUAL_INT(-1, rgHashMapInit(&m, NULL));
}

void rgMemoryTest_hashMapInitUninitArenaFails(void)
{
    Arena a;
    memset(&a, 0, sizeof(a));
    HashMap m;
    TEST_ASSERT_EQUAL_INT(-1, rgHashMapInit(&m, &a));
}

void rgMemoryTest_hashMapRejectsOversizedKeyLen(void)
{
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));

    /* Nodes store key length as uint32_t: lengths above UINT32_MAX must be
     * rejected up front, before the key bytes are ever dereferenced. */
    char key = 'x';
    TEST_ASSERT_NULL(rgHashMapPut(&m, &key, (uint64_t)UINT32_MAX + 1ull));
    TEST_ASSERT_NULL(rgHashMapGet(&m, &key, (uint64_t)UINT32_MAX + 1ull));

    rgArenaDestroy(&a);
}

/* -------------------------------------------------------------------------
 * Put / Get
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapPutGetBasic(void)
{
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    uint64_t* p = rgHashMapPut(&m, "hello", 5);
    TEST_ASSERT_NOT_NULL(p);
    *p = 42;
    uint64_t* v = rgHashMapGet(&m, "hello", 5);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(42, *v);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapPutZeroInitsNewValue(void)
{
    /* A freshly inserted entry's value slot starts zeroed; the caller is
     * responsible for writing the real value through the returned pointer. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    uint64_t* p = rgHashMapPut(&m, "fresh", 5);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT64(0, *p);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapGetMissReturnsNull(void)
{
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    TEST_ASSERT_NULL(rgHashMapGet(&m, "missing", 7));

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapPutReturnsStableSlotAndOverwrites(void)
{
    /* Put is an upsert: a second Put with the same key returns a pointer
     * to the SAME existing value slot (left untouched), and writing
     * through it overwrites the value a Get observes. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    uint64_t* p1 = rgHashMapPut(&m, "k", 1);
    TEST_ASSERT_NOT_NULL(p1);
    *p1 = 10;

    uint64_t* p2 = rgHashMapPut(&m, "k", 1);
    TEST_ASSERT_EQUAL_PTR(p1, p2);
    TEST_ASSERT_EQUAL_UINT64(10, *p2); /* existing value untouched by Put */
    *p2 = 20;

    uint64_t* v = rgHashMapGet(&m, "k", 1);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(20, *v);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapDifferentLengthsDontCollide(void)
{
    /* "abc" and "abcd" share a prefix; keys must compare by length too. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    *rgHashMapPut(&m, "abc",  3) = 111;
    *rgHashMapPut(&m, "abcd", 4) = 222;

    uint64_t* v = rgHashMapGet(&m, "abc",  3);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(111, *v);
    v = rgHashMapGet(&m, "abcd", 4);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(222, *v);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapSameLengthDifferentBytesDontCollide(void)
{
    /* "abc" vs "abd": same length, differ in last byte. Both must round-trip. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    *rgHashMapPut(&m, "abc", 3) = 1;
    *rgHashMapPut(&m, "abd", 3) = 2;

    TEST_ASSERT_EQUAL_UINT64(1, *rgHashMapGet(&m, "abc", 3));
    TEST_ASSERT_EQUAL_UINT64(2, *rgHashMapGet(&m, "abd", 3));

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapZeroLengthKey(void)
{
    /* A zero-length key is a valid degenerate case: only one such entry
     * exists, sitting at the root by virtue of hash(""). */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    uint64_t* p = rgHashMapPut(&m, "", 0);
    TEST_ASSERT_NOT_NULL(p);
    *p = 99;
    uint64_t* v = rgHashMapGet(&m, "", 0);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(99, *v);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapGetProbesMembership(void)
{
    /* Get returns a non-NULL pointer for a present key and NULL for an
     * absent one, so it doubles as a membership probe. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    *rgHashMapPut(&m, "k", 1) = 7;

    TEST_ASSERT_NOT_NULL(rgHashMapGet(&m, "k", 1));
    TEST_ASSERT_NULL(rgHashMapGet(&m, "x", 1));

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapManyKeys(void)
{
    /* Insert many distinct keys; spot-check a handful round-trip. Drives
     * trie depth past the first few levels so child[] indexing is real. */
    Arena a;
    rgArenaCreate(&a, 1 * 1024 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    const int N = 1000;
    for (int i = 0; i < N; ++i)
    {
        char key[16];
        int len = 0;
        int n = i;
        do { key[len++] = (char)('0' + (n % 10)); n /= 10; } while (n != 0);
        uint64_t* p = rgHashMapPut(&m, key, (size_t)len);
        TEST_ASSERT_NOT_NULL(p);
        *p = (uint64_t)i;
    }
    /* Pull a few back. */
    for (int i = 0; i < N; i += 137)
    {
        char key[16];
        int len = 0;
        int n = i;
        do { key[len++] = (char)('0' + (n % 10)); n /= 10; } while (n != 0);
        uint64_t* v = rgHashMapGet(&m, key, (size_t)len);
        TEST_ASSERT_NOT_NULL(v);
        TEST_ASSERT_EQUAL_UINT64((uint64_t)i, *v);
    }

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapPointerValueRoundTrip(void)
{
    /* Demonstrate the (uint64_t)(uintptr_t) cast pattern documented in
     * the header -- the trie's value slot doubles as a pointer holder. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    int target = 12345;
    *rgHashMapPut(&m, "ptr", 3) = (uint64_t)(uintptr_t)&target;

    uint64_t* v = rgHashMapGet(&m, "ptr", 3);
    TEST_ASSERT_NOT_NULL(v);
    int* recovered = (int*)(uintptr_t)*v;
    TEST_ASSERT_EQUAL_PTR(&target, recovered);
    TEST_ASSERT_EQUAL_INT(12345, *recovered);

    rgArenaDestroy(&a);
}

/* -------------------------------------------------------------------------
 * U64-specialised API
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapU64Basic(void)
{
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    uint64_t* p = rgHashMapPutU64(&m, 42);
    TEST_ASSERT_NOT_NULL(p);
    *p = 100;
    p = rgHashMapPutU64(&m, 99);
    TEST_ASSERT_NOT_NULL(p);
    *p = 200;

    uint64_t* v = rgHashMapGetU64(&m, 42);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(100, *v);
    v = rgHashMapGetU64(&m, 99);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(200, *v);

    /* Miss returns NULL. */
    TEST_ASSERT_NULL(rgHashMapGetU64(&m, 7));

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapU64InteropsWithGeneric(void)
{
    /* A key put via U64 must be visible via generic Get and vice-versa --
     * the U64 path stores the key as 8 bytes interpreted as a uint64,
     * which is exactly what the generic byte path produces. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    *rgHashMapPutU64(&m, 12345) = 67890;

    uint64_t key64 = 12345;
    uint64_t* v = rgHashMapGet(&m, &key64, sizeof(key64));
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(67890, *v);

    /* Reverse direction. */
    key64 = 9999;
    *rgHashMapPut(&m, &key64, sizeof(key64)) = 11111;
    v = rgHashMapGetU64(&m, 9999);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQUAL_UINT64(11111, *v);

    rgArenaDestroy(&a);
}

/* -------------------------------------------------------------------------
 * ForEach iteration
 * ------------------------------------------------------------------------- */

typedef struct foreach_ctx
{
    int      count;
    uint64_t key_xor;
    uint64_t value_sum;
    int      stop_at;
} foreach_ctx;

static int foreach_collect(const void* key, uint64_t keyLen, uint64_t value, void* ud)
{
    foreach_ctx* c = (foreach_ctx*)ud;
    TEST_ASSERT_EQUAL_size_t(8, keyLen);
    uint64_t k = 0;
    /* keyLen == 8 in this test; copy out the raw bytes. */
    const uint8_t* p = (const uint8_t*)key;
    for (size_t i = 0; i < 8; ++i) k |= (uint64_t)p[i] << (i * 8);
    c->key_xor   ^= k;
    c->value_sum += value;
    c->count++;
    if (c->stop_at > 0 && c->count >= c->stop_at) return 1;
    return 0;
}

void rgMemoryTest_hashMapForEachVisitsEveryEntry(void)
{
    Arena a;
    rgArenaCreate(&a, 1 * 1024 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    const int N = 200;
    uint64_t expected_xor = 0;
    uint64_t expected_sum = 0;
    for (int i = 0; i < N; ++i)
    {
        *rgHashMapPutU64(&m, (uint64_t)i) = (uint64_t)(i * 7 + 13);
        expected_xor ^= (uint64_t)i;
        expected_sum += (uint64_t)(i * 7 + 13);
    }

    foreach_ctx c = {0, 0, 0, 0};
    uint64_t visited = rgHashMapForEach(&m, foreach_collect, &c);

    TEST_ASSERT_EQUAL_UINT64((uint64_t)N, visited);
    TEST_ASSERT_EQUAL_INT(N, c.count);
    TEST_ASSERT_EQUAL_UINT64(expected_xor, c.key_xor);
    TEST_ASSERT_EQUAL_UINT64(expected_sum, c.value_sum);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapForEachEarlyStop(void)
{
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    for (int i = 0; i < 50; ++i) *rgHashMapPutU64(&m, (uint64_t)i) = (uint64_t)i;

    foreach_ctx c = {0, 0, 0, 10};
    uint64_t visited = rgHashMapForEach(&m, foreach_collect, &c);

    TEST_ASSERT_EQUAL_UINT64(10, visited);
    TEST_ASSERT_EQUAL_INT(10, c.count);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapForEachEmpty(void)
{
    Arena a;
    rgArenaCreate(&a, 4 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    foreach_ctx c = {0, 0, 0, 0};
    TEST_ASSERT_EQUAL_UINT64(0, rgHashMapForEach(&m, foreach_collect, &c));
    TEST_ASSERT_EQUAL_INT(0, c.count);

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapForEachNullCallbackIsSafe(void)
{
    Arena a;
    rgArenaCreate(&a, 4 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);
    *rgHashMapPutU64(&m, 1) = 2;
    TEST_ASSERT_EQUAL_UINT64(0, rgHashMapForEach(&m, NULL, NULL));
    rgArenaDestroy(&a);
}

/* -------------------------------------------------------------------------
 * Bulk uint64 API
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapPutGetBatchU64Basic(void)
{
    Arena a;
    rgArenaCreate(&a, 1 * 1024 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    const uint32_t N = 100;
    uint64_t keys[100], vals[100];
    for (uint32_t i = 0; i < N; ++i) { keys[i] = i * 7u + 3u; vals[i] = i * 11u + 17u; }

    TEST_ASSERT_EQUAL_INT(0, rgHashMapPutBatchU64(&m, keys, vals, N));

    uint64_t out[100];
    int      found[100];
    int32_t  hits = rgHashMapGetBatchU64(&m, keys, out, found, N);
    TEST_ASSERT_EQUAL_INT((int32_t)N, hits);
    for (uint32_t i = 0; i < N; ++i)
    {
        TEST_ASSERT_EQUAL_INT(1, found[i]);
        TEST_ASSERT_EQUAL_UINT64(vals[i], out[i]);
    }

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapGetBatchU64HandlesMisses(void)
{
    /* Half of the queried keys are inserted; the other half must miss
     * cleanly without touching out values. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    for (uint32_t i = 0; i < 50; ++i) *rgHashMapPutU64(&m, i) = i * 2u;

    uint64_t keys[100], out[100];
    int      found[100];
    for (uint32_t i = 0; i < 100; ++i) { keys[i] = i; out[i] = 0xdeadbeefu; }

    int32_t hits = rgHashMapGetBatchU64(&m, keys, out, found, 100);
    TEST_ASSERT_EQUAL_INT(50, hits);

    for (uint32_t i = 0; i < 50; ++i)
    {
        TEST_ASSERT_EQUAL_INT(1, found[i]);
        TEST_ASSERT_EQUAL_UINT64(i * 2u, out[i]);
    }
    for (uint32_t i = 50; i < 100; ++i)
    {
        TEST_ASSERT_EQUAL_INT(0, found[i]);
        TEST_ASSERT_EQUAL_UINT64(0xdeadbeefu, out[i]); /* untouched on miss */
    }

    rgArenaDestroy(&a);
}

void rgMemoryTest_hashMapGetBatchU64NullOutFound(void)
{
    /* outFound is optional. With it NULL, the function still returns
     * the correct hit count and writes outValues on hits. */
    Arena a;
    rgArenaCreate(&a, 64 * 1024);
    HashMap m;
    rgHashMapInit(&m, &a);

    for (uint32_t i = 0; i < 20; ++i) *rgHashMapPutU64(&m, i) = i + 100u;

    uint64_t keys[20], out[20];
    for (uint32_t i = 0; i < 20; ++i) { keys[i] = i; out[i] = 0; }

    int32_t hits = rgHashMapGetBatchU64(&m, keys, out, NULL, 20);
    TEST_ASSERT_EQUAL_INT(20, hits);
    for (uint32_t i = 0; i < 20; ++i) TEST_ASSERT_EQUAL_UINT64(i + 100u, out[i]);

    rgArenaDestroy(&a);
}

/* -------------------------------------------------------------------------
 * Init failure / persistence hardening regressions
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapInitFailureLeavesMapUnchanged(void)
{
    /* A fresh arena that cannot fit the 64-byte sentinel line: Init must
     * report -3 and, as documented, leave *_map untouched (it used to bind
     * m_arena before the sentinel allocation failed). */
    Arena a;
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreate(&a, 64 * 1024));
    const uint64_t reserved  = a.m_reserved;
    const uint64_t committed = a.m_committed;
    a.m_reserved  = 32;
    a.m_committed = 0;

    HashMap m;
    memset(&m, 0, sizeof(m));
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_NO_MEMORY, rgHashMapInit(&m, &a));
    TEST_ASSERT_NULL(m.m_arena);
    TEST_ASSERT_NULL(rgHashMapPut(&m, "k", 1));

    a.m_reserved  = reserved;
    a.m_committed = committed;
    rgArenaDestroy(&a);
}

/* Persist header layout (rg_hash_map.c): magic u64 @0, version u32 @8,
 * topBits u32 @12, highWater u64 @16, indexOffset u64 @24. */
static uint64_t rgm_test_map_hdr_u64(const Arena* _a, uint32_t _at)
{
    uint64_t v;
    memcpy(&v, _a->m_base + _at, sizeof(v));
    return v;
}

void rgMemoryTest_hashMapSaveIgnoresIndexPastHighWater(void)
{
    /* A header whose index offset lies past the allocated region (inside the
     * reservation) must not be reused: the 16 KiB index copy would land in
     * uncommitted pages or where the next Puts' nodes go. Save must allocate
     * a fresh region below the new high-water mark instead. */
    Arena a;
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreate(&a, 1024 * 1024));
    HashMap m;
    TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
    for (uint64_t i = 0; i < 100; ++i) *rgHashMapPutU64(&m, i) = i * 3u;
    TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));

    uint64_t bogus = (rgArenaUsed(&a) + 4096u + 63u) & ~(uint64_t)63u;
    TEST_ASSERT_TRUE(bogus + RG_HASH_TOP_SIZE * 4u < rgArenaCapacity(&a));
    memcpy(a.m_base + 24, &bogus, sizeof(bogus));

    TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));
    uint64_t idx = rgm_test_map_hdr_u64(&a, 24);
    uint64_t hw  = rgm_test_map_hdr_u64(&a, 16);
    TEST_ASSERT_TRUE(idx != bogus);
    TEST_ASSERT_TRUE(idx + RG_HASH_TOP_SIZE * 4u <= hw);
    TEST_ASSERT_EQUAL_UINT64(rgArenaUsed(&a), hw);

    HashMap m2;
    TEST_ASSERT_EQUAL_INT(0, rgHashMapOpen(&m2, &a));
    for (uint64_t i = 0; i < 100; ++i)
    {
        uint64_t* v = rgHashMapGetU64(&m2, i);
        TEST_ASSERT_NOT_NULL(v);
        TEST_ASSERT_EQUAL_UINT64(i * 3u, *v);
    }
    rgArenaDestroy(&a);
}

/* Build a saved one-entry map with a zeroed scratch block below the index,
 * then point an unused persisted root slot at _fakeOff (computed by the
 * callback from the scratch / index offsets). An all-zero 40-byte region is
 * a structurally "valid" keyLen-0 leaf, so only the placement rules decide. */
static int32_t rgm_test_map_open_with_fake_root(int _mode)
{
    Arena a;
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreate(&a, 1024 * 1024));
    HashMap m;
    TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
    *rgHashMapPut(&m, "key", 3) = 7u;
    uint8_t* scratch = (uint8_t*)rgArenaAllocAligned(&a, 256, 64);
    TEST_ASSERT_NOT_NULL(scratch);
    memset(scratch, 0, 256);
    TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));

    uint64_t  idxOff = rgm_test_map_hdr_u64(&a, 24);
    uint32_t* index  = (uint32_t*)(a.m_base + idxOff);
    uint32_t  root   = RG_HASH_TOP_SIZE - 1u;   /* pick a slot that is empty and far from the fake node */
    while (index[root] != 0) --root;

    uint32_t fakeOff;
    if (_mode == 0)
    {
        /* Genuine placement control: a 64-aligned zero leaf in the scratch block. */
        fakeOff = (uint32_t)(scratch - a.m_base);
    }
    else if (_mode == 1)
    {
        /* 8- but not 64-aligned: a later child-slot / value write into it
         * could land on a neighbouring node's m_keyLen. */
        fakeOff = (uint32_t)(scratch - a.m_base) + 8u;
    }
    else
    {
        /* Inside the persisted index region (a cache-line-aligned all-zero
         * run of 10 slots from slot ~64): the next Save would overwrite the
         * node. Aligned, so only the overlap rule can reject it. */
        uint32_t s = 64u + (uint32_t)(((64u - (idxOff & 63u)) & 63u) / 4u);
        for (uint32_t j = 0; j < 10; ++j) TEST_ASSERT_EQUAL_UINT32(0, index[s + j]);
        TEST_ASSERT_TRUE(root > s + 10);
        fakeOff = (uint32_t)idxOff + s * 4u;
    }
    index[root] = fakeOff;

    HashMap m2;
    memset(&m2, 0, sizeof(m2));
    int32_t rc = rgHashMapOpen(&m2, &a);
    rgArenaDestroy(&a);
    return rc;
}

void rgMemoryTest_hashMapOpenRejectsMisplacedNodes(void)
{
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_OK,         rgm_test_map_open_with_fake_root(0));
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_FORMAT, rgm_test_map_open_with_fake_root(1));
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_FORMAT, rgm_test_map_open_with_fake_root(2));
}

void rgMemoryTest_hashMapReadOnlyArenaRejectsWrites(void)
{
    /* A map opened over a READ-ONLY view: Get works, but every API that
     * would write into the mapping must fail cleanly instead of faulting --
     * Save (header + index copy), Put/PutU64 of an EXISTING key (the caller
     * writes through the returned pointer), and PutBatchU64. */
    const char* path = "rg_memory_hashmap_ro_test.bin";
    remove(path);
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&a, path, 1024 * 1024));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
        *rgHashMapPutU64(&m, 42) = 4242;
        *rgHashMapPut(&m, "name", 4) = 77;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));
        rgArenaFlush(&a);
        rgArenaDestroy(&a);
    }
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaOpenShared(&a, path, 1));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapOpen(&m, &a));

        uint64_t* v = rgHashMapGetU64(&m, 42);
        TEST_ASSERT_NOT_NULL(v);
        if (v) TEST_ASSERT_EQUAL_UINT64(4242, *v);
        v = rgHashMapGet(&m, "name", 4);
        TEST_ASSERT_NOT_NULL(v);
        if (v) TEST_ASSERT_EQUAL_UINT64(77, *v);

        TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_INVALID, rgHashMapSave(&m));
        TEST_ASSERT_NULL(rgHashMapPutU64(&m, 42));        /* existing */
        TEST_ASSERT_NULL(rgHashMapPut(&m, "name", 4));    /* existing */
        TEST_ASSERT_NULL(rgHashMapPutU64(&m, 43));        /* new      */
        uint64_t k = 42, val = 1;
        TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_INVALID, rgHashMapPutBatchU64(&m, &k, &val, 1));

        /* Nothing changed. */
        v = rgHashMapGetU64(&m, 42);
        TEST_ASSERT_NOT_NULL(v);
        if (v) TEST_ASSERT_EQUAL_UINT64(4242, *v);
        TEST_ASSERT_NULL(rgHashMapGetU64(&m, 43));
        rgArenaDestroy(&a);
    }
    remove(path);
}

/* -------------------------------------------------------------------------
 * Entry point invoked from rg_memory_test.c
 * ------------------------------------------------------------------------- */

void rgMemoryTest_HashMap(void)
{
    RUN_TEST(rgMemoryTest_hashMapInitFailureLeavesMapUnchanged);
    RUN_TEST(rgMemoryTest_hashMapSaveIgnoresIndexPastHighWater);
    RUN_TEST(rgMemoryTest_hashMapOpenRejectsMisplacedNodes);
    RUN_TEST(rgMemoryTest_hashMapReadOnlyArenaRejectsWrites);

    RUN_TEST(rgMemoryTest_hashMapZeroInitIsInert);
    RUN_TEST(rgMemoryTest_hashMapNullPointerIsSafe);

    RUN_TEST(rgMemoryTest_hashMapInitBasic);
    RUN_TEST(rgMemoryTest_hashMapInitNullArenaFails);
    RUN_TEST(rgMemoryTest_hashMapInitUninitArenaFails);
    RUN_TEST(rgMemoryTest_hashMapRejectsOversizedKeyLen);

    RUN_TEST(rgMemoryTest_hashMapPutGetBasic);
    RUN_TEST(rgMemoryTest_hashMapPutZeroInitsNewValue);
    RUN_TEST(rgMemoryTest_hashMapGetMissReturnsNull);
    RUN_TEST(rgMemoryTest_hashMapPutReturnsStableSlotAndOverwrites);
    RUN_TEST(rgMemoryTest_hashMapDifferentLengthsDontCollide);
    RUN_TEST(rgMemoryTest_hashMapSameLengthDifferentBytesDontCollide);
    RUN_TEST(rgMemoryTest_hashMapZeroLengthKey);
    RUN_TEST(rgMemoryTest_hashMapGetProbesMembership);
    RUN_TEST(rgMemoryTest_hashMapManyKeys);
    RUN_TEST(rgMemoryTest_hashMapPointerValueRoundTrip);

    RUN_TEST(rgMemoryTest_hashMapU64Basic);
    RUN_TEST(rgMemoryTest_hashMapU64InteropsWithGeneric);

    RUN_TEST(rgMemoryTest_hashMapForEachVisitsEveryEntry);
    RUN_TEST(rgMemoryTest_hashMapForEachEarlyStop);
    RUN_TEST(rgMemoryTest_hashMapForEachEmpty);
    RUN_TEST(rgMemoryTest_hashMapForEachNullCallbackIsSafe);

    RUN_TEST(rgMemoryTest_hashMapPutGetBatchU64Basic);
    RUN_TEST(rgMemoryTest_hashMapGetBatchU64HandlesMisses);
    RUN_TEST(rgMemoryTest_hashMapGetBatchU64NullOutFound);
}
