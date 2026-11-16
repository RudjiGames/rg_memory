/* Standalone bit-for-bit checks and insertion benchmarks. See BLOOM_CHECKS.md. */
#include <rg_memory/include/rg_memory/rg_memory.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long long checks;
static uint64_t fingerprint = 14695981039346656037ull;
#define CHECK(c) do { ++checks; if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static uint64_t random64(uint64_t* state)
{
    uint64_t x = *state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *state = x;
    return x * 2685821657736338717ull;
}

static uint64_t checksum(const void* data, size_t size)
{
    const unsigned char* p = (const unsigned char*)data;
    uint64_t hash = 14695981039346656037ull;
    while (size--) { hash ^= *p++; hash *= 1099511628211ull; }
    return hash;
}

/* Independent scalar oracle: calculate each position from its index. */
static void reference(uint64_t* words, uint64_t blockMask, uint32_t k,
                      uint64_t h1, uint64_t h2)
{
    uint64_t* block = words + (h1 & blockMask) * 8;
    uint32_t start = (uint32_t)(h2 & 511u);
    uint32_t delta = (uint32_t)((h2 >> 32) & 511u) | 1u;
    for (uint32_t i = 0; i < k; ++i)
    {
        uint32_t bit = (start + i * delta) % 512u;
        block[bit / 64u] |= 1ull << (bit % 64u);
    }
}

static void checkHashes(void)
{
    __declspec(align(64)) uint64_t atomic[32], unsync[32], expected[32];
    BloomFilter a = {0}, b = {0};
    uint64_t state = 0x13579bdf2468acefull;
    for (uint32_t k = 1; k <= 512; ++k)
    {
        CHECK(rgBloomFilterCreateFromMemory(atomic, sizeof(atomic), &a, 2048, k) == 0);
        CHECK(rgBloomFilterCreateFromMemory(unsync, sizeof(unsync), &b, 2048, k) == 0);
        /* Every start / odd stride for the common counts and the full block;
         * random samples cover every other supported count. */
        uint32_t cases = (k <= 16 || k == 512) ? 512u * 256u : 128u;
        for (uint32_t n = 0; n < cases; ++n)
        {
            uint64_t h1 = random64(&state);
            uint64_t h2 = random64(&state);
            if (cases > 128)
                h2 = (h2 & ~0x1ff000001ffull) | (n & 511u)
                   | ((uint64_t)((n / 512u) * 2u + 1u) << 32);
            /* Partial blocks exercise preservation of old bits. Periodic
             * zero blocks expose any missing or extra bits independently. */
            for (unsigned w = 0; w < 32; ++w)
                expected[w] = (n & 1u) ? random64(&state) : 0;
            memcpy(atomic, expected, sizeof(atomic));
            memcpy(unsync, expected, sizeof(unsync));
            reference(expected, 3, k, h1, h2);
            rgBloomFilterAddH(&a, h1, h2);
            rgBloomFilterAddHUnsync(&b, h1, h2);
            CHECK(memcmp(atomic, expected, sizeof(atomic)) == 0);
            CHECK(memcmp(unsync, expected, sizeof(unsync)) == 0);
            CHECK(rgBloomFilterTestH(&a, h1, h2));
            CHECK(rgBloomFilterTestH(&b, h1, h2));
            if ((n & 255u) == 0)
            {
                rgBloomFilterAddH(&a, h1, h2);
                rgBloomFilterAddHUnsync(&b, h1, h2);
                CHECK(memcmp(atomic, expected, sizeof(atomic)) == 0);
                CHECK(memcmp(unsync, expected, sizeof(unsync)) == 0);
            }
        }
        fingerprint ^= checksum(expected, sizeof(expected));
    }
}

