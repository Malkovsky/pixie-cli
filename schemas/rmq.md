# RMQ (`rmq`)

## Input format

RMQ input is whitespace-delimited signed 64-bit decimal integers, parsed into RAM. Query ranges are zero-based and half-open `[left, right)`.

## Implementations

- `sparse-table`
- `segment-tree`
- `hybrid-btree` (default for direct queries)
- `cartesian-rmm`
- `cartesian-hybrid-btree` (default when `--index` is given; the only implementation that currently supports serialization)
- `cartesian-btree`

## Commands

- `pixie rmq build --data FILE --output FILE`
- `pixie rmq query --data FILE [--index FILE] [--implementation NAME] [--load-mode mmap|ram] [--validation-mode quick|full] [--format jsonl|text]`
- `pixie rmq inspect ARCHIVE [--load-mode mmap|ram] [--format json|text]`
- `pixie rmq compare --data FILE --implementation NAME [--implementation NAME ...]`

RMQ artifacts exclude their source values, so `--data` is required when querying with `--index`.

`rmq inspect` validates archive structure without reading source values. Loading with `rmq query --validation-mode full` also checks source-derived metadata against `--data` (different value arrays can still produce identical index metadata).

`rmq compare` checks each explicitly requested implementation against a local naive oracle.

## Query schema

Each JSONL query record applies one operation to a non-empty `ranges` array of `[left, right]` two-element arrays, and returns a `result` array in the same order:

- `op`: `"arg_min"` (default when omitted; returns minimum positions) or `"min"` (returns minimum values).
- `ranges`: non-empty array of `[left, right]` half-open integer intervals.
- `id`: optional identifier echoed into the result.

## Example

```sh
printf '7 2 2 -1 5\n' > values.txt

printf '%s\n' \
  '{"id":"positions","ranges":[[1,3],[0,5]]}' \
  '{"op":"min","ranges":[[0,5],[1,3]]}' |
  pixie rmq query --data values.txt --implementation hybrid-btree
```

Output:

```json
{"id":"positions","line":1,"op":"arg_min","result":[1,3]}
{"line":2,"op":"min","result":[-1,2]}
```

See [`examples/rmq`](../examples/rmq/README.md) for a runnable 16-value dataset with batched queries.
