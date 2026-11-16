/*
 * Imagus Engine -  Memory Management Library.
 * Copyright (c) 2025-2026 Milos Tosic, Rudji Games. All rights reserved.
 * License: https://github.com/RudjiGames/rg_memory/blob/master/LICENSE
 *
 * File-backed (shared-memory) arena + HashMap persistence.
 *
 * Exercises the round trip that makes a HashMap durable: build it in a
 * file-backed arena, rgHashMapSave the top-level index into the file,
 * unmap, then rgArenaOpenShared + rgHashMapOpen at a fresh mapping (very
 * likely a different base address) and confirm every entry still resolves.
 * The node graph is position-independent because all inter-node links are
 * arena-relative offsets; this test is what proves that end to end.
 *
 * The tests write a small scratch file in the current working directory and
 * remove it afterwards.
 */

#include <rg_memory_test_pch.h>

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define RGM_PERSIST_PATH "rg_memory_persist_test.bin"
#define RGM_PERSIST_PATH2 "rg_memory_persist_test2.bin"

/* -------------------------------------------------------------------------
 * Shared (file-backed) arena behaves like a normal arena
 * ------------------------------------------------------------------------- */

void rgMemoryTest_sharedArenaBasicAlloc(void)
{
    remove(RGM_PERSIST_PATH);

    Arena a;
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&a, RGM_PERSIST_PATH, 1 * 1024 * 1024));
    TEST_ASSERT_TRUE(rgArenaIsValid(&a));

    /* Allocations work exactly like the anonymous arena. */
    uint32_t* p = (uint32_t*)rgArenaAlloc(&a, 256 * sizeof(uint32_t));
    TEST_ASSERT_NOT_NULL(p);
    for (uint32_t i = 0; i < 256; ++i) p[i] = i * 3u + 1u;
    for (uint32_t i = 0; i < 256; ++i) TEST_ASSERT_EQUAL_UINT32(i * 3u + 1u, p[i]);

    /* Shrink is a documented no-op on file-backed arenas (must not corrupt). */
    rgArenaShrink(&a);
    TEST_ASSERT_EQUAL_UINT32(0u, p[0] - 1u); /* p still valid after shrink. */

    rgArenaFlush(&a); /* must be safe to call. */
    rgArenaDestroy(&a);
    TEST_ASSERT_FALSE(rgArenaIsValid(&a));

    remove(RGM_PERSIST_PATH);
}

/* -------------------------------------------------------------------------
 * Full HashMap persistence round trip
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapPersistRoundTrip(void)
{
    remove(RGM_PERSIST_PATH);

    const uint32_t N = 4000;

    /* Session 1: build + save + destroy. */
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&a, RGM_PERSIST_PATH, 8 * 1024 * 1024));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));

        for (uint32_t i = 0; i < N; ++i)
        {
            uint64_t* v = rgHashMapPutU64(&m, (uint64_t)i * 1000u + 7u);
            TEST_ASSERT_NOT_NULL(v);
            *v = (uint64_t)i * 3u + 11u;
        }
        /* A handful of string keys too. */
        char buf[32];
        for (int i = 0; i < 64; ++i)
        {
            int n = snprintf(buf, sizeof(buf), "asset/%d.bin", i);
            uint64_t* v = rgHashMapPut(&m, buf, (size_t)n);
            TEST_ASSERT_NOT_NULL(v);
            *v = (uint64_t)(100000 + i);
        }

        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));
        rgArenaFlush(&a);
        rgArenaDestroy(&a);
    }

    /* Session 2: reopen (fresh mapping), verify, append, re-save. */
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaOpenShared(&a, RGM_PERSIST_PATH, 0));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapOpen(&m, &a));

        for (uint32_t i = 0; i < N; ++i)
        {
            uint64_t* v = rgHashMapGetU64(&m, (uint64_t)i * 1000u + 7u);
            TEST_ASSERT_NOT_NULL(v);
            TEST_ASSERT_EQUAL_UINT64((uint64_t)i * 3u + 11u, *v);
        }
        char buf[32];
        for (int i = 0; i < 64; ++i)
        {
            int n = snprintf(buf, sizeof(buf), "asset/%d.bin", i);
            uint64_t* v = rgHashMapGet(&m, buf, (size_t)n);
            TEST_ASSERT_NOT_NULL(v);
            TEST_ASSERT_EQUAL_UINT64((uint64_t)(100000 + i), *v);
        }
        /* A key that was never inserted must still miss. */
        TEST_ASSERT_NULL(rgHashMapGetU64(&m, 0xFFFFFFFFull));

        /* Append a new entry after reopening, then checkpoint again. */
        uint64_t* nv = rgHashMapPutU64(&m, 424242ull);
        TEST_ASSERT_NOT_NULL(nv);
        *nv = 777u;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));
        rgArenaDestroy(&a);
    }

    /* Session 3: read-only reopen sees the appended entry. */
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaOpenShared(&a, RGM_PERSIST_PATH, 1));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapOpen(&m, &a));

        uint64_t* v = rgHashMapGetU64(&m, 424242ull);
        TEST_ASSERT_NOT_NULL(v);
        TEST_ASSERT_EQUAL_UINT64(777u, *v);

        /* An original entry survives across all three sessions. */
        uint64_t* v0 = rgHashMapGetU64(&m, 7u);
        TEST_ASSERT_NOT_NULL(v0);
        TEST_ASSERT_EQUAL_UINT64(11u, *v0);

        /* A read-only view refuses every allocation instead of handing out
         * pointers into read-only pages: a Put of a NEW key fails cleanly
         * and leaves the map (and the high-water mark) untouched. */
        const uint64_t used = rgArenaUsed(&a);
        TEST_ASSERT_NULL(rgArenaAlloc(&a, 16));
        TEST_ASSERT_NULL(rgArenaAllocAligned(&a, 16, 64));
        TEST_ASSERT_NULL(rgArenaAllocFast(&a, 16));
        TEST_ASSERT_NULL(rgHashMapPutU64(&m, 0x5EADBEEFull));
        TEST_ASSERT_NULL(rgHashMapPut(&m, "never-stored", 12));
        TEST_ASSERT_EQUAL_UINT64(used, rgArenaUsed(&a));
        TEST_ASSERT_NULL(rgHashMapGetU64(&m, 0x5EADBEEFull));
        rgArenaClear(&a);   /* even from position 0 */
        TEST_ASSERT_NULL(rgArenaAlloc(&a, 16));

        rgArenaDestroy(&a);
    }

    remove(RGM_PERSIST_PATH);
}

