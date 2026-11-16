/*
 * Imagus Engine - Memory Management Library.
 * Copyright (c) 2025-2026 Milos Tosic, Rudji Games. All rights reserved.
 * License: https://github.com/RudjiGames/rg_memory/blob/master/LICENSE
 *
 * Concurrent (lock-free) hash trie: same 4-ary node layout as HashMap,
 * but slot updates are strong CAS with release-on-success / acquire-on-
 * failure ordering. The algorithm follows Wellons' nullprogram piece
 * (2023-09-30) -- in particular the invariant that a published pointer
 * is never overwritten, which eliminates ABA without a tag/generation.
 *
 * Slots are 64-bit absolute HashNode pointers (stored as uint64_t so
 * they can be the operand of rgm_atomic_cas_i64). Multiple arenas can
 * therefore contribute nodes to the same trie -- each Put takes the
 * writer's arena explicitly, and the published node carries no arena
 * identity beyond its absolute address.
 *
 * Concurrency contract:
 *   - Multiple Get / multiple Get+Put: safe (atomic loads + CAS).
 *   - Multi-writer Put: give each writer thread its own arena. The
 *     arena's bump pointer is single-threaded, so writers must not
 *     share an arena -- but they can share the trie.
 *   - A lost CAS race does not leak: the loser's node was never published,
 *     so it is reused for the next empty slot of the same walk, or -- when
 *     the winner turns out to hold the same key -- rolled back off the
 *     loser's arena (it is that arena's latest allocation).
 *   - No deletion; values can be atomically overwritten by later Puts.
 *
 * The slot type punning -- treating uint64_t* as rgm_atomic_i64* -- is
 * legal because rgm_atomic_i64 is a same-width signed integer (volatile
 * long long on MSVC, int64_t on GCC/Clang) and C99 lets signed/unsigned
 * variants of the same type alias each other.
 */

#include "../include/rg_memory/rg_memory.h"
#include "rg_hash_node.h"  /* pulls in rg_memory_platform.h transitively */

/* Walk-entry helpers. With the top-level index enabled, consume the top
 * RG_HASH_TOP_BITS of the digest to pick a top slot and shift the working
 * register past them; without it, the entry slot is m_root and the working
 * register is the digest itself. Body code that uses these macros is
 * identical under both modes. */
#if RG_HASH_USE_TOP_INDEX
#  define RGM_HASH_TRIE_DESCEND(_h)   ((_h) << RG_HASH_TOP_BITS)
#  define RGM_HASH_TRIE_ROOT(_t, _h)  (&(_t)->m_top[(uint64_t)((_h) >> (64u - RG_HASH_TOP_BITS))])
#else
#  define RGM_HASH_TRIE_DESCEND(_h)   (_h)
#  define RGM_HASH_TRIE_ROOT(_t, _h)  (&(_t)->m_root)
#endif

/* Clear a HashTrie to the empty state and set creation flags. Zero-init is
 * already valid (flags 0 == copy mode); this exists for symmetry with
 * HashMap, to re-empty an in-use trie, and to opt into NOCOPY. */
int32_t rgHashTrieInitEx(HashTrie* _trie, uint32_t _flags)
{
    if (_trie == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }
#if RG_HASH_USE_TOP_INDEX
    /* Zero the 32 KiB top-level index. The compiler emits this as memset /
     * rep stosq; it dwarfs the rest of Init but is a one-time cost. */
    uint64_t i;
    for (i = 0; i < RG_HASH_TOP_SIZE; ++i)
    {
        _trie->m_top[i] = 0;
    }
#else
    _trie->m_root = 0;
#endif
    _trie->m_flags = _flags;
    return RGM_ERROR_OK;
}

/* Clear a HashTrie to the empty (copy-mode) state. */
int32_t rgHashTrieInit(HashTrie* _trie)
{
    return rgHashTrieInitEx(_trie, RGM_HASHTRIE_FLAG_NONE);
}

