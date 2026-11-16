/* Standalone: link with rg_arena.c and rg_hash_map.c. */
#include <rg_memory/include/rg_memory/rg_memory.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Always-on check: several conditions below carry the side effect under test
 * (Create, Alloc, ...), so they must not vanish under NDEBUG like assert(). */
#define CHECK(_cond) do { if (!(_cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #_cond); exit(1); } } while (0)

int main(int argc, char** argv)
{
    Arena arena = {0};
    CHECK(argc == 2);
    CHECK(rgArenaCreate(&arena, 1024 * 1024) == RGM_ERROR_OK);
    if (!strcmp(argv[1], "alignment"))
    {
        CHECK(rgArenaAlloc(&arena, 8));
        ArenaSavePoint save = rgArenaSave(&arena);
        void* expected = rgArenaAlloc(&arena, 8);
        rgArenaRestore(&arena, save);
        void* actual = rgArenaAllocAligned(&arena, 8, 0);
        CHECK(actual == expected);
        CHECK(((uintptr_t)actual & 15) == 0);
        // Explicit alignments below the default still use the documented 8-byte floor.
        rgArenaRestore(&arena, save);
        actual = rgArenaAllocAligned(&arena, 8, 1);
        CHECK((uint8_t*)actual == arena.m_base + 8);
        CHECK(rgArenaAllocAligned(&arena, 8, 64));
        save = rgArenaSave(&arena);
        CHECK(!rgArenaAllocAligned(&arena, 8, 3));
        CHECK(!rgArenaAlloc(&arena, UINT64_MAX));
        CHECK(rgArenaSave(&arena) == save);
    }
    else if (!strcmp(argv[1], "topdown"))
    {
        Arena high = {0};
        CHECK(rgArenaCreateEx(&high, 16ull << 20, RGM_ARENA_FLAG_TOP_DOWN) == RGM_ERROR_OK);
        CHECK(high.m_committed == 0);
        uint8_t* p = (uint8_t*)rgArenaAllocAligned(&high, 131072, 64);
        CHECK(p && ((uintptr_t)p & 63u) == 0);
        memset(p, 0x5a, 65536);
        rgArenaRestore(&high, 65536); rgArenaShrinkKeep(&high, 0);
        CHECK(p[0] == 0x5a && p[65535] == 0x5a);
        uint8_t* next = (uint8_t*)rgArenaAlloc(&high, 65536);
        CHECK(next == p + 65536); memset(next, 0xa5, 65536);
        CHECK(p[0] == 0x5a && next[65535] == 0xa5);
        rgArenaDestroy(&high); rgArenaDestroy(&high);
    }
    else if (!strcmp(argv[1], "fileoverflow"))
    {
        const char* path = "rg_memory_overflow_regression.bin";
        const uint64_t sizes[] = { (uint64_t)INT64_MAX, (uint64_t)INT64_MAX + 1u, UINT64_MAX - 65535u };
        for (unsigned temp = 0; temp < 2; ++temp)
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
        {
            Arena mapped = {0};
            char marker[8] = {0};
            FILE* f = fopen(path, "wb");
            CHECK(f); CHECK(fwrite("keep", 1, 4, f) == 4); CHECK(fclose(f) == 0);
            const int32_t rc = temp ? rgArenaCreateSharedTemp(&mapped, path, sizes[i])
                                    : rgArenaCreateShared(&mapped, path, sizes[i]);
            CHECK(rc != RGM_ERROR_OK && !rgArenaIsValid(&mapped));
            f = fopen(path, "rb");
            CHECK(f); CHECK(fread(marker, 1, sizeof(marker), f) == 4); CHECK(fclose(f) == 0);
            CHECK(!memcmp(marker, "keep", 4));
            CHECK(rc == RGM_ERROR_ERR_OVERFLOW);
            CHECK(remove(path) == 0);
        }
        /* A normal shared arena still persists its data and reopens read-only. */
        Arena mapped = {0};
        CHECK(rgArenaCreateShared(&mapped, path, 4096) == RGM_ERROR_OK);
        char* p = (char*)rgArenaAlloc(&mapped, 4);
        CHECK(p); memcpy(p, "kept", 4); rgArenaFlush(&mapped); rgArenaDestroy(&mapped);
        CHECK(rgArenaOpenShared(&mapped, path, 1) == RGM_ERROR_OK);
        CHECK(!memcmp(mapped.m_base, "kept", 4));
        rgArenaDestroy(&mapped); CHECK(remove(path) == 0);
    }
    else if (!strcmp(argv[1], "mapownership"))
    {
        const uint64_t prefixSizes[] = {1, 16, 64, 128};
        for (unsigned c = 0; c < sizeof(prefixSizes) / sizeof(prefixSizes[0]); ++c)
        {
            HashMap map = {0};
            rgArenaClear(&arena);
            uint8_t* prefix = (uint8_t*)rgArenaAlloc(&arena, prefixSizes[c]);
            CHECK(prefix); memset(prefix, 0xA5, (size_t)prefixSizes[c]);
            CHECK(rgHashMapInit(&map, &arena) == RGM_ERROR_OK);
            uint64_t* value = rgHashMapPutU64(&map, 42);
            CHECK(value); *value = 123;
            const ArenaSavePoint before = rgArenaSave(&arena);
            const int32_t result = rgHashMapSave(&map);
            for (uint64_t i = 0; i < prefixSizes[c]; ++i) CHECK(prefix[i] == 0xA5);
            CHECK(result == RGM_ERROR_ERR_INVALID);
            CHECK(rgArenaSave(&arena) == before);
            value = rgHashMapGetU64(&map, 42);
            CHECK(value && *value == 123);
        }
        /* A second map sharing the owner's arena must not replace its saved index. */
        HashMap owner = {0}, borrower = {0}, reopened = {0};
        rgArenaClear(&arena);
        CHECK(rgHashMapInit(&owner, &arena) == RGM_ERROR_OK);
        uint64_t* value = rgHashMapPutU64(&owner, 1);
        CHECK(value); *value = 11;
        CHECK(rgHashMapSave(&owner) == RGM_ERROR_OK);
        const ArenaSavePoint saved = rgArenaSave(&arena);
        CHECK(rgHashMapInit(&borrower, &arena) == RGM_ERROR_OK);
        value = rgHashMapPutU64(&borrower, 2);
        CHECK(value); *value = 22;
        CHECK(rgHashMapSave(&borrower) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashMapOpen(&reopened, &arena) == RGM_ERROR_OK);
        CHECK(rgArenaSave(&arena) == saved);
        value = rgHashMapGetU64(&reopened, 1);
        CHECK(value && *value == 11);
        CHECK(!rgHashMapGetU64(&reopened, 2));
        /* Opening a persisted map retains the right to update its checkpoint. */
        value = rgHashMapPutU64(&reopened, 3);
        CHECK(value); *value = 33;
        CHECK(rgHashMapSave(&reopened) == RGM_ERROR_OK);
        CHECK(rgHashMapOpen(&owner, &arena) == RGM_ERROR_OK);
        value = rgHashMapGetU64(&owner, 3);
        CHECK(value && *value == 33);
    }
    else if (!strcmp(argv[1], "mapfile"))
    {
        const char* path = "rg_memory_map_regression.bin";
        Arena mapped = {0};
        HashMap map = {0};
        CHECK(rgArenaCreateShared(&mapped, path, 1024 * 1024) == RGM_ERROR_OK);
        CHECK(rgHashMapInit(&map, &mapped) == RGM_ERROR_OK);
        uint64_t* value = rgHashMapPutU64(&map, 42);
        CHECK(value); *value = 4242;
        CHECK(rgHashMapSave(&map) == RGM_ERROR_OK);
        rgArenaFlush(&mapped); rgArenaDestroy(&mapped);

        /* Init on an existing file does not grant ownership of its header. */
        CHECK(rgArenaOpenShared(&mapped, path, 0) == RGM_ERROR_OK);
        CHECK(rgHashMapInit(&map, &mapped) == RGM_ERROR_OK);
        CHECK(rgHashMapSave(&map) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashMapOpen(&map, &mapped) == RGM_ERROR_OK);
        value = rgHashMapGetU64(&map, 42);
        CHECK(value && *value == 4242);
        value = rgHashMapPutU64(&map, 43);
        CHECK(value); *value = 4343;
        CHECK(rgHashMapSave(&map) == RGM_ERROR_OK);
        rgArenaFlush(&mapped); rgArenaDestroy(&mapped);

        CHECK(rgArenaOpenShared(&mapped, path, 1) == RGM_ERROR_OK);
        CHECK(rgHashMapOpen(&map, &mapped) == RGM_ERROR_OK);
        value = rgHashMapGetU64(&map, 42);
        CHECK(value && *value == 4242);
        value = rgHashMapGetU64(&map, 43);
        CHECK(value && *value == 4343);
        CHECK(rgHashMapSave(&map) == RGM_ERROR_ERR_INVALID);
        rgArenaDestroy(&mapped); CHECK(remove(path) == 0);
    }
    else if (!strcmp(argv[1], "retain"))
    {
        CHECK(rgArenaAlloc(&arena, 65536));
        const uint64_t committed = arena.m_committed;
        rgArenaClear(&arena);
        rgArenaShrinkKeep(&arena, UINT64_MAX);
        CHECK(arena.m_committed == committed);
        CHECK(rgArenaUsed(&arena) == 0);
        rgArenaShrinkKeep(&arena, UINT64_MAX - 1);
        CHECK(arena.m_committed == committed);
    }
    else
    {
        CHECK(!strcmp(argv[1], "lifecycle"));
        uint8_t* data = (uint8_t*)rgArenaAlloc(&arena, 100);
        CHECK(data); memset(data, 0xA5, 100);
        ArenaSavePoint save = rgArenaSave(&arena);
        CHECK(rgArenaAlloc(&arena, 200000));
        rgArenaRestore(&arena, save);
        rgArenaShrinkKeep(&arena, 4096);
        CHECK(arena.m_committed >= 4196 && arena.m_committed < 200000);
        for (unsigned i = 0; i < 100; ++i) CHECK(data[i] == 0xA5);
        rgArenaShrink(&arena);
        CHECK(arena.m_committed >= 100);
        CHECK(rgArenaAlloc(&arena, 200000)); // recommit after shrinking
        rgArenaClear(&arena); rgArenaShrink(&arena);
        CHECK(arena.m_committed == 0);
        CHECK(rgArenaAlloc(&arena, 8));
    }
    rgArenaDestroy(&arena);
    CHECK(!rgArenaIsValid(&arena));
    puts("PASS");
    return 0;
}
