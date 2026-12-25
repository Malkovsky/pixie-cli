# Common conventions

This document describes behavior shared across `pixie-cli` command families: JSONL framing, artifact serialization, loading and validation modes, output formatting, CPU-profile diagnostics, and exit codes.

## JSON Lines (JSONL) queries and output

Query commands read one JSON object per line from stdin (or from a query file where supported) and write one JSON object per query to stdout. Diagnostics are written to stderr. [Decision forest prediction](forest.md#rows-and-scores) uses feature rows and score arrays instead. [MCP serving](forest.md#mcp-over-stdio) uses JSON-RPC over stdio.

- Blank query lines are ignored.
- Malformed JSON records, unknown fields, and out-of-domain queries fail immediately.
- Query and comparison commands emit JSONL by default.
- Inspection commands emit pretty-printed JSON by default.
- Pass `--format text` for simple line-oriented output where supported.

## Serialized artifacts

`build` (and `tree convert`) writes Pixie's native serialized format directly to a named, seekable file.

- Artifact output cannot be stdout because Pixie's framing requires backpatching.
- The CLI accepts exactly one artifact per index file and rejects trailing bytes.
- Successful output is closed without calling `fsync()`.
- Rank/select and RMQ artifacts exclude their original source; supply the same `--data` again when loading them.
- Wavelet-tree, archive, and tree artifacts are self-contained and need no external source file.

## Loading and validation modes

`--load-mode` controls only the serialized index artifact, not textual `--data` inputs.

- `--load-mode mmap` (default): requires a named index file. For `rank-select`, `wavelet-tree`, `archive`, and supported tree formats, it retains zero-copy views of mapped metadata and lets the OS fault pages on demand. RMQ metadata is always copied into RAM while loading.
- `--load-mode ram`: buffers the complete artifact, supports `--index -`, and restores owning `rank-select` metadata. Wavelet trees retain a view into the owned buffer.

`--validation-mode` controls how thoroughly an artifact is checked when loaded:

- `--validation-mode quick` (default): runs structural safety checks without checking every source-derived field.
- `--validation-mode full`: for `rank-select` and `rmq`, also checks metadata against `--data` (note that this does not prove source identity, because different value arrays can produce the same index metadata). For `wavelet-tree`, checks all embedded node bitvectors and topology. For `archive`, reconstructs content to check path ordering, file layout, text classification, and line metadata.

Binary inspection commands accept `--load-mode mmap|ram` and default to `mmap`.

## Terminal color and CPU profiles

Tree diagrams, help output, and CPU-profile messages use color on interactive terminals. Set `NO_COLOR=1` to disable color. Redirected output and JSONL results always use plain text.

`pixie --help` prints a warning when a higher CPU profile is available for the host. A binary built for an unsupported CPU profile prints the compatible profile name and exits with status `4` before running commands.

## Exit codes

| Code | Meaning |
| ---: | --- |
| `0` | Success |
| `1` | Comparison mismatch |
| `2` | Command-line usage error |
| `3` | Input, JSONL, schema, or domain error |
| `4` | Pixie construction or execution failure |