static void checkKeysAndBounds(void)
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    unsigned char* pages = (unsigned char*)VirtualAlloc(NULL, (SIZE_T)info.dwPageSize * 2,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD oldProtection;
    CHECK(pages != NULL);
    CHECK(VirtualProtect(pages + info.dwPageSize, info.dwPageSize, PAGE_NOACCESS, &oldProtection));
    uint64_t* edge = (uint64_t*)(pages + info.dwPageSize - 64);
    __declspec(align(64)) uint64_t atomic[8];
    unsigned char keys[97];
    uint64_t state = 0x123456789abcdefull;
    BloomFilter a = {0}, b = {0}, inert = {0};
    for (unsigned i = 0; i < sizeof(keys); ++i) keys[i] = (unsigned char)random64(&state);
    for (uint32_t k = 1; k <= 512; ++k)
    {
        CHECK(rgBloomFilterCreateFromMemory(atomic, sizeof(atomic), &a, 512, k) == 0);
        CHECK(rgBloomFilterCreateFromMemory(edge, 64, &b, 512, k) == 0);
        for (unsigned len = 0; len < sizeof(keys); ++len)
        {
            rgBloomFilterClear(&a); rgBloomFilterClear(&b);
            /* Exercise unaligned keys immediately before the guarded bit array. */
            unsigned char* key = pages + info.dwPageSize - 64 - len;
            memcpy(key, keys, len);
            rgBloomFilterAdd(&a, key, len);
            rgBloomFilterAddUnsync(&b, key, len);
            CHECK(memcmp(atomic, edge, 64) == 0);
            CHECK(rgBloomFilterTest(&b, key, len));
            uint64_t value = random64(&state);
            rgBloomFilterAddU64(&a, value);
            rgBloomFilterAddU64Unsync(&b, value);
            CHECK(memcmp(atomic, edge, 64) == 0);
            CHECK(rgBloomFilterTestU64(&b, value));
            CHECK(rgBloomFilterPopCount(&a) == rgBloomFilterPopCount(&b));
        }
        rgBloomFilterClear(&a); rgBloomFilterClear(&b);
        rgBloomFilterAdd(&a, NULL, 0); rgBloomFilterAddUnsync(&b, NULL, 0);
        CHECK(memcmp(atomic, edge, 64) == 0);
        fingerprint ^= checksum(edge, 64);
        uint64_t hash = checksum(edge, 64);
        rgBloomFilterAddUnsync(&b, NULL, 1);
        CHECK(checksum(edge, 64) == hash);
    }
    rgBloomFilterAddHUnsync(NULL, 0, 0); rgBloomFilterAddHUnsync(&inert, 0, 0);
    rgBloomFilterAddU64Unsync(NULL, 0); rgBloomFilterAddU64Unsync(&inert, 0);
    rgBloomFilterAddUnsync(NULL, NULL, 0); rgBloomFilterAddUnsync(&inert, NULL, 0);
    CHECK(!rgBloomFilterTestH(&inert, 0, 0));
    CHECK(VirtualFree(pages, 0, MEM_RELEASE));
}

typedef struct Writer
{
    BloomFilter* filter;
    uint64_t seed;
    unsigned failed;
} Writer;

enum { WRITER_KEYS = 10000 };
static DWORD WINAPI writeKeys(void* arg)
{
    Writer* writer = (Writer*)arg;
    uint64_t state = writer->seed;
    for (unsigned i = 0; i < WRITER_KEYS; ++i)
    {
        uint64_t h1 = random64(&state), h2 = random64(&state);
        rgBloomFilterAddH(writer->filter, h1, h2);
        /* Concurrent Adds are monotone: this writer must always see its
         * completed insert, even while other writers share the same words. */
        if (!rgBloomFilterTestH(writer->filter, h1, h2)) ++writer->failed;
    }
    return 0;
}

static void checkConcurrent(void)
{
    static const unsigned counts[] = {1, 7, 8, 9, 64, 512};
    __declspec(align(64)) uint64_t actual[2048], expected[2048];
    for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]); ++c)
    {
        BloomFilter filter = {0};
        HANDLE threads[4];
        Writer writers[4];
        CHECK(rgBloomFilterCreateFromMemory(actual, sizeof(actual), &filter,
            sizeof(actual) * 8, counts[c]) == 0);
        memset(expected, 0, sizeof(expected));
        for (unsigned t = 0; t < 4; ++t)
        {
            writers[t].filter = &filter;
            writers[t].seed = 0x123456789abcdefull + t;
            writers[t].failed = 0;
            threads[t] = CreateThread(NULL, 0, writeKeys, &writers[t], 0, NULL);
            CHECK(threads[t] != NULL);
        }
        CHECK(WaitForMultipleObjects(4, threads, TRUE, INFINITE) == WAIT_OBJECT_0);
        for (unsigned t = 0; t < 4; ++t)
        {
            CHECK(writers[t].failed == 0);
            CHECK(CloseHandle(threads[t]));
            uint64_t state = writers[t].seed;
            for (unsigned i = 0; i < WRITER_KEYS; ++i)
            {
                uint64_t h1 = random64(&state), h2 = random64(&state);
                reference(expected, filter.m_blockMask, counts[c], h1, h2);
            }
        }
        CHECK(memcmp(actual, expected, sizeof(actual)) == 0);
        fingerprint ^= checksum(actual, sizeof(actual));
    }
}

