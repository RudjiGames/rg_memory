#include <rg_memory/include/rg_memory/rg_memory.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

static unsigned checks;
static uint64_t fingerprint = 14695981039346656037ull;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); std::exit(1); } } while (0)
static uint64_t mix(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull; return x ^ (x >> 31);
}
static uint64_t hashBytes(const void* data, size_t bytes, uint64_t h = 14695981039346656037ull) {
    const auto* p = (const unsigned char*)data;
    while (bytes--) { h ^= *p++; h *= 1099511628211ull; }
    return h;
}
struct Fixture {
    Arena arena[3] = {};
    HashMap map = {};
    HashTrie trie = {};
    HashIndex index = {};
    bool collisions;
    Fixture(uint32_t count, bool collide = false) : collisions(collide) {
        for (auto& a : arena) CHECK(rgArenaCreate(&a, 128ull << 20) == 0);
        CHECK(rgHashMapInit(&map, &arena[0]) == 0);
        CHECK(rgHashTrieInit(&trie) == 0);
        CHECK(rgHashIndexInit(&index) == 0);
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t key = (uint64_t)i * 2, value = mix(i);
            auto* p = rgHashMapPutU64(&map, key); CHECK(p != nullptr); *p = value;
            CHECK(rgHashTriePutU64(&trie, &arena[1], key, value) == 0);
            CHECK(rgHashIndexPutH(&index, &arena[2], h1(key), h2(key), value) == 0);
        }
    }
    ~Fixture() { for (auto& a : arena) rgArenaDestroy(&a); }
    uint64_t h1(uint64_t key) const { return collisions ? UINT64_MAX : mix(key); }
    uint64_t h2(uint64_t key) const { return mix(key ^ 0x123456789abcdef0ull); }
    int single(unsigned kind, uint64_t key, uint64_t* value) {
        if (kind == 0) { auto* p = rgHashMapGetU64(&map, key); if (p) *value = *p; return p != nullptr; }
        if (kind == 1) return rgHashTrieGetU64(&trie, key, value) == 0;
        return rgHashIndexGetH(&index, h1(key), h2(key), value) == 0;
    }
    int batch(unsigned kind, const uint64_t* keys, const uint64_t* hashes1, const uint64_t* hashes2,
              uint64_t* values, int* found, uint32_t count) {
        if (kind == 0) return rgHashMapGetBatchU64(&map, keys, values, found, count);
        if (kind == 1) return rgHashTrieGetBatchU64(&trie, keys, values, found, count);
        return rgHashIndexGetBatchH(&index, hashes1, hashes2, values, found, count);
    }
};

static void batchCase(Fixture& f, uint32_t entries, uint32_t count, unsigned pattern) {
    std::vector<uint64_t> keys(count + 1), h1(count + 1), h2(count + 1);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t key = pattern == 3 ? 0 : 2 * (mix(i + count * 971ull) % std::max(1u, entries));
        keys[i] = key + (pattern == 1 || (pattern == 2 && (i & 1)) ? 1 : 0);
        h1[i] = f.h1(keys[i]); h2[i] = f.h2(keys[i]);
    }
    for (unsigned kind = 0; kind < 3; ++kind) {
        std::vector<uint64_t> expected(count + 2), values(count + 2);
        std::vector<int> expectedFound(count + 2, -1), found(count + 2, -1);
        for (uint32_t i = 0; i < count + 2; ++i) expected[i] = mix(i + 9827u);
        int hits = 0;
        for (uint32_t i = 0; i < count; ++i) hits += expectedFound[i + 1] = f.single(kind, keys[i], &expected[i + 1]);
        const uint64_t used = rgArenaUsed(&f.arena[kind]);
        for (bool flags : {false, true}) {
            for (uint32_t i = 0; i < count + 2; ++i) values[i] = mix(i + 9827u);
            CHECK(f.batch(kind, keys.data(), h1.data(), h2.data(), values.data() + 1,
                          flags ? found.data() + 1 : nullptr, count) == hits);
            for (uint32_t i = 0; i < count + 2; ++i) {
                CHECK(values[i] == expected[i]);
                CHECK(found[i] == (flags ? expectedFound[i] : -1));
            }
            CHECK(rgArenaUsed(&f.arena[kind]) == used);
            fingerprint = hashBytes(values.data(), values.size() * sizeof(uint64_t), fingerprint);
            fingerprint = hashBytes(found.data(), found.size() * sizeof(int), fingerprint);
        }
    }
}
static void correctness() {
    for (uint32_t entries : {0u, 1u, 256u, 32768u}) {
        Fixture f(entries);
        for (uint32_t count = 0; count <= 65; ++count)
            for (unsigned pattern = 0; pattern < 4; ++pattern) batchCase(f, entries, count, pattern);
        for (uint32_t count : {127u, 128u, 129u, 257u, 4096u}) batchCase(f, entries, count, 2);
    }
    Fixture f(128, true); // Shared first digest exercises deep index paths and reseeding.
    for (uint32_t count : {1u, 2u, 4u, 8u, 9u, 31u, 32u, 33u, 65u}) batchCase(f, 128, count, 2);
    uint64_t key = 0, value = 87;
    int found = 91;
    CHECK(rgHashMapGetBatchU64(nullptr, &key, &value, &found, 1) == RGM_ERROR_ERR_INVALID);
    CHECK(rgHashTrieGetBatchU64(nullptr, &key, &value, &found, 1) == RGM_ERROR_ERR_INVALID);
    CHECK(rgHashIndexGetBatchH(nullptr, &key, &key, &value, &found, 1) == RGM_ERROR_ERR_INVALID);
    for (uint32_t count : {0u, 1u, 8u, 9u}) {
        CHECK(rgHashMapGetBatchU64(&f.map, nullptr, &value, &found, count) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashMapGetBatchU64(&f.map, &key, nullptr, &found, count) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashTrieGetBatchU64(&f.trie, nullptr, &value, &found, count) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashTrieGetBatchU64(&f.trie, &key, nullptr, &found, count) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashIndexGetBatchH(&f.index, nullptr, &key, &value, &found, count) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashIndexGetBatchH(&f.index, &key, nullptr, &value, &found, count) == RGM_ERROR_ERR_INVALID);
        CHECK(rgHashIndexGetBatchH(&f.index, &key, &key, nullptr, &found, count) == RGM_ERROR_ERR_INVALID);
    }
    CHECK(value == 87 && found == 91);
    HashTrie nocopy = {};
    CHECK(rgHashTrieInitEx(&nocopy, RGM_HASHTRIE_FLAG_NOCOPY) == 0);
    CHECK(rgHashTrieGetBatchU64(&nocopy, &key, &value, &found, 1) == RGM_ERROR_ERR_INVALID);
    HashMap inert = {};
    CHECK(rgHashMapGetBatchU64(&inert, &key, &value, &found, 1) == RGM_ERROR_ERR_INVALID);
    CHECK(value == 87 && found == 91);
}