/* Insert or overwrite. Walks the trie consuming 2 hash bits per level.
 * On an empty slot, allocate a new node and CAS-publish it (release on
 * success synchronises with concurrent Get's acquire-load). On a key
 * match, atomic-store the new value. */
int32_t rgHashTriePut(HashTrie* restrict _trie, Arena* restrict _arena,
                      const void* restrict _key, uint64_t _keyLen, uint64_t _value)
{
    /* _keyLen > UINT32_MAX is rejected because the node format stores key
     * length as uint32_t; storing such a key would truncate the length
     * ForEach reports. */
    if (_trie == 0 || _arena == 0 || _arena->m_base == 0
     || (_key == 0 && _keyLen != 0) || _keyLen > UINT32_MAX)
    {
        return RGM_ERROR_ERR_INVALID;
    }

    uint64_t        hfull  = rgm_hash_wyhash(_key, _keyLen);
    uint64_t        h      = RGM_HASH_TRIE_DESCEND(hfull);
    rgm_atomic_i64* slot   = (rgm_atomic_i64*)RGM_HASH_TRIE_ROOT(_trie, hfull);
    uint64_t        cur    = (uint64_t)rgm_atomic_load_i64(slot);
    uint32_t        round  = 0;
    const int       nocopy = (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY) != 0;
    HashNode*       spare  = 0;  /* allocated, lost a CAS, never published. */
    uint64_t        mark   = 0;  /* arena position before `spare` was allocated. */

    for (;;)
    {
        if (cur == 0)
        {
            /* Empty slot -- speculatively allocate a node and CAS it in.
             * A node that lost an earlier CAS in this call was never
             * published, so it is reused here instead of allocating again. */
            HashNode* node = spare;
            if (node == 0)
            {
                mark = rgArenaSave(_arena);
                node = nocopy
                    ? rgm_hash_node_create_nocopy(_arena, hfull, _key, _keyLen, _value)
                    : rgm_hash_node_create(_arena, hfull, _key, _keyLen, _value);
                if (node == 0)
                {
                    return RGM_ERROR_ERR_NO_MEMORY;
                }
            }
            uint64_t desired = (uint64_t)(uintptr_t)node;

            /* CAS-with-prior: on success returns 0 (our expected); on
             * failure returns the winner's published pointer. Folding the
             * retry through the returned value skips the follow-up
             * acquire-load that a bool-CAS + `continue` would issue. The
             * trie's no-overwrite invariant means another load would have
             * returned the same prior value anyway. */
            int64_t prior = rgm_atomic_cas_val_i64(slot, 0, (int64_t)desired);
            if (prior == 0)
            {
                return RGM_ERROR_OK;
            }
            spare = node;
            cur = (uint64_t)prior;
            /* Fall through to the match-or-descend path with `cur`
             * already populated (no re-load needed). */
        }

        /* Fast reject: full hash compare in one uint64 ==. Only fall
         * through to the byte loop on hash match (then verify keylen +
         * bytes; wyhash is not collision-resistant so the byte check
         * remains the source of truth). */
        HashNode* n = (HashNode*)(uintptr_t)cur;
        if (n->m_hash == hfull
         && n->m_keyLen == (uint32_t)_keyLen
         && (_keyLen == 0
          || rgm_hash_keys_equal(rgm_hash_node_key_ext(n, nocopy), _key, _keyLen)))
        {
            /* Key matched -- atomic-store the new value. Concurrent
             * readers see either the old or new value, never a torn
             * read (m_value is 64-bit aligned). */
            rgm_atomic_store_i64((rgm_atomic_i64*)&n->m_value, (int64_t)_value);
            if (spare != 0)
            {
                /* A racing writer published this key first: hand the unpublished
                 * node (the arena's latest allocation -- single writer per arena)
                 * back, padding included. */
                rgArenaRestore(_arena, mark);
            }
            return RGM_ERROR_OK;
        }

        slot = (rgm_atomic_i64*)&n->m_child[h >> 62];
        h  <<= 2;
        if (h == 0) { h = rgm_hash_reseed_bytes(_key, _keyLen, ++round); }
        cur = (uint64_t)rgm_atomic_load_i64(slot);
    }
}

