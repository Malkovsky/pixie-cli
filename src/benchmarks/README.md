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
