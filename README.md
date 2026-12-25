# pixie-cli

`pixie-cli` uses [Pixie](https://github.com/Malkovsky/pixie) to query succinct data structures, work with compressed archives, and run inference on trained decision forests.

## Install

Install the prebuilt Linux x86-64 binary matched to your CPU profile:

```sh
curl -fsSL https://raw.githubusercontent.com/Malkovsky/pixie-cli/v1.2.0/scripts/install.sh | sh
```

The installer verifies the SHA-256 checksum and places `pixie` in `/usr/local/bin` if writable, or in `~/.local/bin`. For a user install, add `~/.local/bin` to your `PATH`. Set `PIXIE_CLI_INSTALL_DIR` to pick another directory, or pass `--profile sse2` for the baseline build.

## Quickstart

Convert a JSON tree into a succinct balanced-parentheses artifact, print it, and query a path between nodes:

```sh
echo '{"parents":[3,3,0]}' | pixie tree convert - --to bp -o nodes.px
pixie tree print nodes.px --permutation nodes.perm.px
echo '{"op":"path","from":2,"to":1}' | pixie tree query nodes.px --permutation nodes.perm.px
```

Output:

```text
 3
┌┴─┐
0  1
│
2
```

```json
{"result":[2,0,3,1]}
```

Tree queries read one JSON object per line from stdin or a file and write JSON results to stdout.

## Decision forest inference

Use `pixie-cli` 1.3.0 or later, or build this checkout from source. Given a LightGBM text export and a NumPy matrix with one sample per row in training order, convert the model once and reuse it for prediction:

```sh
pixie decision-forest convert --model model.txt --source lightgbm --output model.px
pixie decision-forest predict --model model.px --input samples.npy --input-format npy --output scores.npy --output-format npy
```

The output contains raw scores before any probability or class conversion. You can also load `model.px` in [pixie-py](https://github.com/Malkovsky/pixie-py).

## Command families

Run `pixie --help` or `pixie <family> --help` for full option lists. Detailed JSONL query schemas, serialization rules, and exit codes live under [`schemas/`](schemas/README.md):

- **Decision forests (`decision-forest`)**: [import LightGBM, XGBoost or CatBoost models](schemas/forest.md), stream JSONL, CSV or NumPy batches, or [serve a resident model over MCP](schemas/forest.md#mcp-over-stdio).
- **Ordered trees (`tree`)**: convert JSON or Pixie trees between BP, DFUDS, LOUDS, and ForestCover, query navigation and paths, inspect artifacts, print terminal diagrams, or export Graphviz DOT. See [`schemas/tree.md`](schemas/tree.md).
- **Repository archives (`archive`)**: pack regular files and symlinks into one self-contained byte wavelet-tree archive and extract whole files or line ranges without full decompression. See [`schemas/archive.md`](schemas/archive.md) and [`examples/archive`](examples/archive/README.md).
- **Wavelet trees (`wt` / `wavelet-tree`)**: build standard or Huffman-shaped indexes over UTF-8 text, raw bytes, or integers and run `rank`, `select`, and `segment` queries. See [`schemas/wavelet_tree.md`](schemas/wavelet_tree.md).
- **Range minimum queries (`rmq`)**: build, query, inspect, and compare six static RMQ implementations over signed 64-bit integer arrays. See [`schemas/rmq.md`](schemas/rmq.md) and [`examples/rmq`](examples/rmq/README.md).
- **Rank/select (`rank-select`)**: build, query, and inspect bitvector rank/select indexes. See [`schemas/rank_select.md`](schemas/rank_select.md).

Shared behavior for `--load-mode mmap|ram`, `--validation-mode quick|full`, terminal color (`NO_COLOR=1`), CPU-profile checks, and exit codes is documented in [`schemas/common.md`](schemas/common.md).

## Build from source

Building from a checkout requires a C++20 compiler, CMake 3.23 or later, and Git. CMake fetches dependencies, including the matching Pixie core tag:

```sh
cmake --preset release
cmake --build --preset release -j 2
ctest --preset release
cmake --install build/release --prefix "$HOME/.local"
```

Set `PIXIE_SOURCE_DIR` to an absolute local Pixie checkout path for development builds. Linux x86-64 builds default to SSE2; pass `-DPIXIE_CPU_PROFILE=sse2|avx2|x86-64-v3|avx512-full` at configure time to target a specific profile, or leave it empty to use custom compiler flags.

To build the optional archive benchmark comparison tool (requires `zstd`), use the `benchmarks` preset and see [`src/benchmarks`](src/benchmarks/README.md).

## License

[Apache-2.0](LICENSE).