/* Lookup. Atomic-acquire-load each slot; the matching CAS on the writer
 * side carries the new node's writes into our view. */
int32_t rgHashTrieGet(HashTrie* restrict _trie, const void* restrict _key,
                      uint64_t _keyLen, uint64_t* restrict _outValue)
{
    /* Keys longer than UINT32_MAX can never be stored (see rgHashTriePut),
     * so reject them here too instead of walking with a truncated compare. */
    if (_trie == 0 || (_key == 0 && _keyLen != 0) || _keyLen > UINT32_MAX)
    {
        return RGM_ERROR_ERR_INVALID;
    }

    uint64_t              hfull  = rgm_hash_wyhash(_key, _keyLen);
    uint64_t              h      = RGM_HASH_TRIE_DESCEND(hfull);
    const rgm_atomic_i64* slot   = (const rgm_atomic_i64*)RGM_HASH_TRIE_ROOT(_trie, hfull);
    uint32_t              round  = 0;
    const int             nocopy = (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY) != 0;

    for (;;)
    {
        uint64_t cur = (uint64_t)rgm_atomic_load_i64(slot);
        if (cur == 0)
        {
            return RGM_ERROR_ERR_INVALID; /* not found */
        }

        HashNode* n = (HashNode*)(uintptr_t)cur;
        if (n->m_hash == hfull
         && n->m_keyLen == (uint32_t)_keyLen
         && (_keyLen == 0
          || rgm_hash_keys_equal(rgm_hash_node_key_ext(n, nocopy), _key, _keyLen)))
        {
            if (_outValue != 0)
            {
                *_outValue = (uint64_t)rgm_atomic_load_i64(
                                (const rgm_atomic_i64*)&n->m_value);
            }
            return RGM_ERROR_OK;
        }

        slot = (const rgm_atomic_i64*)&n->m_child[h >> 62];
        h  <<= 2;
        if (h == 0) { h = rgm_hash_reseed_bytes(_key, _keyLen, ++round); }
    }
}

/* uint64-key specialised Put. Same atomicity contract as rgHashTriePut,
 * with the hash and key compare both specialised to one instruction each. */
int32_t rgHashTriePutU64(HashTrie* restrict _trie, Arena* restrict _arena,
                         uint64_t _key, uint64_t _value)
{
    if (_trie == 0 || _arena == 0 || _arena->m_base == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }
    /* The uint64 specialisations store the key inline; a NOCOPY trie stores a
     * pointer to the caller's key at (node + 1). A u64 key is a by-value local
     * with no stable address, so NOCOPY can't represent it -- and letting an
     * inline-key node into a NOCOPY trie makes generic/NOCOPY reads dereference
     * key bytes as a pointer. Enforce the documented contract instead. */
    if (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY)
    {
        RGM_FAIL("rgHashTriePutU64: unsupported on a NOCOPY trie");
        return RGM_ERROR_ERR_INVALID;
    }

    uint64_t        hfull = rgm_hash_u64(_key);
    uint64_t        h     = RGM_HASH_TRIE_DESCEND(hfull);
    rgm_atomic_i64* slot  = (rgm_atomic_i64*)RGM_HASH_TRIE_ROOT(_trie, hfull);
    uint64_t        cur   = (uint64_t)rgm_atomic_load_i64(slot);
    uint32_t        round = 0;
    HashNode*       spare = 0;  /* lost-CAS node, reused / rolled back (see rgHashTriePut). */
    uint64_t        mark  = 0;

    for (;;)
    {
        if (cur == 0)
        {
            HashNode* node = spare;
            if (node == 0)
            {
                mark = rgArenaSave(_arena);
                node = rgm_hash_node_create(_arena, hfull, &_key, sizeof(_key), _value);
                if (node == 0)
                {
                    return RGM_ERROR_ERR_NO_MEMORY;
                }
            }
            uint64_t desired = (uint64_t)(uintptr_t)node;

            /* CAS-with-prior: see rgHashTriePut for the rationale. */
            int64_t prior = rgm_atomic_cas_val_i64(slot, 0, (int64_t)desired);
            if (prior == 0)
            {
                return RGM_ERROR_OK;
            }
            spare = node;
            cur = (uint64_t)prior;
        }

        HashNode* n = (HashNode*)(uintptr_t)cur;
        if (n->m_hash == hfull
         && n->m_keyLen == 8u
         && rgm_hash_load_u64(rgm_hash_node_key(n)) == _key)
        {
            rgm_atomic_store_i64((rgm_atomic_i64*)&n->m_value, (int64_t)_value);
            if (spare != 0)
            {
                rgArenaRestore(_arena, mark);
            }
            return RGM_ERROR_OK;
        }

        slot = (rgm_atomic_i64*)&n->m_child[h >> 62];
        h  <<= 2;
        if (h == 0) { h = rgm_hash_reseed_u64(_key, ++round); }
        cur = (uint64_t)rgm_atomic_load_i64(slot);
    }
}

