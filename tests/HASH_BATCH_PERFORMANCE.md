# Small hash batch lookups

Measured on 2026-10-25, Windows x64, AMD Ryzen 9 7950X3D, MSVC 19.38.33145
(toolset 14.38.33130), `/O2 /MD`, no LTO or architecture-specific flags.

## Change

`rgHashMapGetBatchU64`, `rgHashTrieGetBatchU64`, and `rgHashIndexGetBatchH` now
use the existing scalar lookups for batches of at most four keys. This avoids
initializing and repeatedly scanning the 32 work lanes used to overlap larger
trie walks. Batches above four retain the existing pipeline.

Hits, optional found flags, untouched values on misses, invalid-argument handling,
and the NOCOPY restriction remain the same. Concurrent containers reuse their
scalar acquire loads; the batch still provides no whole-batch snapshot guarantee.
Public layouts, persistence formats, hashes, allocation, and insertion are unchanged.

## Measurements

`hash_batch_checks.cpp --bench` builds each table before timing, then repeatedly
looks up a fixed corpus of 16,384 randomly distributed queries with 50% hits.
The thread is pinned to the first allowed logical CPU. Each case calibrates a
batch of complete corpus passes to at least 12 ms and reports the median of seven
samples. The tables below use the median of three alternating baseline/optimized
process pairs. HashIndex digests are computed before timing. Both output values
and found flags are written; setup and output hashing are outside the timed region.

All 54 case hashes matched in all six processes. Timings below are **ns per key**,
shown as baseline → optimized (speedup).

| Container / entries | Batch of 1 | Batch of 2 | Batch of 4 |
| --- | ---: | ---: | ---: |
| HashMap / 256 | 35.316 → 5.705 (6.19x) | 18.195 → 3.743 (4.86x) | 10.515 → 2.897 (3.63x) |
| HashMap / 65,536 | 86.039 → 16.246 (5.30x) | 53.756 → 12.681 (4.24x) | 35.318 → 12.080 (2.92x) |
| HashMap / 1,048,576 | 121.902 → 39.095 (3.12x) | 70.936 → 33.683 (2.11x) | 43.161 → 30.519 (1.41x) |
| HashTrie / 256 | 55.999 → 5.541 (10.11x) | 27.126 → 3.701 (7.33x) | 14.017 → 2.837 (4.94x) |
| HashTrie / 65,536 | 114.272 → 18.661 (6.12x) | 65.857 → 13.382 (4.92x) | 39.600 → 11.730 (3.38x) |
| HashTrie / 1,048,576 | 172.894 → 38.363 (4.51x) | 95.288 → 31.235 (3.05x) | 54.629 → 27.925 (1.96x) |
| HashIndex / 256 | 38.973 → 5.974 (6.52x) | 20.627 → 4.402 (4.69x) | 11.584 → 3.373 (3.43x) |
| HashIndex / 65,536 | 88.632 → 18.911 (4.69x) | 56.564 → 15.663 (3.61x) | 38.039 → 10.661 (3.57x) |
| HashIndex / 1,048,576 | 116.753 → 35.925 (3.25x) | 71.844 → 29.787 (2.41x) | 46.788 → 27.779 (1.68x) |

The other 27 cases use batches of 8, 32, and 128 as controls for the retained
pipeline. Their speedup ratios ranged from 0.95x to 1.51x. The largest slowdown
was HashIndex with 1,048,576 entries and batch size 8: 26.810 → 28.086 ns/key
(4.8% slower). HashMap's batch-128 cases at 256 and 65,536 entries were about
3% slower. No algorithmic improvement is claimed for these control cases;
code generation, layout, cache state, and system load can affect their timings.

These are synthetic, warmed, steady-state lookup measurements, not application
speedups or cold reads of every entry in the table. Data distribution, hit rate,
working set, compiler, and CPU can change the result. Four keys is a conservative
cutoff: initial trials extending the scalar path to eight approached break-even
on the largest HashMap fixture.

## Validation and reproduction

From the repository root:

```bat
src\libs\rg_memory\tests\run_hash_batch_checks.bat
src\libs\rg_memory\tests\run_hash_batch_checks.bat asan
src\libs\rg_memory\tests\run_hash_batch_checks.bat release clang
src\libs\rg_memory\tests\run_hash_batch_checks.bat perf
src\libs\rg_memory\tests\run_regression.bat
src\libs\rg_memory\tests\run_regression.bat asan
```

The baseline and optimized builds passed 780,027 focused checks with fingerprint
`fadc0748f0a66631`. Optimized MSVC release, MSVC AddressSanitizer, and Clang 19.1.5
release all produced that same fingerprint. Coverage includes:

- Batch sizes 0–65 and 127/128/129/257/4,096, across empty, single-entry, and larger tables.
- All hits, all misses, mixed hits/misses, repeated keys, and stored zero values.
- Scalar-reference comparison of every output, optional found flags, output guards,
  unchanged miss values, and unchanged arena positions.
- Invalid/null arguments, inert HashMap rejection, and NOCOPY HashTrie rejection.
- HashIndex inputs sharing their first digest to exercise deep walks and reseeding.
- Four simultaneous writers, each with its own arena, checking completed inserts
  through batches of 1–9 keys while other writers continue inserting.

The seven existing standalone regression modes and Bloom concurrency regression
also passed in release and AddressSanitizer builds. The Unity suite was not run;
its Unity dependency is absent from this checkout.

For a baseline comparison, compile the same current harness against the original
sources, using the same headers, dependencies, and flags. Source blob IDs:

- `src/rg_hash_map.c`: `8d310d4ee8e471d6d21307ae32406d6bee70bd6d`
- `src/rg_hash_trie.c`: `0375bec275ac8adf953b9aa068bcd8e5db8d924d`
- `src/rg_hash_index.c`: `52fed36c64aa00cef3f85d568cd6d311ae7545ad`

Preserve their `src/` and `include/rg_memory/` layout so relative includes resolve.
The runner compiles production sources as C11 and the standalone harness as C++17,
using `/W4 /WX`. Outputs and fixtures stay under `%TEMP%\omni-checks`.
