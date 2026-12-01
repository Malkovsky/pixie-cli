# Repository archive (`archive`)

`pixie archive` stores regular files and symbolic-link targets in one native, self-contained Pixie artifact containing the sorted path table, POSIX modes, entry metadata, and a global byte wavelet tree. Symlinks are recorded without following them. Directories and special files are rejected.

## Commands

- `pixie archive build --root DIR --output FILE [--files FILE] [--files-format newline|nul] [--build-type huffman|standard]`
- `pixie archive query --index FILE [--load-mode mmap|ram] [--validation-mode quick|full] [--format jsonl|text]`
- `pixie archive inspect ARCHIVE [--load-mode mmap|ram] [--format json|text]`

Build input is an explicit list of paths relative to `--root`, read from `--files` or stdin by default. `--files-format newline` is the default; use `--files-format nul` for UTF-8 POSIX path names containing newlines. `huffman` is the default build type. Place `--output` outside `--root` so subsequent builds do not include the archive itself.

## Query schema

Each JSONL query object supports:

- `op`: `"extract"`
- `path`: exact archive-relative path string
- `ranges`: optional list of zero-based half-open LF-delimited line intervals `[left, right)` for UTF-8 regular files. When omitted, `extract` returns the full regular file or symlink target.
- `id`: optional identifier echoed into the result.

Newline terminators are retained. Results are always arrays. Text content is emitted as UTF-8 and binary content as base64, with the encoding named in each result.

## Example

```sh
git ls-files -z --cached --others --exclude-standard |
  pixie archive build --root . --files-format nul --output ../repository.px

printf '%s\n' \
  '{"op":"extract","path":"README.md"}' \
  '{"op":"extract","path":"src/application.cpp","ranges":[[0,20],[100,110]]}' |
  pixie archive query --index ../repository.px

pixie archive inspect ../repository.px
```

See [`examples/archive`](../examples/archive/README.md) for runnable Git and filesystem manifest scripts.