/* uint64-key specialised Get. */
int32_t rgHashTrieGetU64(HashTrie* restrict _trie, uint64_t _key, uint64_t* restrict _outValue)
{
    if (_trie == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }
    /* NOCOPY tries store key pointers inline; the u64 read below would compare
     * the pointer bytes against _key -> false miss. Reject (see rgHashTriePutU64). */
    if (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY)
    {
        RGM_FAIL("rgHashTrieGetU64: unsupported on a NOCOPY trie");
        return RGM_ERROR_ERR_INVALID;
    }

    uint64_t              hfull = rgm_hash_u64(_key);
    uint64_t              h     = RGM_HASH_TRIE_DESCEND(hfull);
    const rgm_atomic_i64* slot  = (const rgm_atomic_i64*)RGM_HASH_TRIE_ROOT(_trie, hfull);
    uint32_t              round = 0;

    for (;;)
    {
        uint64_t cur = (uint64_t)rgm_atomic_load_i64(slot);
        if (cur == 0)
        {
            return RGM_ERROR_ERR_INVALID;
        }

        HashNode* n = (HashNode*)(uintptr_t)cur;
        if (n->m_hash == hfull
         && n->m_keyLen == 8u
         && rgm_hash_load_u64(rgm_hash_node_key(n)) == _key)
        {
            if (_outValue != 0)
            {
                *_outValue = (uint64_t)rgm_atomic_load_i64(
                                (const rgm_atomic_i64*)&n->m_value);
            }
            return RGM_ERROR_OK;
        }

        slot = (const rgm_atomic_i64*)&n->m_child[h >> 62];
        h  <<= 2;
        if (h == 0) { h = rgm_hash_reseed_u64(_key, ++round); }
    }
}

/* -------------------------------------------------------------------------
 * Bulk uint64 API. Hot path -- both the single-thread "Get (rand, batched)"
 * and the MT "Get (aggregate, batched)" passes route through GetBatchU64.
 * Get is an AMAC walk (refill-on-finish lanes + next-node prefetch); Put
 * warms each window's paths with the same walk, then runs the serial
 * PutU64 loop, whose CAS semantics are unchanged.
 * ------------------------------------------------------------------------- */

/* AMAC batched walks: see the rg_hash_map.c batch section for the design
 * and measurements. Same scheme here, with atomic-acquire slot loads. */
#define RGM_HASH_TRIE_BATCH_K 32u
#define RGM_HASH_TRIE_PUT_WINDOW 32u

/* AMAC walk of _count uint64 keys. _outValues != 0: batched Get (returns the
 * hit count). _outValues == 0: read-only cache warm-up for PutBatch. Prefetch
 * of a null child pointer is a no-op hint (it never faults). */
