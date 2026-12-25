# Decision forests

`pixie decision-forest` converts exported forests to Pixie archives and scores rows in batches or through an MCP server without loading a training framework. Build with `PIXIE_SOURCE_DIR` set to an absolute path to a core checkout containing `pixie/decision_tree/model.h`. The pinned release does not provide this command.

For example, this one-feature CatBoost tree returns -1 on the left and 3 on the right:

```sh
cat > stump.json <<'JSON'
{"features_info":{"float_features":[{"feature_index":0,"flat_feature_index":0}]},
 "trees":[{"split":{"split_type":"FloatFeature","float_feature_index":0,"border":1},
           "left":{"value":-1},"right":{"value":3}}]}
JSON
pixie decision-forest convert --model stump.json --source catboost --output stump.px
printf '[1]\n[2]\n' | pixie decision-forest predict --model stump.px
```

```jsonl
[-1]
[3]
```

## Models and archives

All three commands require a model filename, either positional or via `--model FILE`. The default `--source pixie` reads exactly one native archive, validates its framing and rejects trailing bytes. The loaded model owns its data. Select an external format explicitly:

| `--source` | Input |
| --- | --- |
| `lightgbm` | Native v3/v4 text, including categorical bitmaps. Linear leaves and missing rules that cannot be represented exactly are rejected. |
| `xgboost` | Saved-model JSON (`gbtree` or `dart`), not a tree dump. Category recoding is unsupported. |
| `catboost` | JSON with numeric features, symmetric or asymmetric trees. Categorical, CTR, text and embedding pipelines are unsupported. |

`--optimization balanced` (default) allows auxiliary indexes for short batches. `throughput` skips them. Use `scalar` for general vector leaves or models beyond packed engine limits. The execution policy is independent of the archive format.

`--fuse-weights` folds separate tree weights into leaves. This is the default for external models. `--no-fuse-weights` keeps exported leaves and weights separate. A native archive retains its stored state unless overridden. A fused model cannot be unfused. Neither mode reverses training-time shrinkage already present in the leaves.

`decision-forest convert` requires `--output FILE`, a named seekable destination. `--archive logical` is the default. `--archive throughput` and `--archive balanced` select optimized native archives. `--no-metadata` omits optional data such as feature names and source information. It does not change dense scores.

## Rows and scores

`decision-forest predict` reads `--input FILE` and writes `--output FILE`. Both default to `-` for stdin and stdout respectively. The single-threaded scorer processes `--batch-size N` rows at a time (positive integer, default 1024) and preserves input order. Named regular files use buffered writes. Stdout and pipes flush after each batch, so use `--batch-size 1` for immediate streaming output.

Rows must contain exactly the model's feature count in original column order. Use numeric category IDs, not labels. No column reordering or dictionary inference occurs. LightGBM uses float64 comparisons. XGBoost and CatBoost use float32 comparisons. Choose `--input-format`:

* `jsonl` (default): one array per line, e.g. `[1,0,null]`. `null` represents NaN. Sparse rows use exactly `{"indices":[0,2],"values":[0,null]}` with equal-length arrays and strictly increasing zero-based indices. Omitted entries default to NaN for XGBoost and zero for LightGBM. `--sparse-default nan|zero` overrides this and is required for other sources or unavailable source metadata. Explicit zeros and NaNs are retained.
* `csv`: one unquoted comma-separated numeric row per line. Use `NaN` for missing values. By default there is no header. `--validate-input` requires a CSV header that matches the stored feature names in order. Missing name metadata is an error.
* `npy`: a single 2-D C-order NumPy array, versions 1.0 through 3.0, with a standard single-quoted header of at most 64 KiB. Supported types are little-endian float32/64 and signed or unsigned integers of 1, 2, 4 or 8 bytes. Numeric inputs pass through double before conversion to model precision.

`--tree-limit K` selects the first K physical trees in source order, independent of boosting rounds. The default selects all trees. Aggregate predictions are raw double scores: bias plus scale times the weighted sum, without renormalization or objective transformations. K = 0 returns bias. `--accumulation fast|accurate` selects aggregate summation (default `fast`).

`--per-tree` returns the concatenated leaf vectors in source order, without global scale or bias. Separate weights are not applied. K = 0 produces zero columns. `--accumulation` cannot be combined with `--per-tree`.

`--output-format jsonl` (default) emits one numeric array per row, even for one score. Nonfinite JSON scores are rejected. `--output-format npy` writes a 2-D C-order float64 matrix. With text input this requires a named seekable output file to fill in the row count at EOF. With NumPy input the row count is known and stdout is supported.

Diagnostics go to stderr. Invalid options return 2, invalid models and rows return 3, and runtime failures return 4. Data rows are numbered from 1, excluding any CSV header. Discard partial output on failure: earlier batches can already have been written.

## MCP over stdio

Run `pixie decision-forest serve --mcp --model FILE [--source FORMAT]` to serve one model for the lifetime of the process. Send one JSON-RPC 2.0 message per line on stdin and read replies on stdout. Close stdin to end the session.

Start with `initialize` and check the returned `protocolVersion`. Supported versions are `2025-11-25`, `2025-06-18`, `2025-03-26` and `2024-11-05`. Send `notifications/initialized` after initialization. This notification has no reply. Use `ping` to check the connection, `tools/list` to discover input schemas and `tools/call` to invoke a tool.

For example, with the archive above:

```sh
pixie decision-forest serve --mcp --model stump.px <<'JSONL'
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"example","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"predict","arguments":{"rows":[[1],[2]]}}}
JSONL
```

In reply `2`, `result.structuredContent.scores` is `[[-1],[3]]`. All supported versions return the successful tool payload as JSON encoded in `result.content[0].text`. Versions `2025-06-18` and later also return that object directly in `result.structuredContent`.

| Tool | `params.arguments` | Result |
| --- | --- | --- |
| `model_schema` | `{}` | Describes the loaded model and its inputs. |
| `validate_input` | `rows` | `valid: true` for accepted input. |
| `predict` | `rows`, optional integer `tree_limit` and `accumulation` (`fast` or `accurate`) | `scores` contains one raw score vector per row. |
| `predict_per_tree` | `rows`, optional integer `tree_limit` | `scores` contains one concatenated leaf vector per row. |

Each entry in `rows` is a dense array in feature order. When the model has feature names, a row can instead be an object with exactly those keys, for example `{"x":1,"y":null}` for features `x` and `y`. Values are numbers or `null` for NaN. Tree limits and scores follow the [batch scoring rules](#rows-and-scores).

Keep each request line within 1 MiB. Each call accepts at most 1,024 rows and can return at most 65,536 individual scores across all rows. Split larger batches across calls. Invalid rows produce a tool result with `isError: true`. An unknown tool produces a JSON-RPC error with code `-32602`.

## Reference tests

The in-process tests include small self-contained model examples. To also compare exported models with precomputed raw scores, set `PIXIE_FOREST_MANIFEST` when running CTest. The JSON manifest contains a `cases` array. Each case supplies `framework` (an external source above), `model` (path relative to the manifest), `rows` and `raw` (2-D arrays), and `atol` (absolute tolerance). Tests read the exports and never invoke training libraries.
