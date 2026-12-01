# Wavelet tree (`wavelet-tree` / `wt`)

Use `wavelet-tree` or its short alias `wt`.

## Input and construction options

- `--input-type utf8|bytes|integers` (default: `utf8`):
  - `utf8`: strictly decodes Unicode scalar values and preserves whitespace, NUL, and a BOM as ordinary symbols without normalization.
  - `bytes`: maps every source byte directly to a symbol in `[0, 256)`.
  - `integers`: parses whitespace-delimited unsigned 64-bit decimal integers.
- `--alphabet-size N` (default: `0`): `0` infers `max(symbol) + 1` during the source scan. A positive value validates every symbol against that bound. Sparse, high-valued symbols can create large indexes.
- `--build-type standard|huffman` (default: `standard`): selects the construction strategy.
- `--output-type integers|utf8` (default: `integers`): controls `segment` output. `utf8` returns JSON strings and rejects values that are not valid Unicode scalar values.

`wt build` performs a histogram pass and streams symbols into the index on a second pass. Wavelet input from stdin is temporarily spooled to disk for replay. Direct-query textual `--data` sources are parsed into RAM.

## Commands

- `pixie wt build --data FILE --output FILE [--input-type TYPE] [--alphabet-size N] [--build-type TYPE]`
- `pixie wt query (--data FILE | --index FILE) [--output-type integers|utf8] [--load-mode mmap|ram] [--validation-mode quick|full] [--format jsonl|text]`
- `pixie wt inspect ARCHIVE [--load-mode mmap|ram] [--format json|text]`
- `pixie wt compare --data FILE --build-type TYPE [--build-type TYPE ...]`

Wavelet-tree artifacts are self-contained and need no `--data` when querying or inspecting. `wt inspect` runs full validation of the archive. `wt compare` checks each explicitly requested build type against a local oracle.

## Query schema

The `symbol` and `separator` fields each accept either an unsigned integer or a UTF-8 string containing exactly one Unicode code point (no text normalization or grapheme-cluster grouping). An optional `id` field is copied to the result.

| `op` | Fields | Semantics |
| --- | --- | --- |
| `rank` | `symbol`, `end` | Count occurrences of `symbol` in `[0, end)`. |
| `select` | `symbol`, `rank` | Zero-based position of the one-based `rank`-th occurrence of `symbol`. |
| `segment` | `ranges`, optional `separator` | Reconstruct each zero-based half-open interval `[left, right)` in order. `ranges` must be non-empty; individual ranges may be empty. |

When `separator` is supplied on `segment`, ranges address records between occurrences of `separator` rather than individual symbol positions. Separators are retained in the output, and a trailing separator does not create an extra record.

## Examples

```sh
printf 'banana' > text.txt

printf '%s\n' \
  '{"id":"a-count","op":"rank","symbol":"a","end":6}' \
  '{"op":"select","symbol":"a","rank":2}' \
  '{"op":"segment","ranges":[[1,4],[0,2]]}' |
  pixie wt query --data text.txt
```

Output:

```json
{"id":"a-count","line":1,"op":"rank","result":3}
{"line":2,"op":"select","result":3}
{"line":3,"op":"segment","result":[[97,110,97],[98,97]]}
```

Extracting line ranges with a separator and UTF-8 output:

```sh
printf 'first\nsecond\nthird\n' > lines.txt
pixie wt build --data lines.txt --output lines.px

printf '%s\n' \
  '{"op":"segment","separator":"\n","ranges":[[0,2],[2,3]]}' |
  pixie wt query --index lines.px --output-type utf8
```
