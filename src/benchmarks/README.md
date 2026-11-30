# Archive benchmarks

The opt-in `pixie_archive_bench` target builds a separate Linux/Unix CLI for
comparing Pixie repository archives with block-random-access compression
formats. It is not linked into or installed with the main `pixie` executable,
and it does not add zstd as a runtime dependency of `pixie-cli`.

The initial comparison backend stores one logical stream of regular-file bytes
and symbolic-link targets as independent zstd frames. A trailing index maps
paths and byte offsets to frames and stores coarse newline-prefix counts for
line extraction.

## Build

The tool requires CMake 3.18, a C++20 compiler, and a zstd shared library. It
uses the small stable zstd C ABI directly, so a development-header package is
not required.

```sh
cmake --preset benchmarks
cmake --build --preset benchmarks -j
ctest --preset benchmarks

cmake -S . -B build/benchmarks-asan -DCMAKE_BUILD_TYPE=Debug \
  -DPIXIE_CLI_BENCHMARKS=ON -DPIXIE_CLI_TESTS=OFF \
  -DENABLE_ADDRESS_SANITIZER=ON
cmake --build build/benchmarks-asan -j
ctest --test-dir build/benchmarks-asan --output-on-failure
```

## Random-access zstd archive

Build from a NUL-delimited manifest:

```sh
git -C /path/to/repository ls-files -z >manifest.nul

build/benchmarks/pixie-archive-bench zstd build \
  --root /path/to/repository \
  --manifest manifest.nul \
  --output repository.zra \
  --level 3 \
  --block-size 131072
```

Inspect and extract zero-based half-open ranges:

```sh
build/benchmarks/pixie-archive-bench zstd inspect repository.zra
build/benchmarks/pixie-archive-bench zstd extract-bytes \
  repository.zra README 0 1024
build/benchmarks/pixie-archive-bench zstd extract-lines \
  repository.zra README 0 8
```

Each frame is independently compressed with `ZSTD_compress`. Random byte
extraction decompresses only overlapping frames. Line extraction first uses a
per-frame newline prefix to find and scan its boundary frames, then extracts
the resulting byte range. Independent frames deliberately sacrifice matches
across frame boundaries to provide bounded random-access work.

This is a comparison format, not a proposed public archive format. Its reader
currently loads the complete file/path/block index into RAM and has no frame
cache.

## Line-extraction workload

After building matching Zstd and Pixie Huffman archives, measure a deterministic
warm workload of random fixed-width text line ranges:

```sh
build/benchmarks/pixie-archive-bench read-lines \
  --root /path/to/repository \
  --pixie repository.pixar \
  --zstd repository.zra \
  --queries 1000 --lines 10 --repetitions 5 --seed 42
```

The tool mounts each archive once, validates that all three backends return the
same bytes, then reports elapsed and per-query times. The raw baseline reads
the complete source file for every query and scans its bytes to select the
requested LF-delimited range. It has no self-contained archive: report its
source payload separately from the two archive artifacts.

## Pinned Linux benchmark

The scenario uses Linux commit
`66498c75b4f8017f62d720d9b59675bdf3abce91`, its 95,862 tracked entries, and
1,638,619,542 logical bytes. Prepare a detached checkout:

```sh
mkdir linux-benchmark
git -C linux-benchmark init
git -C linux-benchmark remote add origin https://github.com/torvalds/linux.git
git -C linux-benchmark fetch --depth=1 origin \
  66498c75b4f8017f62d720d9b59675bdf3abce91
git -C linux-benchmark checkout --detach FETCH_HEAD
```

Run both builders using an explicitly selected Pixie executable:

```sh
build/benchmarks/pixie-archive-bench run linux-kernel \
  --root linux-benchmark \
  --pixie-bin /path/to/pixie \
  --output-dir results/linux-kernel
```

The runner verifies the corpus pin, constructs the same NUL manifest for both
builders, records wall time and child peak RSS, runs Pixie's full archive
inspection, and writes `results.json`. Generated manifests, logs and archives
remain under the output directory and are ignored by this project.

The recovered historical snapshot is in
[`baseline-2026-08-24.json`](baseline-2026-08-24.json).
It is intentionally identified as a single-run snapshot; future comparisons
should use repeated warm and cold extraction workloads.

## Measurement snapshot — 2026-09-14

Three pinned-CPU runs used the documented Linux corpus, Pixie CLI revision
`56163f763e344c5f7c1f328b5379da7b83baeba1`, Pixie revision
`2a43cde62a19d7ee06c4d31e6441d63b511d0217`, GCC 13.3.0, and CPU 0 of an AMD
Ryzen 7 8845HS under WSL2. Build time is wall-clock time and excludes Pixie's
separate full-validation pass. Ranges are the minimum and maximum of the three
runs; sizes are invariant.

| Backend           | Archive or source bytes | Build time (s)             |
| :---------------- | ----------------------: | -------------------------: |
| Raw source        |         1,638,619,542   | 0.000                      |
| Zstd L3, 128 KiB  |           293,397,778   | 8.067 [7.144, 8.390]       |
| Pixie Huffman     |         1,164,519,472   | 40.248 [39.807, 40.281]    |

Raw source is the 1,638,619,542-byte logical payload, not a self-contained
archive: it excludes native filesystem path and mode metadata. The Zstd size
includes its 9,530,612-byte index; the Pixie size includes all metadata.

The direct-API line workload mounted each archive once, ran an untimed
correctness/warmup pass, then extracted 1,000 deterministic random 10-line
ranges five times (`--seed 42`). Each backend returned the same 1,447,475
aggregate bytes and hash. The raw backend reopened and read each complete
source file for every query before scanning it for the selected lines. These
are warm page-cache timings, not cold-cache or end-to-end process timings.

| Backend            | Read time (µs/query)         |
| :----------------- | ----------------------------: |
| Raw full-file scan | 29.577 [29.374, 29.978]      |
| Pixie Huffman      | 26.944 [26.344, 27.448]      |
| Zstd L3, 128 KiB   | 294.388 [286.413, 310.736]   |
