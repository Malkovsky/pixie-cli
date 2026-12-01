# AGENTS.md - pixie-cli

## Project

`pixie-cli` is a compiled C++20 developer/research application for Pixie. It is
not part of Pixie's header-only library and must consume only Pixie's public
family contracts and concrete implementation catalogs.

## Architecture

- `include/pixie_cli/` contains the small testable application interface.
- `src/application.cpp` owns argument parsing, input normalization, JSONL
  validation, family dispatch, output, and exit-code mapping.
- `src/main.cpp` only connects the application to the process standard streams.
- `src/tests/` contains Google Test unit and in-process command tests.

The command is stateless: construct or load an index over text source data,
process a query stream, then exit. Keep source buffers and mmap owners alive
for every non-owning Pixie index. Serialized commands use Pixie's native format
directly; do not wrap it in a CLI-specific container format.

## Dependencies

CMake FetchContent pins Pixie, CLI11, simdjson, and Google Test. Release builds fetch the core tag matching the CLI version. Developers can
select a local checkout with `PIXIE_SOURCE_DIR`. Experimental and third-party Pixie backends remain
disabled.

## Commands and compatibility

- Rank/select, RMQ, wavelet-tree, archive, and ordered trees are the CLI families.
- JSONL fields are a public machine interface. Reject unknown fields and update
  tests and the corresponding `schemas/` specification whenever a schema changes.
- Query errors are fail-fast. Preserve exit-code meanings and stdout/stderr
  separation.
- RMQ uses signed 64-bit input and zero-based half-open ranges.
- Rank/select and RMQ artifacts exclude their source and keep `--data`
  required when loading. Wavelet-tree artifacts are self-contained. Use
  `mmap`/`quick` loading defaults and reject trailing artifacts.
- `rmq inspect` takes a serialized archive as its positional argument, performs
  source-free structural validation, and accepts output-format and load-mode options.
- Artifact output requires a named seekable file. Rank/select supports owning
  RAM or zero-copy mmap loading; only `cartesian-hybrid-btree` currently
  supports RMQ serialization, and its deserializer always owns its metadata.
- Compare commands require explicit implementation or wavelet build-type names
  and use local naive oracles rather than Pixie's test-only
  `include/references` tree.

## Documentation routing

- Keep root `README.md` as a short, human-oriented getting-started page. Never
  append sections after `## License`, and do not expand root `README.md` for
  routine flag or schema changes.
- Put JSONL schemas, command reference details, serialization/validation rules,
  and exit codes under `schemas/` (organized by core family name: `rank_select`,
  `rmq`, `wavelet_tree`, `archive`, `tree`, plus `common.md`).
- Keep runnable scenario guides in `examples/*/README.md` and benchmark guides
  in `src/benchmarks/README.md`.

## Build and test

```sh
cmake --preset release
cmake --build --preset release -j
ctest --preset release

cmake --preset asan
cmake --build --preset asan -j
ctest --preset asan
```

Run `clang-format` using the repository Chromium configuration before
committing. Test loaders, query schemas, boundary semantics, all stable RMQ
implementations, both wavelet build types, exit codes, and installed-command
smoke behavior.
