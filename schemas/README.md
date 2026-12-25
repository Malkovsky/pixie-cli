# Pixie CLI schemas

This directory documents the JSON Lines (JSONL) query schemas, serialization rules, and command contracts for `pixie-cli`, organized by Pixie data-structure family.

- [Common conventions](common.md): serialization, `--load-mode`, `--validation-mode`, output formatting, color, CPU profiles, and exit codes.
- [Rank/select (`rank-select`)](rank_select.md): bitvector input, `access`/`rank`/`select` JSONL records, inspection, and select support options.
- [RMQ (`rmq`)](rmq.md): integer array input, `arg_min`/`min` JSONL records, implementation catalog, serialization, inspection, and comparison.
- [Wavelet tree (`wavelet-tree` / `wt`)](wavelet_tree.md): input/output decoding, `rank`/`select`/`segment` records, record separators, inspection, and comparison.
- [Repository archive (`archive`)](archive.md): manifest input, self-contained file and symlink storage, `extract` JSONL records, and inspection.
- [Ordered trees (`tree`)](tree.md): JSON tree inputs (`children`, `parents`, `edges`), format conversion, permutation sidecars, query records, printing, Graphviz DOT, and traversal cache budgets.
- [Decision forests (`decision-forest`)](forest.md): external model conversion, native archives, batched raw predictions, per-tree output, and [MCP over stdio](forest.md#mcp-over-stdio).
