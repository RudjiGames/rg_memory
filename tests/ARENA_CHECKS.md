# Arena checks and measurements (2026-11-10)

## Changes in `src/rg_arena.c`

- **Commit growth falls back to the pages actually needed.** The committed region grows geometrically (doubling,
  capped at 64 MiB per step). When the OS refused that step, the allocation failed - even when the pages the
  allocation needed would still have fitted. Near a commit limit (system commit charge, a job or container
  memory cap) up to 64 MiB of available memory was therefore unusable, and every later allocation failed too,
  whatever its size. A refused step is now retried with exactly the page-rounded requirement; only that failing
  is an out-of-memory. Nothing changes while the step succeeds.
- **`rgArenaRestore` on a growable arena rewinds in place** when the save point lies strictly inside the active
  block, instead of walking the block chain from the first block. A save point exactly at the start of the
  active block still takes the walk, which hands it to the earlier block that ends there, so the block and
  position selected are the same as before in every case.

No API, layout or file-format change.

## Measurements

Commit limit (`arena_checks.exe commitlimit`, process capped at its current commit + 160 MB by a job object,
1 GiB arena, 1 MiB allocations until refusal, then 4 KiB allocations until refusal):

| Build | 1 MiB allocations | Then 4 KiB allocations |
|---|---:|---:|
| Before | 128 MB | 0 |
| After | 159 MB | about 176 pages |

Timings (`arena_perf.c`, Windows x64, AMD Ryzen 9 7950X3D, MSVC `/O2 /MD /std:c11`; each process pins its thread
and reports the median of nine passes; the table is the median of five alternating before/after process pairs;
all checksums matched):

| Case | Before ns | After ns | Ratio |
|---|---:|---:|---:|
| Growable arena (14 blocks): save, allocate 256 B, restore | 11.25 | 4.19 | 2.69x |
| Fixed arena: save, allocate 256 B, restore | 4.47 | 4.11 | 1.09x |
| `rgArenaAlloc`, 24-55 B, committed pages | 1.97 | 2.00 | 0.98x |
| `rgArenaAllocFast` (inline), same | 1.66 | 1.66 | 1.00x |
| `rgArenaAllocAligned(64)`, same | 2.60 | 2.57 | 1.01x |
| Create, grow to 256 MiB in 4 KiB steps, destroy (per step) | 16.80 | 16.81 | 1.00x |
| Growable: same growth from a 64 KiB first block (per step) | 18.27 | 17.48 | 1.05x |
| Growable: refill 200 B allocations after Clear | 2.73 | 2.60 | 1.05x |

Only the first row is a change; the others are untouched code and show the run-to-run spread (within about 10%).
The default allocation path is 25 instructions with no call on the fast path and was left alone. Synthetic
timings; no end-to-end load time was measured.

## Validation

`arena_checks.c` (in `run_regression.bat`): 11,381,211 checks, fingerprint `e987ace9b7a0ace0`. It drives random
allocate / pop / save / restore / shrink / clear sequences on fixed and growable arenas next to a list of the live
allocations and checks alignment, overlap, contents, the used-byte arithmetic and clean refusals. The fingerprint
records where every allocation landed relative to the earlier ones and is identical on the previous source, so
the in-place rewind selects the same blocks and positions. A directed test covers a save point strictly inside
the active block, exactly at its start, ahead of the position, and nested scopes across block boundaries.

The previous source fails the commit-limit check (128 MB of 160 MB). Five deliberate breakages each fail the
suite: an in-place rewind that also takes the block-start save point, a missing "ahead of position" refusal
(growable, fixed), a fallback that records the commitment without committing, and one that keeps the refused
step as the commitment.

MSVC x64 release, x86 release and AddressSanitizer pass (the commit-limit check is skipped under AddressSanitizer:
its shadow memory cannot be committed once the budget is spent). The existing regression, growable (4,108,872),
Bloom (9,436,220) and hash batch (780,027) suites are unchanged.

A one-off model fuzz of the whole library under AddressSanitizer (53 million checks: free list, dense list, Bloom
filter, hash map / trie / index against reference models, and 1,500 persisted hash-map files with random
corruption, each either rejected or read without a fault) found no further defect.

Reproduce: `src\libs\rg_memory\tests\run_regression.bat`, plus `asan`, `x86` or `perf`.
