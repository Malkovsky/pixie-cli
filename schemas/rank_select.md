# Rank/select (`rank-select`)

## Input format

Rank/select source data is text containing `0` and `1`; ASCII whitespace is ignored. Bits are parsed into RAM and packed into 64-bit words in Pixie's LSB-first order.

## Commands

- `pixie rank-select build --data FILE --output FILE [--select-support MODE]`
- `pixie rank-select query --data FILE [--index FILE] [--select-support MODE] [--load-mode mmap|ram] [--validation-mode quick|full] [--format jsonl|text]`
- `pixie rank-select inspect --data FILE [--select-support MODE] [--format json|text]`

`--select-support none|select1|select0|both` controls newly constructed select metadata. The default is `both`. A loaded artifact carries its own select configuration.

Rank/select artifacts exclude the source bitvector, so `--data` is required when querying with `--index`.

`rank-select inspect` constructs an index from source text and reports its logical and auxiliary sizes.

## Query schema

Each JSONL query object has an `op` field, an optional `id` field echoed into the result, and operation-specific fields:

| `op` | Fields | Semantics |
| --- | --- | --- |
| `access` | `position` | Read the bit at zero-based `position`. |
| `rank1` | `end` | Count ones in `[0, end)`. |
| `rank0` | `end` | Count zeroes in `[0, end)`. |
| `select1` | `rank` | Zero-based position of the one-based `rank`-th one bit. |
| `select0` | `rank` | Zero-based position of the one-based `rank`-th zero bit. |

## Example

```sh
printf '101001\n' > bits.txt

printf '%s\n' \
  '{"id":"r","op":"rank1","end":6}' \
  '{"id":"s","op":"select0","rank":3}' |
  pixie rank-select query --data bits.txt
```

Output:

```json
{"id":"r","line":1,"op":"rank1","result":3}
{"id":"s","line":2,"op":"select0","result":4}
```
