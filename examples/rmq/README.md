# RMQ example

The dataset contains 16 signed integers:

```text
index:  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14 15
value:  5  2  7  1  6  3  4  8  8  4  3  6  1  7  2  5
```

It mirrors the eight-value example `[5, 2, 7, 1, 6, 3, 4, 8]` from
Pixie's *Extremely Fast and Succinct RMQ* note. The repeated minimum also
demonstrates that `arg_min` returns the first minimum in a range.

From the repository root, run all queries directly from their JSONL file:

```sh
build/release/pixie rmq query \
  --data examples/rmq/values.txt \
  --queries examples/rmq/queries.jsonl
```

The result should match `expected.jsonl`. Query ranges are zero-based and
half-open. Each line can contain several ranges; omitting `op` selects
`arg_min`, while `"op":"min"` returns values instead of positions.

The same queries can be piped through standard input:

```sh
build/release/pixie rmq query --data examples/rmq/values.txt \
  < examples/rmq/queries.jsonl
```

Build and load a serialized index:

```sh
build/release/pixie rmq build \
  --data examples/rmq/values.txt \
  --output /tmp/pixie-rmq-example.pixie

build/release/pixie rmq inspect /tmp/pixie-rmq-example.pixie --format text

build/release/pixie rmq query \
  --data examples/rmq/values.txt \
  --queries examples/rmq/queries.jsonl \
  --index /tmp/pixie-rmq-example.pixie \
  --validation-mode full
```

Compare two implementations against the local oracle:

```sh
build/release/pixie rmq compare \
  --data examples/rmq/values.txt \
  --queries examples/rmq/queries.jsonl \
  --implementation hybrid-btree \
  --implementation cartesian-hybrid-btree
```
