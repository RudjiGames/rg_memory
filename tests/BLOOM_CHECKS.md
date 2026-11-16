# Bloom insertion checks and benchmarks

Run from the repository root on Windows with MSVC installed:

```bat
src\libs\rg_memory\tests\run_bloom_checks.bat
src\libs\rg_memory\tests\run_bloom_checks.bat asan
src\libs\rg_memory\tests\run_bloom_checks.bat bench
src\libs\rg_memory\tests\run_regression.bat
src\libs\rg_memory\tests\run_regression.bat asan
```

The standalone runner builds with C11 and `/W4 /WX`. Normal and benchmark builds
use `/O2 /MD`; the sanitizer build uses `/Od /Zi /MD /fsanitize=address` and a
separate output directory. It does not require the Unity test framework.

## Changes

- Unsynchronized inserts with at most eight hash positions update the selected
  words directly, with a cache-line prefetch. This avoids initializing a 64-byte
  temporary mask array and then reading and writing all eight destination words.
- At exactly 512 positions, the odd stride covers every bit of the selected
  block. Fill the block directly instead of building masks with 512 iterations.
  The concurrent API retains acquire loads and release atomic ORs; only the
  unsynchronized API uses plain stores.
- Intermediate counts retain the existing mask aggregation, which limits the
  number of writes per word. Hashes, bit placement, public structs, signatures,
  and the concurrency contract are unchanged.

The `Unsync` APIs still require exclusive access to the filter. These changes
do not make unsynchronized inserts safe alongside concurrent readers or writers.

## Correctness

Both the original source and the optimized source pass **9,436,220 checks** with
fingerprint `2073ee3279147e8e` on Windows x64. The optimized build also passes
AddressSanitizer. Coverage includes:

- All 512 supported hash counts against an independent scalar bit oracle.
- Every starting bit and odd stride for counts 1–16 and 512, with random hash
  samples for every other count, and both empty and partially populated blocks.
- Exact whole-filter comparisons, preservation of other blocks, repeated adds,
  and no false negatives after insertion.
- Byte keys of length 0–96, unaligned keys, integer keys, empty keys, null/inert
  filters, and a bit array ending immediately before a no-access page.
- Four simultaneous atomic writers for counts 1, 7, 8, 9, 64, and 512. Each
  writer checks its own completed inserts; the final array must exactly match
  the serial oracle for all writers combined.

The existing five arena regression modes and Bloom concurrency regression also
pass in optimized and AddressSanitizer builds. The Unity-based full library suite
was not run; its Unity dependency is absent from this checkout.

## Measurement method

Windows x64, AMD Ryzen 9 7950X3D, Visual Studio 18 Insiders MSVC, `/O2 /MD`, no
LTO or architecture-specific build flag. The benchmark pins its thread to the
first allowed CPU and inserts 16,384 deterministic keys into a freshly cleared
filter. Allocation, clearing, and output checksums are outside the timed region.
Each result is the median of seven samples, each containing eight insertion
passes. Compare three alternating original/optimized executable pairs and take
the median of their results.

The 162 cases cover three APIs (pre-hashed, integer, and 24-byte keys), atomic and
unsynchronized insertion, filter sizes 4 KiB / 1 MiB / 16 MiB, and hash counts
1 / 4 / 7 / 8 / 9 / 16 / 32 / 64 / 512. Every case must have identical output
checksums before and after. These are synthetic insertion costs, not application
speedups; cache behavior, key distribution, compiler, and CPU affect the result.

## Measured results

Nanoseconds per insertion; lower is better. `k` is the configured hash count.
All 162 output checksums matched across all six final benchmark runs.

| API / mode | Filter | k | Original | Optimized | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| Pre-hashed, unsync | 4 KiB | 7 | 10.564 | 5.497 | 1.92x |
| Integer, unsync | 4 KiB | 7 | 11.645 | 6.840 | 1.70x |
| 24-byte key, unsync | 4 KiB | 7 | 14.790 | 10.275 | 1.44x |
| Pre-hashed, unsync | 1 MiB | 7 | 11.697 | 7.077 | 1.65x |
| Integer, unsync | 1 MiB | 7 | 12.814 | 7.858 | 1.63x |
| 24-byte key, unsync | 1 MiB | 7 | 15.737 | 11.972 | 1.31x |
| Pre-hashed, unsync | 16 MiB | 7 | 61.189 | 43.516 | 1.41x |
| Integer, unsync | 16 MiB | 7 | 60.477 | 44.915 | 1.35x |
| 24-byte key, unsync | 16 MiB | 7 | 64.996 | 62.408 | 1.04x |
| Pre-hashed, unsync | 1 MiB | 512 | 307.831 | 3.032 | 101.53x |
| Pre-hashed, atomic | 1 MiB | 512 | 316.944 | 12.003 | 26.41x |

Across all three APIs, unsynchronized counts 1 / 4 / 7 / 8 are **1.23–2.60x faster**
for 4 KiB and 1 MiB filters. Gains narrow for some 16 MiB cases: the integer-key
eight-position case improves only 1.04x. The special 512-position case improves
10.9–114.6x for unsynchronized inserts and 6.7–55.2x for atomic inserts, but this
case saturates an entire block and is not representative of normal Bloom usage.

The remaining paths keep their previous algorithms; timings vary with code
layout and memory behavior. The largest observed slowdown among those control
cases is 5.1% (atomic pre-hashed insertion, 16 MiB, one position). No case's final
median is more than 10% slower. These measurements cover a single CPU/compiler;
they are not a cross-platform performance guarantee.
