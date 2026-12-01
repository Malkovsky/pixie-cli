# Ordered trees (`tree`)

## JSON input schema

Input node IDs are consecutive integers starting at zero. A JSON tree document contains exactly one of the following fields:

| Example input for the same tree | Meaning | Sibling order |
| --- | --- | --- |
| `{"children":[[2],[],[],[0,1]]}` | Row `i` lists the children of node `i`. A leaf has an empty row. | Order in each row |
| `{"parents":[3,3,0]}` | Entry `i` is the parent of node `i`. The last node is the root. | Ascending child ID |
| `{"edges":[[3,0],[3,1],[0,2]]}` | Each pair is `[parent, child]`. The root is inferred. | Input order for each parent |

An empty `children` array represents an empty tree. An empty `parents` or `edges` array represents a single root node. Construction checks reachability, edge endpoints, and unique parentage.

## Commands

- `pixie tree convert INPUT --to bp|dfuds|louds|fc -o OUTPUT [--permutation-out PATH] [--source-permutation PATH] [--load-mode mmap|ram] [--cache-size SIZE]`
- `pixie tree query INPUT [--queries FILE] [--permutation PATH] [--load-mode mmap|ram] [--cache-size SIZE]`
- `pixie tree inspect INPUT [--load-mode mmap|ram]`
- `pixie tree print INPUT [--permutation PATH] [--root ID] [--max-nodes N] [--load-mode mmap|ram] [--cache-size SIZE]`
- `pixie tree draw INPUT [--permutation PATH] [--root ID] [--max-nodes N] [--load-mode mmap|ram] [--cache-size SIZE]`

`tree convert` accepts JSON (or `-` for stdin) or an existing Pixie tree artifact. It writes a mandatory permutation sidecar defaulting to `OUTPUT_STEM.perm.px`. Entry `d` in the output permutation is the input ID of destination node `d`. Pass `--source-permutation PATH` to compose with an earlier numbering.

`tree inspect` reports the signature, format version, artifact length, and node or permutation entry count.

`tree print` draws one tree level per line in the terminal while preserving sibling order. `tree draw` writes Graphviz DOT to stdout. Both accept `--root ID` to start at a subtree and `--max-nodes N` (default `50`), selecting nodes breadth-first and printing `...` under each parent with omitted children. With `--permutation`, both `--root` and displayed labels use original IDs.

`--cache-size` sets the retained traversal cache budget for an invocation (bare integers are bytes; `KB`/`MB` use powers of 1000; `KiB`/`MiB` use powers of 1024; `0` disables retention). A query stream loads its tree once and shares one traversal context.

## Query schema

`tree query` reads JSONL from `--queries FILE` or stdin and emits one JSON answer per query. Passing `--permutation PATH` applies source numbering to every input node ID and returned node ID. An optional integer or string `id` is echoed.

| `op` | Fields | Semantics |
| --- | --- | --- |
| `size` | none | Number of nodes in the tree. |
| `root` | none | Root node ID, or `null` for an empty tree. |
| `parent` | `node` | Parent of `node`, or `null` for the root. |
| `degree` | `node` | Number of children of `node`. |
| `child` | `node`, `index` | Zero-based `index`-th child of `node`. |
| `children` | `node` | Ordered array of children of `node`. |
| `path` | `from`, `to` | Node IDs along the path from `from` to `to`. |

## Examples

```sh
echo '{"parents":[3,3,0]}' | pixie tree convert - --to bp -o nodes.px
echo '{"op":"path","from":2,"to":1}' | pixie tree query nodes.px --permutation nodes.perm.px
# {"result":[2,0,3,1]}

pixie tree print nodes.px --permutation nodes.perm.px
pixie tree draw nodes.px --permutation nodes.perm.px | dot -Tsvg > nodes.svg
```