/* -------------------------------------------------------------------------
 * Open rejects an arena that holds no compatible persisted map
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapOpenRejectsGarbage(void)
{
    remove(RGM_PERSIST_PATH2);

    Arena a;
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&a, RGM_PERSIST_PATH2, 64 * 1024));
    /* Nothing was ever saved into this arena -> header magic absent. */
    HashMap m;
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_FORMAT, rgHashMapOpen(&m, &a));
    rgArenaDestroy(&a);

    remove(RGM_PERSIST_PATH2);
}

/* -------------------------------------------------------------------------
 * Arena reuse: a map re-Init'd on a Cleared arena must not let Save trust
 * the previous session's persist header (rgArenaClear keeps committed
 * pages, so the stale header bytes survive at offset 0)
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapArenaReuseAfterClear(void)
{
    remove(RGM_PERSIST_PATH2);

    Arena a;
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&a, RGM_PERSIST_PATH2, 8 * 1024 * 1024));

    /* Session A: build + save a first map, then discard it with Clear. */
    {
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
        for (uint32_t i = 0; i < 512; ++i)
        {
            uint64_t* v = rgHashMapPutU64(&m, 0xA0000000ull + i);
            TEST_ASSERT_NOT_NULL(v);
            *v = i;
        }
        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));
    }

    /* Session B: reuse the arena for a brand-new map. A Save that trusted
     * the stale header would park the index at session A's offset -- inside
     * the region session B's nodes grow into -- and the second Save below
     * would overwrite live nodes. */
    rgArenaClear(&a);
    {
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
        for (uint32_t i = 0; i < 2048; ++i)
        {
            uint64_t* v = rgHashMapPutU64(&m, 0xB0000000ull + i);
            TEST_ASSERT_NOT_NULL(v);
            *v = (uint64_t)i * 7u + 3u;
        }
        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));

        for (uint32_t i = 2048; i < 4096; ++i)
        {
            uint64_t* v = rgHashMapPutU64(&m, 0xB0000000ull + i);
            TEST_ASSERT_NOT_NULL(v);
            *v = (uint64_t)i * 7u + 3u;
        }
        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));

        /* The live map must be intact after the re-save. */
        for (uint32_t i = 0; i < 4096; ++i)
        {
            uint64_t* v = rgHashMapGetU64(&m, 0xB0000000ull + i);
            TEST_ASSERT_NOT_NULL(v);
            TEST_ASSERT_EQUAL_UINT64((uint64_t)i * 7u + 3u, *v);
        }
    }
    rgArenaFlush(&a);
    rgArenaDestroy(&a);

    /* Reopen: only the second map's entries exist, all values correct. */
    {
        Arena a2;
        TEST_ASSERT_EQUAL_INT(0, rgArenaOpenShared(&a2, RGM_PERSIST_PATH2, 0));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapOpen(&m, &a2));
        for (uint32_t i = 0; i < 4096; ++i)
        {
            uint64_t* v = rgHashMapGetU64(&m, 0xB0000000ull + i);
            TEST_ASSERT_NOT_NULL(v);
            TEST_ASSERT_EQUAL_UINT64((uint64_t)i * 7u + 3u, *v);
        }
        TEST_ASSERT_NULL(rgHashMapGetU64(&m, 0xA0000000ull));
        rgArenaDestroy(&a2);
    }

    remove(RGM_PERSIST_PATH2);
}

