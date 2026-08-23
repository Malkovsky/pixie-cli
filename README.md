# pixie-cli

`pixie-cli` is a C++20 command-line interface for
[Pixie](https://github.com/Malkovsky/pixie). It is intended for developer and
research workflows: load a text dataset, construct an in-memory succinct index,
build or load a serialized index, and query, inspect, or differentially check
it.

The executable is named `pixie`. Version 0.1 supports Pixie's stable
rank/select implementation and six native static RMQ implementations.

## Building the CLI

Pixie and all CLI dependencies are fetched at pinned Git revisions.

```sh
cmake --preset release
cmake --build --preset release -j
ctest --preset release

cmake --install build/release --prefix build/install
build/install/bin/pixie --version
```

The source build uses Pixie's default `-march=native` setting.

## Serialized indexes

`build` writes Pixie's native serialized metadata directly to a named,
seekable file:

```sh
printf '101001\n' > bits.txt
printf '7 2 2 -1 5\n' > values.txt

build/release/pixie rank-select build \
  --data bits.txt --output bits.pixie

build/release/pixie rmq build \
  --data values.txt --output values.pixie
```

The original source is deliberately not embedded in either artifact. Supply
the same `--data` again when loading it:

```sh
printf '%s\n' '{"ranges":[[0,5]]}' |
  build/release/pixie rmq query \
    --data values.txt --index values.pixie \
    --load-mode mmap --validation-mode full
```

`--load-mode mmap` is the default and requires a named `--index` file. For
`rank-select`, it retains zero-copy views of mapped metadata and lets the OS
fault pages on demand. RMQ metadata is always copied into RAM while loading.
`--load-mode ram` buffers the complete artifact, supports `--index -`, and
restores owning rank/select metadata.

`--validation-mode quick` is the default. It performs structural safety checks
without authenticating every source-derived field. `full` additionally checks
all such metadata against `--data`; use it for untrusted or uncertain
artifact/source pairs. Both modes reject a different source length.

RMQ archives can be inspected without their source values:

```sh
build/release/pixie rmq inspect values.pixie
build/release/pixie rmq inspect values.pixie --format text
```

Inspection validates the complete archive structure and reports that source
contents were not validated. Exact source association can only be checked by
loading the archive with `rmq query --validation-mode full`. Inspection emits
pretty-printed JSON by default; `--format text` selects line-oriented output.

Artifact output cannot be stdout because Pixie's format requires backpatching.
The CLI accepts exactly one artifact per index file and rejects trailing bytes.
Among the current RMQ implementations, only `cartesian-hybrid-btree` supports
serialization. It is selected automatically when `--index` is present and no
implementation is specified. The textual `--data` source is still parsed
completely into RAM in every mode; `--load-mode` controls only the serialized
index. Successful output is closed but is not made durable with `fsync()`.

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

The stable native implementation names are:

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
logical and auxiliary sizes. `rmq inspect` instead reads a serialized archive
directly:

```sh
build/release/pixie rank-select inspect --data bits.txt
build/release/pixie rmq inspect values.pixie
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