static uint64_t rgm_hash_trie_batch_walk(HashTrie* restrict _trie,
                                         const uint64_t* restrict _keys,
                                         uint64_t* restrict _outValues,
                                         int* restrict _outFound,
                                         uint32_t _count)
{
    uint64_t hits = 0;

    uint64_t key [RGM_HASH_TRIE_BATCH_K];
    uint64_t hful[RGM_HASH_TRIE_BATCH_K];
    uint64_t h   [RGM_HASH_TRIE_BATCH_K];
    uint64_t cur [RGM_HASH_TRIE_BATCH_K];
    uint32_t idx [RGM_HASH_TRIE_BATCH_K];   /* key index, UINT32_MAX = idle lane */
    uint32_t rnd [RGM_HASH_TRIE_BATCH_K];
    uint32_t next = 0;
    uint32_t live = 0;
    uint32_t i;

    for (i = 0; i < RGM_HASH_TRIE_BATCH_K; ++i)
    {
        idx[i] = UINT32_MAX;
        cur[i] = 0;
        if (next < _count)
        {
            uint32_t j = next++;
            idx[i]  = j;
            key[i]  = _keys[j];
            hful[i] = rgm_hash_u64(key[i]);
            h[i]    = RGM_HASH_TRIE_DESCEND(hful[i]);
            cur[i]  = (uint64_t)rgm_atomic_load_i64(
                          (const rgm_atomic_i64*)RGM_HASH_TRIE_ROOT(_trie, hful[i]));
            rnd[i]  = 0;
            RGM_PREFETCH_READ((const void*)(uintptr_t)cur[i]);
            if (_outFound) _outFound[j] = 0;
            ++live;
        }
    }

    while (live != 0)
    {
        for (i = 0; i < RGM_HASH_TRIE_BATCH_K; ++i)
        {
            if (idx[i] == UINT32_MAX) continue;

            uint64_t c = cur[i];
            if (c != 0)
            {
                const HashNode* n = (const HashNode*)(uintptr_t)c;
                if (!(n->m_hash == hful[i]
                   && n->m_keyLen == 8u
                   && rgm_hash_load_u64(rgm_hash_node_key(n)) == key[i]))
                {
                    cur[i] = (uint64_t)rgm_atomic_load_i64(
                                 (const rgm_atomic_i64*)&n->m_child[h[i] >> 62]);
                    RGM_PREFETCH_READ((const void*)(uintptr_t)cur[i]);
                    h[i] <<= 2;
                    if (h[i] == 0) { h[i] = rgm_hash_reseed_u64(key[i], ++rnd[i]); }
                    continue;
                }
                if (_outValues)
                {
                    _outValues[idx[i]] = (uint64_t)rgm_atomic_load_i64(
                                             (const rgm_atomic_i64*)&n->m_value);
                    if (_outFound) _outFound[idx[i]] = 1;
                }
                ++hits;
            }

            /* Lane finished (hit or empty slot): refill it. */
            if (next < _count)
            {
                uint32_t j = next++;
                idx[i]  = j;
                key[i]  = _keys[j];
                hful[i] = rgm_hash_u64(key[i]);
                h[i]    = RGM_HASH_TRIE_DESCEND(hful[i]);
                cur[i]  = (uint64_t)rgm_atomic_load_i64(
                              (const rgm_atomic_i64*)RGM_HASH_TRIE_ROOT(_trie, hful[i]));
                rnd[i]  = 0;
                RGM_PREFETCH_READ((const void*)(uintptr_t)cur[i]);
                if (_outFound) _outFound[j] = 0;
            }
            else
            {
                idx[i] = UINT32_MAX;
                --live;
            }
        }
    }
    return hits;
}