/* -------------------------------------------------------------------------
 * Open must reject a header whose index offset would wrap the bounds check
 * ------------------------------------------------------------------------- */

void rgMemoryTest_hashMapOpenRejectsCorruptIndexOffset(void)
{
    remove(RGM_PERSIST_PATH2);

    /* Build a valid persisted map first. */
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&a, RGM_PERSIST_PATH2, 1024 * 1024));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapInit(&m, &a));
        uint64_t* v = rgHashMapPutU64(&m, 1234u);
        TEST_ASSERT_NOT_NULL(v);
        *v = 5678u;
        TEST_ASSERT_EQUAL_INT(0, rgHashMapSave(&m));
        rgArenaFlush(&a);
        rgArenaDestroy(&a);
    }

    /* Corrupt the header's m_indexOffset (bytes 24..31: after the 8-byte
     * magic, two 4-byte config fields and the 8-byte high-water mark) with
     * a value that would wrap a naive `offset + indexBytes > cap` check. */
    {
        FILE* f = fopen(RGM_PERSIST_PATH2, "r+b");
        TEST_ASSERT_NOT_NULL(f);
        uint64_t evil = 0xFFFFFFFFFFFFC000ull;
        TEST_ASSERT_EQUAL_INT(0, fseek(f, 24, SEEK_SET));
        TEST_ASSERT_EQUAL_size_t(1, fwrite(&evil, sizeof(evil), 1, f));
        fclose(f);
    }

    /* Open must fail cleanly with a format error, not crash on a wild read. */
    {
        Arena a;
        TEST_ASSERT_EQUAL_INT(0, rgArenaOpenShared(&a, RGM_PERSIST_PATH2, 0));
        HashMap m;
        TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_FORMAT, rgHashMapOpen(&m, &a));
        rgArenaDestroy(&a);
    }

    remove(RGM_PERSIST_PATH2);
}

/* -------------------------------------------------------------------------
 * Shared-arena create edge cases
 * ------------------------------------------------------------------------- */