static void concurrentChecks() {
    HashTrie trie = {};
    HashIndex index = {};
    CHECK(rgHashTrieInit(&trie) == 0 && rgHashIndexInit(&index) == 0);
    Arena arenas[4] = {};
    std::thread threads[4];
    std::atomic<bool> failed(false);
    for (auto& a : arenas) CHECK(rgArenaCreate(&a, 4ull << 20) == 0);
    for (unsigned t = 0; t < 4; ++t) threads[t] = std::thread([&, t] {
        uint64_t keys[9], hashes[9], out[9] = {}; int found[9] = {};
        for (uint32_t i = 0; i < 2048; ++i) {
            const uint64_t key = t * 10000ull + i;
            if (rgHashTriePutU64(&trie, &arenas[t], key, mix(key)) ||
                rgHashIndexPutH(&index, &arenas[t], mix(key), key, mix(key))) failed = true;
            const uint32_t count = std::min(i + 1, 1u + i % 9);
            for (uint32_t j = 0; j < count; ++j) { keys[j] = key - j; hashes[j] = mix(keys[j]); }
            if (rgHashTrieGetBatchU64(&trie, keys, out, found, count) != (int)count) failed = true;
            for (uint32_t j = 0; j < count; ++j) if (out[j] != mix(keys[j]) || found[j] != 1) failed = true;
            if (rgHashIndexGetBatchH(&index, hashes, keys, out, found, count) != (int)count) failed = true;
            for (uint32_t j = 0; j < count; ++j) if (out[j] != mix(keys[j]) || found[j] != 1) failed = true;
        }
    });
    for (auto& thread : threads) thread.join();
    CHECK(!failed);
    for (auto& a : arenas) rgArenaDestroy(&a);
}

static volatile uint64_t sink;
template<class F> static double timed(F run) {
    using Clock = std::chrono::steady_clock;
    unsigned iterations = 1;
    for (;;) {
        const auto begin = Clock::now();
        for (unsigned i = 0; i < iterations; ++i) run();
        if (std::chrono::duration<double>(Clock::now() - begin).count() >= .012) break;
        iterations *= 2;
    }
    double samples[7];
    for (double& sample : samples) {
        const auto begin = Clock::now();
        for (unsigned i = 0; i < iterations; ++i) run();
        sample = std::chrono::duration<double, std::nano>(Clock::now() - begin).count() / iterations;
    }
    std::sort(samples, samples + 7); return samples[3];
}
static void benchmarks() {
#ifdef _WIN32
    DWORD_PTR processMask = 0, systemMask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask) && processMask)
        SetThreadAffinityMask(GetCurrentThread(), processMask & (~processMask + 1));
#endif
    constexpr uint32_t queries = 16384;
    const char* names[] = {"map", "trie", "index"};
    for (uint32_t entries : {256u, 65536u, 1048576u}) {
        Fixture f(entries);
        std::vector<uint64_t> keys(queries), h1(queries), h2(queries), out(queries, UINT64_MAX);
        std::vector<int> found(queries, -1);
        for (uint32_t i = 0; i < queries; ++i) {
            keys[i] = 2 * (mix(i + 1) % entries) + (i & 1); // 50% hit, random rows.
            h1[i] = f.h1(keys[i]); h2[i] = f.h2(keys[i]);
        }
        for (unsigned kind = 0; kind < 3; ++kind) for (uint32_t batch : {1u, 2u, 4u, 8u, 32u, 128u}) {
            const double ns = timed([&] {
                uint64_t hits = 0;
                for (uint32_t i = 0; i < queries; i += batch)
                    hits += f.batch(kind, keys.data() + i, h1.data() + i, h2.data() + i,
                                    out.data() + i, found.data() + i, batch);
                sink = hits;
            }) / queries;
            CHECK(sink == queries / 2);
            uint64_t h = hashBytes(out.data(), out.size() * sizeof(uint64_t));
            h = hashBytes(found.data(), found.size() * sizeof(int), h);
            std::printf("%s/%u/%u: %.3f ns/key; hash=%016llx\n", names[kind], entries, batch,
                        ns, (unsigned long long)h);
        }
    }
}
int main(int argc, char** argv) {
    if (argc > 1 && !std::strcmp(argv[1], "--bench")) { benchmarks(); return 0; }
    correctness(); concurrentChecks();
    std::printf("hash batch checks passed: %u; fingerprint=%016llx\n", checks, (unsigned long long)fingerprint);
    return 0;
}
