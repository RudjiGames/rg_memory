/* Run with ThreadSanitizer on POSIX to check concurrent statistics reads. */
#include <rg_memory/include/rg_memory/rg_memory.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
static BloomFilter filter;
#if defined(_WIN32)
static DWORD WINAPI addKeys(LPVOID unused)
#else
static void* addKeys(void* unused)
#endif
{
    (void)unused;
    for (uint64_t i = 0; i < 200000; ++i) rgBloomFilterAddU64(&filter, i);
    return 0;
}

int main(void)
{
    Arena arena = {0};
    uint64_t previous = 0;
    CHECK(rgArenaCreate(&arena, 1u << 20) == RGM_ERROR_OK);
    CHECK(rgBloomFilterCreate(&arena, &filter, 1u << 20, 7) == RGM_ERROR_OK);
    CHECK(rgBloomFilterPopCount(&filter) == 0);
#if defined(_WIN32)
    HANDLE writer = CreateThread(NULL, 0, addKeys, NULL, 0, NULL);
    CHECK(writer != NULL);
#else
    pthread_t writer;
    CHECK(pthread_create(&writer, NULL, addKeys, NULL) == 0);
#endif
    for (unsigned i = 0; i < 1000; ++i)
    {
        const uint64_t count = rgBloomFilterPopCount(&filter);
        CHECK(count >= previous && count <= rgBloomFilterBitCount(&filter));
        previous = count;
    }
#if defined(_WIN32)
    CHECK(WaitForSingleObject(writer, INFINITE) == WAIT_OBJECT_0);
    CHECK(CloseHandle(writer));
#else
    CHECK(pthread_join(writer, NULL) == 0);
#endif
    CHECK(rgBloomFilterPopCount(&filter) >= previous);
    CHECK(rgBloomFilterPopCount(&filter) > 0);
    for (uint64_t i = 0; i < 200000; ++i) CHECK(rgBloomFilterTestU64(&filter, i));
    rgBloomFilterClear(&filter);
    CHECK(rgBloomFilterPopCount(&filter) == 0);
    rgArenaDestroy(&arena);
    puts("Bloom concurrency: PASS");
    return 0;
}
