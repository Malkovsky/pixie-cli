# pixie-cli

`pixie-cli` builds, queries, and saves succinct indexes and file archives with
[Pixie](https://github.com/Malkovsky/pixie).

From this repository, build the `pixie` executable and count the ones in a
bitvector. You need a C++20 compiler, CMake 3.23+ for the presets, Git, and
network access to fetch dependencies. The examples use a POSIX shell.

```sh
cmake --preset release
cmake --build --preset release -j 2

printf '101001\n' > bits.txt
printf '%s\n' '{"op":"rank1","end":6}' |
  build/release/pixie rank-select query --data bits.txt
```

The query prints:

```json
{"line":1,"op":"rank1","result":3}
```

The CLI supports rank/select, six static RMQ implementations, wavelet trees,
ordered succinct trees, and self-contained file archives. Queries use JSON Lines (one JSON object per
line).

## Build and test

CMake fetches the Pixie core tag matching the CLI version.
Set `PIXIE_SOURCE_DIR` to an absolute core checkout path when configuring a development build.
Linux x86-64 builds default to SSE2. To build a specific release profile, pass
`-DPIXIE_CPU_PROFILE=sse2`, `avx2`, `x86-64-v3`, or `avx512-full` at configure time. An empty profile honors custom compiler flags.

Install the Linux x86-64 release with:

```sh
curl -fsSL https://raw.githubusercontent.com/Malkovsky/pixie-cli/v1.2.0/scripts/install.sh | sh -s -- --version v1.2.0
```

The installer checks the machine, verifies the download's SHA-256 checksum, and
installs one executable in a writable `/usr/local/bin` or in `~/.local/bin`.
Use `--version TAG` to pin a CLI release, `--profile sse2` to install for a
portable image, or `PIXIE_CLI_INSTALL_DIR` to choose the destination.
Help displays a warning when a higher profile is available. A binary that
requires an unsupported profile prints the compatible profile and exits with
status 4 before running commands.

Tree diagrams, help, and CPU-profile messages use color on interactive terminals. Set
`NO_COLOR=1` to disable it. Redirected output and JSONL results use plain text.

```sh
ctest --preset release

cmake --install build/release --prefix build/install
build/install/bin/pixie --version
```

The optional archive comparison tool also requires the zstd library. It is a
separate build target and is not installed with the CLI:

```sh
cmake --preset benchmarks
cmake --build --preset benchmarks -j 2
ctest --preset benchmarks
```

See [`src/benchmarks`](src/benchmarks/README.md) for the pinned Linux-kernel
scenario and random-access zstd baseline.

## Serialized indexes

`build` writes Pixie's native serialized metadata directly to a named,
seekable file:

```sh
printf '101001\n' > bits.txt
printf '7 2 2 -1 5\n' > values.txt
printf 'banana' > text.txt

build/release/pixie rank-select build \
  --data bits.txt --output bits.px

build/release/pixie rmq build \
  --data values.txt --output values.px

build/release/pixie wt build \
  --data text.txt --output text.px \
  --input-type utf8 --build-type huffman

printf '%s\n' README.md src/main.cpp |
  build/release/pixie archive build \
    --root . --output repository.px
```

Rank/select and RMQ artifacts exclude their original source.
Supply the same `--data` again when loading them:

```sh
printf '%s\n' '{"ranges":[[0,5]]}' |
  build/release/pixie rmq query \
    --data values.txt --index values.px \
    --load-mode mmap --validation-mode full
```

Wavelet-tree artifacts are self-contained and need no source data:

```sh
printf '%s\n' '{"op":"segment","ranges":[[1,4]]}' |
  build/release/pixie wt query --index text.px
```

`--load-mode mmap` is the default and requires a named `--index` file. For
`rank-select` and `wavelet-tree`, it retains zero-copy views of mapped metadata
and lets the OS fault pages on demand. RMQ metadata is always copied into RAM
while loading. `--load-mode ram` buffers the complete artifact, supports
`--index -`, and restores owning rank/select metadata; wavelet trees retain a
view into the owned buffer.

`--validation-mode quick` is the default. It performs structural safety checks
without checking every source-derived field. For rank/select and RMQ,
`full` additionally checks metadata against `--data`; use it for untrusted or
uncertain artifact/source pairs. Wavelet-tree `full` validation checks all
embedded node bitvectors and topology without an external source.

RMQ archives can be inspected without their source values:

```sh
build/release/pixie rmq inspect values.px
build/release/pixie rmq inspect values.px --format text
build/release/pixie wt inspect text.px
```

RMQ inspection validates the archive structure without reading source values.
Loading with `rmq query --validation-mode full` also checks source-derived
metadata against the supplied values. This does not establish source identity:
different value arrays can produce the same index metadata. Wavelet inspection
performs full validation of its self-contained archive. Binary inspection
accepts `--load-mode mmap|ram` and defaults to mmap. Inspection
emits pretty-printed JSON by default; `--format text` selects line-oriented
output.

Artifact output cannot be stdout because Pixie's format requires backpatching.
The CLI accepts exactly one artifact per index file and rejects trailing bytes.
Among the current RMQ implementations, only `cartesian-hybrid-btree` supports
serialization. It is selected automatically when `--index` is present and no
implementation is specified. RMQ, rank/select, and direct-query textual
`--data` sources are parsed into RAM; `wt build` instead makes a histogram pass
and streams symbols into the index on a second pass. Wavelet input from stdin
is temporarily spooled to disk for replay. `--load-mode` controls only the
serialized index. Successful output is closed but is not made durable with
`fsync()`.

## Repository archives

`pixie archive` stores regular files and symbolic-link targets in one native,
self-contained Pixie artifact. The path table, POSIX mode, entry metadata, and
global byte wavelet tree are serialized together. Paths are sorted for exact
lookup; symlinks are recorded without following them. Directories and special
files are rejected.

Build input is an explicit list of paths relative to `--root`. It is read from
`--files`, or from standard input by default. Newline-delimited paths are the
default; use `--files-format nul` for UTF-8 POSIX path names containing
newlines. Huffman is the default construction type. Keep the output outside
the source directory so later builds do not include their own archive:

```sh
git ls-files -z --cached --others --exclude-standard |
  build/release/pixie archive build \
    --root . --files-format nul --output ../repository.px
```

`extract` returns the full regular file or symlink target when `ranges` is
omitted. With `ranges`, it extracts zero-based half-open LF-delimited line
ranges from UTF-8 regular files. Newline terminators are retained. Results are
always arrays; text is emitted as UTF-8 and binary content as base64, with the
encoding named in each result.

```sh
printf '%s\n' \
  '{"op":"extract","path":"README.md"}' \
  '{"op":"extract","path":"src/application.cpp","ranges":[[0,20],[100,110]]}' |
  build/release/pixie archive query --index ../repository.px

build/release/pixie archive inspect ../repository.px
```

Archive loading uses the same `--load-mode mmap|ram` and
`--validation-mode quick|full` controls as other self-contained indexes.
`mmap` and `quick` are the defaults. Full validation reconstructs content to
check path ordering, file layout, text classification, and line metadata.
Runnable Git and filesystem manifest examples are in
[`examples/archive`](examples/archive/README.md).

## Wavelet tree

Use `wavelet-tree` or its short alias `wt`. Source decoding is selected with
`--input-type utf8|bytes|integers`; the default is `utf8`.

- `utf8` strictly decodes Unicode scalar values and preserves whitespace, NUL,
  and a BOM as ordinary symbols. It does not normalize text.
- `bytes` maps every source byte directly to a symbol in `[0, 256)`.
- `integers` parses whitespace-delimited unsigned 64-bit decimal integers.

`--alphabet-size 0` is the default and infers `max(symbol) + 1` during the same
source scan. A positive value validates every symbol against that bound.
Sparse, high-valued symbols can therefore create large indexes. Choose
`--build-type standard|huffman` to select the construction strategy;
`standard` is the default.

```sh
printf 'banana' > text.txt

printf '%s\n' \
  '{"id":"a-count","op":"rank","symbol":"a","end":6}' \
  '{"op":"select","symbol":"a","rank":2}' \
  '{"op":"segment","ranges":[[1,4],[0,2]]}' |
  build/release/pixie wt query --data text.txt
```

The `symbol` field accepts either an unsigned integer or a UTF-8 string
containing exactly one Unicode code point. It does not normalize text or treat
grapheme clusters as single symbols.

Segments use numeric symbols by default, so UTF-8 characters are reported as
Unicode code points:

```json
{"id":"a-count","line":1,"op":"rank","result":3}
{"line":2,"op":"select","result":3}
{"line":3,"op":"segment","result":[[97,110,97],[98,97]]}
```

`rank` counts a symbol in `[0, end)`. `select` uses a one-based occurrence rank
and returns a zero-based position. `segment` requires a non-empty `ranges` list
and reconstructs each zero-based half-open interval `[left, right)` in order.
An individual range may be empty. The optional `id` is copied to the result.

Add `separator` to address records between occurrences of a symbol instead of
individual symbol positions. The separator accepts the same integer or
one-code-point UTF-8 representation as `symbol`. Separators are retained in the
result, and a trailing separator does not create an extra record. For example,
this extracts two ranges of source lines:

```sh
printf 'first\nsecond\nthird\n' > lines.txt
build/release/pixie wt build --data lines.txt --output lines.px

printf '%s\n' \
  '{"op":"segment","separator":"\n","ranges":[[0,2],[2,3]]}' |
  build/release/pixie wt query \
    --index lines.px --output-type utf8
```

Use `--output-type utf8` to return reconstructed segments as JSON strings:

```sh
printf '%s\n' '{"op":"segment","ranges":[[1,4],[0,2]]}' |
  build/release/pixie wt query --index text.px --output-type utf8
```

```json
{"line":1,"op":"segment","result":["ana","ba"]}
```

UTF-8 output rejects integer or byte sequences containing values that are not
Unicode scalar values. `--output-type integers` remains the default.

## Rank/select

Rank/select data is text containing `0` and `1`; ASCII whitespace is ignored.
Bits are packed into 64-bit words in Pixie's LSB-first order.

```sh
printf '101001\n' > bits.txt

printf '%s\n' \
  '{"id":"r","op":"rank1","end":6}' \
  '{"id":"s","op":"select0","rank":3}' |
  build/release/pixie rank-select query --data bits.txt
```

The output is one JSON object per query:

```json
{"id":"r","line":1,"op":"rank1","result":3}
{"id":"s","line":2,"op":"select0","result":4}
```

Available operations are:

| Operation | Fields | Semantics |
| --- | --- | --- |
| `access` | `position` | Read the bit at a zero-based position. |
| `rank1` | `end` | Count ones in `[0, end)`. |
| `rank0` | `end` | Count zeroes in `[0, end)`. |
| `select1` | `rank` | Position of a one-based one-bit occurrence. |
| `select0` | `rank` | Position of a one-based zero-bit occurrence. |

Use `--select-support none|select1|select0|both` to control newly constructed
select metadata. The default is `both`; a loaded artifact carries its own
configuration.

## RMQ

RMQ input is whitespace-delimited signed 64-bit decimal integers. Query ranges
are zero-based and half-open.

```sh
printf '7 2 2 -1 5\n' > values.txt

printf '%s\n' \
  '{"id":"positions","ranges":[[1,3],[0,5]]}' \
  '{"op":"min","ranges":[[0,5],[1,3]]}' |
  build/release/pixie rmq query --data values.txt \
    --implementation hybrid-btree
```

Each RMQ query record applies one operation to a non-empty `ranges` array.
Every range is a two-element `[left, right]` array, and the result is an array
in the same order. The `op` field may be `arg_min`, which returns minimum
positions, or `min`, which returns minimum values. Omitting `op` selects
`arg_min`.

The example produces:

```json
{"id":"positions","line":1,"op":"arg_min","result":[1,3]}
{"line":2,"op":"min","result":[-1,2]}
```

The implementation names are:

- `sparse-table`
- `segment-tree`
- `hybrid-btree` (default)
- `cartesian-rmm`
- `cartesian-hybrid-btree`
- `cartesian-btree`

A runnable 16-value dataset with batched `arg_min` and `min` queries is in
[`examples/rmq`](examples/rmq/README.md).

## Inspect and compare

`rank-select inspect` constructs an index from source text and reports its
logical and auxiliary sizes. RMQ and wavelet inspection read serialized
archives directly:

```sh
build/release/pixie rank-select inspect --data bits.txt
build/release/pixie rmq inspect values.px
build/release/pixie wt inspect text.px
```

`compare` checks every requested implementation against a straightforward
local oracle. Implementations are always explicit:

```sh
printf '%s\n' '{"ranges":[[0,5]]}' |
  build/release/pixie rmq compare --data values.txt \
    --implementation hybrid-btree \
    --implementation cartesian-rmm
```

Query and comparison commands emit JSONL by default. Inspection commands emit
pretty-printed JSON. Use `--format text` for simple line-oriented output. Blank
query lines are ignored; malformed records, unknown fields, and out-of-domain
queries fail immediately.

Wavelet comparison selects one or more construction strategies explicitly:

```sh
printf '%s\n' '{"op":"rank","symbol":"a","end":6}' |
  build/release/pixie wt compare --data text.txt \
    --build-type standard --build-type huffman
```

## Exit codes

| Code | Meaning |
| ---: | --- |
| `0` | Success |
| `1` | Comparison mismatch |
| `2` | Command-line usage error |
| `3` | Input, JSONL, schema, or domain error |
| `4` | Pixie construction or execution failure |

Results are written to standard output and diagnostics to standard error.

## License

Apache License 2.0.

## Ordered trees

Convert a JSON document into a succinct tree and a source-number mapping:

```sh
echo '{"parents":[3,3,0]}' | pixie tree convert - --to bp -o nodes.px
echo '{"op":"path","from":2,"to":1}' | pixie tree query nodes.px --permutation nodes.perm.px
```

The answer is `{"result":[2,0,3,1]}`. Input IDs are consecutive from zero.
The JSON object has exactly one of these fields:

| Example input for the same tree | Meaning | Sibling order |
| --- | --- | --- |
| `{"children":[[2],[],[],[0,1]]}` | Row i lists the children of node i. A leaf has an empty row. | Order in each row |
| `{"parents":[3,3,0]}` | Entry i is the parent of node i. The last node is the root. | Ascending child ID |
| `{"edges":[[3,0],[3,1],[0,2]]}` | Each pair is [parent, child]. The root is inferred. | Input order for each parent |

An empty children array represents an empty tree. An empty parents or edges
array represents a single root. Construction checks reachability, edge endpoints
and unique parentage.

`tree convert INPUT --to bp|dfuds|louds|fc -o OUTPUT` accepts JSON or a Pixie
tree artifact. The mandatory sidecar defaults to `OUTPUT_STEM.perm.px`.
Use `--permutation-out PATH` to name it and `--source-permutation PATH` to
compose an earlier numbering. Entry d in the output mapping is the input ID
of destination node d.

`tree query INPUT [--queries FILE]` reads JSONL from the file or stdin and
emits one answer per query. Passing `--permutation PATH` applies source
numbering to every input and result. An optional integer or string `id` is
echoed. Supported operations are `size`, `root`, `parent(node)`,
`degree(node)`, `child(node,index)`, `children(node)` and `path(from,to)`.
Child indices are zero-based. Empty roots and root parents return null.

`tree inspect INPUT` reports the signature, format version, artifact length
and node or permutation entry count. Binary tree commands accept
`--load-mode mmap|ram`, defaulting to mmap. A query loads its tree once.

`tree print` shows one level per line and preserves sibling order. To display
the original node IDs from the example above, run:

```sh
pixie tree print nodes.px --permutation nodes.perm.px
```

```text
 3
┌┴─┐
0  1
│
2
```

`tree draw` writes Graphviz DOT to stdout. To render an SVG with Graphviz:

```sh
pixie tree draw nodes.px --permutation nodes.perm.px | dot -Tsvg > nodes.svg
```

Both commands accept `--root ID` to start at a subtree and `--max-nodes N`
to set the display limit (default 50). They select nodes breadth-first and
show `...` under each parent with omitted children. With `--permutation`,
the root argument and displayed labels both use original IDs.

Use `--cache-size 64KiB` on `tree convert`, `tree query`, `tree print`, or `tree draw` to
set the retained traversal cache budget for that invocation. Bare integers
are bytes, `KB` and `MB` use powers of 1000, and `KiB` and `MiB` use powers
of 1024. A zero budget disables retention. A query stream shares one context.