int32_t rgHashTriePutBatchU64(HashTrie* restrict _trie, Arena* restrict _arena,
                              const uint64_t* restrict _keys,
                              const uint64_t* restrict _values,
                              uint32_t _count)
{
    if (_trie == 0 || _arena == 0 || _arena->m_base == 0
     || _keys == 0 || _values == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }
    /* Fail fast before the loop rather than on the first delegated PutU64
     * (see rgHashTriePutU64): the u64 API is unsupported on a NOCOPY trie. */
    if (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY)
    {
        RGM_FAIL("rgHashTriePutBatchU64: unsupported on a NOCOPY trie");
        return RGM_ERROR_ERR_INVALID;
    }

    /* Warm each window's paths with a parallel read-only walk, then run the
     * unchanged serial PutU64 loop (same CAS publish / ordering as before). */
    uint32_t done = 0;
    while (done < _count)
    {
        uint32_t n = (_count - done) < RGM_HASH_TRIE_PUT_WINDOW
                   ? (_count - done) : RGM_HASH_TRIE_PUT_WINDOW;
        (void)rgm_hash_trie_batch_walk(_trie, _keys + done, 0, 0, n);

        uint32_t i;
        for (i = done; i < done + n; ++i)
        {
            int32_t rc = rgHashTriePutU64(_trie, _arena, _keys[i], _values[i]);
            if (rc != RGM_ERROR_OK)
            {
                return rc;
            }
        }
        done += n;
    }
    return RGM_ERROR_OK;
}

int32_t rgHashTrieGetBatchU64(HashTrie* restrict _trie,
                              const uint64_t* restrict _keys,
                              uint64_t* restrict _outValues,
                              int* restrict _outFound,
                              uint32_t _count)
{
    if (_trie == 0 || _keys == 0 || _outValues == 0)
    {
        return RGM_ERROR_ERR_INVALID;
    }
    /* NOCOPY tries store key pointers inline; the u64 reads below would compare
     * pointer bytes against the keys -> false misses. Reject (see rgHashTriePutU64). */
    if (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY)
    {
        RGM_FAIL("rgHashTrieGetBatchU64: unsupported on a NOCOPY trie");
        return RGM_ERROR_ERR_INVALID;
    }

    /* Reuse the scalar acquire loads without setting up a mostly empty 32-lane pipeline. */
    if (_count <= 4u)
    {
        int32_t hits = 0;
        for (uint32_t i = 0; i < _count; ++i)
        {
            int found = rgHashTrieGetU64(_trie, _keys[i], &_outValues[i]) == RGM_ERROR_OK;
            hits += found;
            if (_outFound) _outFound[i] = found;
        }
        return hits;
    }

    /* 64-bit accumulator: _count is u32, so > 2^31 hits would overflow int32 (negative return
     * colliding with RGM_ERROR_*). Clamped here. */
    uint64_t hits = rgm_hash_trie_batch_walk(_trie, _keys, _outValues, _outFound, _count);
    return hits > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)hits;
}

/* -------------------------------------------------------------------------
 * COLD: ForEach iteration. Placed at the bottom of the TU intentionally
 * so the linker positions it after the hot Put/Get/PutU64/GetU64/Batch
 * code -- keeping the hot region adjacent in the i-cache and not
 * punctuated by iteration code that runs at most once per use site.
 *
 * Same iterative DFS pattern as HashMap's ForEach but reads slots via
 * atomic acquire-loads so it can run concurrently with writers. New
 * nodes published after a slot was visited may be missed; value updates
 * are old-or-new (atomic).
 * ------------------------------------------------------------------------- */

typedef struct rgm_hash_trie_iter_frame
{
    HashNode* node;
    uint32_t  visited;
    uint32_t  nextChild;
} rgm_hash_trie_iter_frame;

#define RGM_HASH_TRIE_ITER_STACK_DEPTH 64

/* Recursive fallback for chains deeper than the inline explicit stack (only
 * reachable via engineered full-digest collisions). Visits _node and its whole
 * subtree via the same atomic acquire-loads so release builds never silently
 * drop the subtree. Only ever entered past depth 64. */
static uint64_t rgm_hash_trie_foreach_rec(HashNode* _node, int _nocopy,
                                          rgHashTrieForEachFn _fn, void* _userData, int* _stop)
{
    uint64_t count = 1;
    int i;
    uint64_t v = (uint64_t)rgm_atomic_load_i64((const rgm_atomic_i64*)&_node->m_value);
    *_stop = _fn(rgm_hash_node_key_ext(_node, _nocopy), _node->m_keyLen, v, _userData);
    if (*_stop) return count;
    for (i = 0; i < 4; ++i)
    {
        uint64_t cur = (uint64_t)rgm_atomic_load_i64((const rgm_atomic_i64*)&_node->m_child[i]);
        if (cur != 0)
        {
            count += rgm_hash_trie_foreach_rec((HashNode*)(uintptr_t)cur, _nocopy, _fn, _userData, _stop);
            if (*_stop) break;
        }
    }
    return count;
}

