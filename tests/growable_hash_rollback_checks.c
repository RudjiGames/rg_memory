/* Compile the shipped trie/index with only their AllocAligned/Restore symbols
 * redirected to the interleaving wrappers below. The competitor publishes after
 * the outer insert saw an empty slot but before its CAS, deterministically forcing
 * the real spare-node rollback. No threads or probabilistic scheduling required. */
#include <rg_memory/include/rg_memory/rg_memory.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
static Arena *sourceArena, *competitorArena;
static HashTrie trie;
static HashIndex indexTable;
static unsigned inject, restored;
static ArenaSavePoint expectedMark;
static const char byteKey[] = "cross-block rollback";

void* rgTestArenaAllocAligned(Arena* a, uint64_t size, uint64_t alignment)
{
    void* p = rgArenaAllocAligned(a, size, alignment);
    if (p && a == sourceArena && inject)
    {
        const unsigned kind = inject; inject = 0;
        if (kind == 1) CHECK(rgHashTriePut(&trie, competitorArena, byteKey, sizeof(byteKey), 11) == RGM_ERROR_OK);
        else if (kind == 2) CHECK(rgHashTriePutU64(&trie, competitorArena, 12345, 22) == RGM_ERROR_OK);
        else CHECK(rgHashIndexPutH(&indexTable, competitorArena, 54321, 67890, 33) == RGM_ERROR_OK);
    }
    return p;
}

void rgTestArenaRestore(Arena* a, ArenaSavePoint mark)
{
    if (a == sourceArena) { CHECK(mark == expectedMark); ++restored; }
    rgArenaRestore(a, mark);
}

int main(void)
{
    Arena source = {0}, competitor = {0}; sourceArena = &source; competitorArena = &competitor;
    CHECK(rgArenaCreateEx(&source, 4096, RGM_ARENA_FLAG_GROWABLE) == RGM_ERROR_OK);
    CHECK(rgArenaCreateEx(&competitor, 4096, RGM_ARENA_FLAG_GROWABLE) == RGM_ERROR_OK);
    uint8_t* p = (uint8_t*)rgArenaAlloc(&source, 3500);
    uint8_t* q = (uint8_t*)rgArenaAlloc(&source, 5000);
    CHECK(p && q); memset(p, 0x51, 3500); memset(q, 0xA7, 5000);
    /* Force the speculative node to grow into a third block. Its saved position
     * already includes the first block, so a raw current-block m_pos is wrong. */
    CHECK(rgArenaAllocAligned(&source, source.m_reserved - source.m_pos, 8));
    expectedMark = rgArenaSave(&source);
    CHECK(expectedMark > source.m_pos);
    CHECK(rgHashTrieInit(&trie) == RGM_ERROR_OK && rgHashIndexInit(&indexTable) == RGM_ERROR_OK);
    uint64_t value = 0;
    inject = 1;
    CHECK(rgHashTriePut(&trie, &source, byteKey, sizeof(byteKey), 101) == RGM_ERROR_OK);
    CHECK(!inject && restored == 1 && rgArenaSave(&source) == expectedMark);
    CHECK(rgHashTrieGet(&trie, byteKey, sizeof(byteKey), &value) == RGM_ERROR_OK && value == 101);
    inject = 2;
    CHECK(rgHashTriePutU64(&trie, &source, 12345, 202) == RGM_ERROR_OK);
    CHECK(!inject && restored == 2 && rgArenaSave(&source) == expectedMark);
    CHECK(rgHashTrieGetU64(&trie, 12345, &value) == RGM_ERROR_OK && value == 202);
    inject = 3;
    CHECK(rgHashIndexPutH(&indexTable, &source, 54321, 67890, 303) == RGM_ERROR_OK);
    CHECK(!inject && restored == 3 && rgArenaSave(&source) == expectedMark);
    CHECK(rgHashIndexGetH(&indexTable, 54321, 67890, &value) == RGM_ERROR_OK && value == 303);
    for (unsigned i = 0; i < 3500; ++i) CHECK(p[i] == 0x51);
    for (unsigned i = 0; i < 5000; ++i) CHECK(q[i] == 0xA7);
    /* Published nodes also span blocks normally, and remain reachable afterwards. */
    for (uint64_t k = 0; k < 1000; ++k)
    {
        CHECK(rgHashTriePutU64(&trie, &source, 100000 + k, k) == RGM_ERROR_OK);
        CHECK(rgHashIndexPutH(&indexTable, &source, 100000 + k, k + 1, k) == RGM_ERROR_OK);
    }
    for (uint64_t k = 0; k < 1000; ++k)
    {
        CHECK(rgHashTrieGetU64(&trie, 100000 + k, &value) == RGM_ERROR_OK && value == k);
        CHECK(rgHashIndexGetH(&indexTable, 100000 + k, k + 1, &value) == RGM_ERROR_OK && value == k);
    }
    rgArenaDestroy(&source); rgArenaDestroy(&competitor);
    puts("Growable hash rollback: all three forced CAS rollbacks PASS");
    return 0;
}