static int rgm_test_file_exists(const char* _path)
{
    FILE* f = fopen(_path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static void rgm_test_write_marker(const char* _path)
{
    FILE* f = fopen(_path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(4, fwrite("keep", 1, 4, f));
    fclose(f);
}

static void rgm_test_assert_marker(const char* _path)
{
    char  buf[8] = {0};
    FILE* f = fopen(_path, "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(4, fread(buf, 1, sizeof(buf), f));
    fclose(f);
    TEST_ASSERT_EQUAL_INT(0, memcmp(buf, "keep", 4));
}

void rgMemoryTest_sharedCreateOverflowKeepsFile(void)
{
    /* Regression: a size whose page round-up wraps (and, on 32-bit targets, any
     * size beyond SIZE_MAX) must fail BEFORE the create truncates or deletes a
     * pre-existing file at _path. */
    rgm_test_write_marker(RGM_PERSIST_PATH2);
    Arena a;
    memset(&a, 0, sizeof(a));
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_OVERFLOW, rgArenaCreateShared(&a, RGM_PERSIST_PATH2, UINT64_MAX));
    TEST_ASSERT_EQUAL_INT(0, rgArenaIsValid(&a));
    rgm_test_assert_marker(RGM_PERSIST_PATH2);
#if SIZE_MAX < UINT64_MAX
    TEST_ASSERT_TRUE(rgArenaCreateShared(&a, RGM_PERSIST_PATH2, 5ull * 1024 * 1024 * 1024) != RGM_ERROR_OK);
    TEST_ASSERT_EQUAL_INT(0, rgArenaIsValid(&a));
    rgm_test_assert_marker(RGM_PERSIST_PATH2);
#endif
    remove(RGM_PERSIST_PATH2);
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_OVERFLOW, rgArenaCreateSharedTemp(&a, RGM_PERSIST_PATH2, UINT64_MAX));
    TEST_ASSERT_FALSE(rgm_test_file_exists(RGM_PERSIST_PATH2));
}

void rgMemoryTest_sharedTempUnlinkedOnDestroy(void)
{
    /* A temp arena's file is gone once the arena is destroyed (POSIX: right
     * after create; Windows: in rgArenaDestroy after the unmap). Several at
     * once, destroyed out of order, so the by-base registry is exercised. */
    static const char* const paths[3] = {
        "rg_memory_persist_tmp0.bin", "rg_memory_persist_tmp1.bin", "rg_memory_persist_tmp2.bin" };
    Arena a[3];
    for (int i = 0; i < 3; ++i)
    {
        remove(paths[i]);
        TEST_ASSERT_EQUAL_INT(0, rgArenaCreateSharedTemp(&a[i], paths[i], 256 * 1024));
        uint8_t* p = (uint8_t*)rgArenaAlloc(&a[i], 4096);
        TEST_ASSERT_NOT_NULL(p);
        p[0] = (uint8_t)i;
    }
    /* Exclusive create: a second temp at a live temp's path must fail. */
    {
        Arena dup;
        TEST_ASSERT_TRUE(rgArenaCreateSharedTemp(&dup, paths[1], 64 * 1024) != RGM_ERROR_OK);
    }
    const int order[3] = { 1, 0, 2 };
    for (int k = 0; k < 3; ++k)
    {
        const int i = order[k];
        TEST_ASSERT_EQUAL_UINT8((uint8_t)i, ((uint8_t*)a[i].m_base)[0]);
        rgArenaDestroy(&a[i]);
        TEST_ASSERT_FALSE(rgm_test_file_exists(paths[i]));
    }
}

#if defined(_WIN32)
#include <windows.h>
/* Many threads create + destroy temp arenas of the same size, so a freed view address is promptly reused by another
 * thread's new temp. Regression for the destroy path that looked the registry up by base AFTER the unmap: it could
 * take the other thread's fresh entry, leaking both files. Every file must be gone at the end. */
#define RGM_TEMP_MT_THREADS 4
#define RGM_TEMP_MT_ITERS   150
static DWORD WINAPI rgm_test_temp_mt_worker(LPVOID _arg)
{
    const int t = (int)(intptr_t)_arg;
    char      path[64];
    for (int i = 0; i < RGM_TEMP_MT_ITERS; ++i)
    {
        Arena a;
        snprintf(path, sizeof(path), "rg_memory_persist_mt%d_%d.bin", t, i);
        if (rgArenaCreateSharedTemp(&a, path, 64 * 1024) != RGM_ERROR_OK)
        {
            return 1;
        }
        ((uint8_t*)rgArenaAlloc(&a, 16))[0] = 1;
        rgArenaDestroy(&a);
    }
    return 0;
}
void rgMemoryTest_sharedTempMultiThreadUnlink(void)
{
    HANDLE th[RGM_TEMP_MT_THREADS];
    for (int t = 0; t < RGM_TEMP_MT_THREADS; ++t)
    {
        th[t] = CreateThread(NULL, 0, rgm_test_temp_mt_worker, (LPVOID)(intptr_t)t, 0, NULL);
        TEST_ASSERT_NOT_NULL(th[t]);
    }
    WaitForMultipleObjects(RGM_TEMP_MT_THREADS, th, TRUE, INFINITE);
    int failed = 0, leaked = 0;
    for (int t = 0; t < RGM_TEMP_MT_THREADS; ++t)
    {
        DWORD code = 1;
        GetExitCodeThread(th[t], &code);
        failed += code != 0;
        CloseHandle(th[t]);
        for (int i = 0; i < RGM_TEMP_MT_ITERS; ++i)
        {
            char path[64];
            snprintf(path, sizeof(path), "rg_memory_persist_mt%d_%d.bin", t, i);
            if (rgm_test_file_exists(path)) { ++leaked; remove(path); }
        }
    }
    TEST_ASSERT_EQUAL_INT(0, failed);
    TEST_ASSERT_EQUAL_INT(0, leaked);
}

/* Exit-sweep hook in rg_arena.c (Windows only, not in the public header). */
extern void rgm_arena_temp_sweep(void);

/* Destroy a temp arena while the test holds its file open WITHOUT FILE_SHARE_DELETE, so the unlink in
 * rgArenaDestroy is refused and the path is queued for the exit retry. */
static void rgm_test_queue_refused_temp(const char* _path)
{
    Arena a;
    remove(_path);
    TEST_ASSERT_EQUAL_INT(0, rgArenaCreateSharedTemp(&a, _path, 64 * 1024));
    HANDLE h = CreateFileA(_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    TEST_ASSERT_TRUE(h != INVALID_HANDLE_VALUE);
    rgArenaDestroy(&a);
    TEST_ASSERT_TRUE(rgm_test_file_exists(_path));   /* the unlink was refused */
    CloseHandle(h);
}

void rgMemoryTest_sharedTempRefusedUnlinkRetryAndForget(void)
{
    /* 1. A refused unlink is retried by the exit sweep. */
    rgm_test_queue_refused_temp(RGM_PERSIST_PATH2);
    rgm_arena_temp_sweep();
    TEST_ASSERT_FALSE(rgm_test_file_exists(RGM_PERSIST_PATH2));

    /* 2. Regression: the same path then reused for a PERSISTENT arena must be dropped from the retry queue, or the
     *    exit sweep deletes the persistent file. Covers both rgArenaCreateShared and rgArenaOpenShared. */
    rgm_test_queue_refused_temp(RGM_PERSIST_PATH2);
    {
        Arena p;
        TEST_ASSERT_EQUAL_INT(0, rgArenaCreateShared(&p, RGM_PERSIST_PATH2, 64 * 1024));
        ((uint8_t*)rgArenaAlloc(&p, 16))[0] = 0x5A;
        rgArenaFlush(&p);
        rgArenaDestroy(&p);
    }
    rgm_arena_temp_sweep();
    TEST_ASSERT_TRUE(rgm_test_file_exists(RGM_PERSIST_PATH2));
    remove(RGM_PERSIST_PATH2);

    rgm_test_write_marker(RGM_PERSIST_PATH);
    rgm_test_queue_refused_temp(RGM_PERSIST_PATH2);
    TEST_ASSERT_TRUE(MoveFileExA(RGM_PERSIST_PATH, RGM_PERSIST_PATH2, MOVEFILE_REPLACE_EXISTING));
    {
        Arena p;
        TEST_ASSERT_EQUAL_INT(0, rgArenaOpenShared(&p, RGM_PERSIST_PATH2, 1));
        rgArenaDestroy(&p);
    }
    rgm_arena_temp_sweep();
    rgm_test_assert_marker(RGM_PERSIST_PATH2);
    remove(RGM_PERSIST_PATH2);
}
#endif

void rgMemoryTest_vmPathSupportsSparse(void)
{
    TEST_ASSERT_EQUAL_INT(-1, rgVmPathSupportsSparse(NULL));
    TEST_ASSERT_EQUAL_INT(-1, rgVmPathSupportsSparse(""));
    /* A not-yet-existing file in an existing directory resolves its volume. */
    const int32_t r = rgVmPathSupportsSparse("rg_memory_persist_does_not_exist.bin");
    TEST_ASSERT_TRUE(r >= -1 && r <= 1);
#if defined(_WIN32)
    TEST_ASSERT_TRUE(r != -1);
#endif
}

void rgMemoryTest_hashMapSaveNullSafe(void)
{
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_INVALID, rgHashMapSave(NULL));
    TEST_ASSERT_EQUAL_INT(RGM_ERROR_ERR_INVALID, rgHashMapOpen(NULL, NULL));
}

/* -------------------------------------------------------------------------
 * Entry point invoked from rg_memory_test.c
 * ------------------------------------------------------------------------- */

void rgMemoryTest_Persist(void)
{
    RUN_TEST(rgMemoryTest_sharedArenaBasicAlloc);
    RUN_TEST(rgMemoryTest_hashMapPersistRoundTrip);
    RUN_TEST(rgMemoryTest_hashMapOpenRejectsGarbage);
    RUN_TEST(rgMemoryTest_hashMapArenaReuseAfterClear);
    RUN_TEST(rgMemoryTest_hashMapOpenRejectsCorruptIndexOffset);
    RUN_TEST(rgMemoryTest_hashMapSaveNullSafe);
    RUN_TEST(rgMemoryTest_sharedCreateOverflowKeepsFile);
    RUN_TEST(rgMemoryTest_sharedTempUnlinkedOnDestroy);
#if defined(_WIN32)
    RUN_TEST(rgMemoryTest_sharedTempMultiThreadUnlink);
    RUN_TEST(rgMemoryTest_sharedTempRefusedUnlinkRetryAndForget);
#endif
    RUN_TEST(rgMemoryTest_vmPathSupportsSparse);
}