uint64_t rgHashTrieForEach(HashTrie* _trie, rgHashTrieForEachFn _fn, void* _userData)
{
    if (_trie == 0 || _fn == 0)
    {
        return 0;
    }

    rgm_hash_trie_iter_frame stack[RGM_HASH_TRIE_ITER_STACK_DEPTH];
    uint64_t  count  = 0;
    int       stop   = 0;
    const int nocopy = (_trie->m_flags & RGM_HASHTRIE_FLAG_NOCOPY) != 0;

#if RG_HASH_USE_TOP_INDEX
    /* Walk every populated top-level subtrie in index order. Each
     * non-empty slot is the root of an independent 4-ary trie. */
    uint64_t top;
    for (top = 0; top < RG_HASH_TOP_SIZE && !stop; ++top)
    {
        uint64_t rootCur = (uint64_t)rgm_atomic_load_i64(
                                (const rgm_atomic_i64*)&_trie->m_top[top]);
        if (rootCur == 0)
        {
            continue;
        }
#else
    {
        uint64_t rootCur = (uint64_t)rgm_atomic_load_i64(
                                (const rgm_atomic_i64*)&_trie->m_root);
        if (rootCur == 0)
        {
            return 0;
        }
#endif

        uint32_t sp        = 0;
        stack[sp].node     = (HashNode*)(uintptr_t)rootCur;
        stack[sp].visited  = 0;
        stack[sp].nextChild = 0;
        sp++;

        while (sp > 0 && !stop)
        {
            rgm_hash_trie_iter_frame* f = &stack[sp - 1];
            if (!f->visited)
            {
                f->visited = 1;
                /* Prefetch the children now (the DFS visits them next); see
                 * rgHashMapForEach. A null child is a no-op hint. */
                {
                    int c;
                    for (c = 0; c < 4; ++c)
                    {
                        RGM_PREFETCH_READ((const void*)(uintptr_t)rgm_atomic_load_i64(
                                              (const rgm_atomic_i64*)&f->node->m_child[c]));
                    }
                }
                uint64_t v = (uint64_t)rgm_atomic_load_i64(
                                (const rgm_atomic_i64*)&f->node->m_value);
                stop = _fn(rgm_hash_node_key_ext(f->node, nocopy), f->node->m_keyLen, v, _userData);
                count++;
                if (stop) break;
            }
            if (f->nextChild < 4)
            {
                uint64_t cur = (uint64_t)rgm_atomic_load_i64(
                                    (const rgm_atomic_i64*)&f->node->m_child[f->nextChild]);
                f->nextChild++;
                if (cur != 0)
                {
                    if (sp < RGM_HASH_TRIE_ITER_STACK_DEPTH)
                    {
                        stack[sp].node      = (HashNode*)(uintptr_t)cur;
                        stack[sp].visited   = 0;
                        stack[sp].nextChild = 0;
                        sp++;
                        /* No software prefetch here -- same trade-off as
                         * HashMap's ForEach (see rg_hash_map.c). */
                    }
                    else
                    {
                        /* Depth > 64 requires engineered full-digest hash
                         * collisions. Trap in debug for the signal, then
                         * recurse so the subtree is still fully visited
                         * (release must not silently drop it). */
                        RGM_FAIL("rgHashTrieForEach: iteration stack overflow; recursing");
                        count += rgm_hash_trie_foreach_rec((HashNode*)(uintptr_t)cur, nocopy, _fn, _userData, &stop);
                        if (stop) break;
                    }
                }
            }
            else
            {
                sp--;
            }
        }
    }

    return count;
}