enum { BENCH_KEYS = 16384, BENCH_REPEATS = 8, BENCH_SAMPLES = 7 };
typedef struct Key { uint64_t h1, h2; unsigned char bytes[24]; } Key;
static Key benchKeys[BENCH_KEYS];

static double seconds(void)
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceFrequency(&frequency); QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)frequency.QuadPart;
}

static void benchInsert(BloomFilter* filter, unsigned api, int unsync)
{
    if (api == 0)
        for (unsigned i = 0; i < BENCH_KEYS; ++i)
        {
            if (unsync) rgBloomFilterAddHUnsync(filter, benchKeys[i].h1, benchKeys[i].h2);
            else rgBloomFilterAddH(filter, benchKeys[i].h1, benchKeys[i].h2);
        }
    else if (api == 1)
        for (unsigned i = 0; i < BENCH_KEYS; ++i)
        {
            if (unsync) rgBloomFilterAddU64Unsync(filter, benchKeys[i].h1);
            else rgBloomFilterAddU64(filter, benchKeys[i].h1);
        }
    else
        for (unsigned i = 0; i < BENCH_KEYS; ++i)
        {
            if (unsync) rgBloomFilterAddUnsync(filter, benchKeys[i].bytes, sizeof(benchKeys[i].bytes));
            else rgBloomFilterAdd(filter, benchKeys[i].bytes, sizeof(benchKeys[i].bytes));
        }
}

static void benchmark(void)
{
    static const unsigned counts[] = {1, 4, 7, 8, 9, 16, 32, 64, 512};
    static const unsigned sizes[] = {4096, 1u << 20, 16u << 20};
    static const char* names[] = {"H", "U64", "bytes24"};
    DWORD_PTR processMask, systemMask;
    CHECK(GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask));
    CHECK(SetThreadAffinityMask(GetCurrentThread(), processMask & (~processMask + 1)) != 0);
    uint64_t state = 0x123456789abcdefull;
    for (unsigned i = 0; i < BENCH_KEYS; ++i)
    {
        benchKeys[i].h1 = random64(&state); benchKeys[i].h2 = random64(&state);
        for (unsigned j = 0; j < sizeof(benchKeys[i].bytes); ++j)
            benchKeys[i].bytes[j] = (unsigned char)random64(&state);
    }
    Arena arena = {0};
    CHECK(rgArenaCreate(&arena, 32u << 20) == 0);
    puts("api,unsync,bytes,k,ns_per_insert,checksum");
    for (unsigned api = 0; api < 3; ++api)
    for (unsigned unsync = 0; unsync <= 1; ++unsync)
    for (unsigned size = 0; size < sizeof(sizes) / sizeof(sizes[0]); ++size)
    for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]); ++c)
    {
        BloomFilter filter = {0};
        double samples[BENCH_SAMPLES];
        rgArenaClear(&arena);
        CHECK(rgBloomFilterCreate(&arena, &filter, (uint64_t)sizes[size] * 8, counts[c]) == 0);
        /* Warm committed pages and code. Each timed pass then starts empty. */
        benchInsert(&filter, api, (int)unsync);
        for (unsigned sample = 0; sample < BENCH_SAMPLES; ++sample)
        {
            double elapsed = 0;
            for (unsigned repeat = 0; repeat < BENCH_REPEATS; ++repeat)
            {
                rgBloomFilterClear(&filter);
                double begin = seconds();
                benchInsert(&filter, api, (int)unsync);
                elapsed += seconds() - begin;
            }
            samples[sample] = elapsed * 1e9 / (BENCH_KEYS * BENCH_REPEATS);
        }
        for (unsigned i = 1; i < BENCH_SAMPLES; ++i)
            for (unsigned j = i; j && samples[j] < samples[j - 1]; --j)
            { double swap = samples[j]; samples[j] = samples[j - 1]; samples[j - 1] = swap; }
        printf("%s,%u,%u,%u,%.3f,%016llx\n", names[api], unsync, sizes[size], counts[c],
            samples[BENCH_SAMPLES / 2], (unsigned long long)checksum(filter.m_bits, sizes[size]));
    }
    rgArenaDestroy(&arena);
}

int main(int argc, char** argv)
{
    if (argc == 2 && !strcmp(argv[1], "bench")) { benchmark(); return 0; }
    checkHashes();
    checkKeysAndBounds();
    checkConcurrent();
    printf("Bloom checks: %llu passed; fingerprint %016llx\n", checks, (unsigned long long)fingerprint);
    return 0;
}
