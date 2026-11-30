#!/bin/sh
set -eu

bench=${1:?benchmark executable path is required}
pixie=${2:?pixie executable path is required}
test_dir=$(mktemp -d)
trap 'rm -rf "$test_dir"' EXIT HUP INT TERM

mkdir "$test_dir/corpus"
printf 'zero\none\ntwo\n' >"$test_dir/corpus/alpha.txt"
printf '0123456789abcdef' >"$test_dir/corpus/binary.dat"
ln -s alpha.txt "$test_dir/corpus/link"
printf 'alpha.txt\0binary.dat\0link\0' >"$test_dir/manifest.nul"

"$bench" zstd build \
  --root "$test_dir/corpus" \
  --manifest "$test_dir/manifest.nul" \
  --output "$test_dir/archive.zra" \
  --level 3 \
  --block-size 8 >"$test_dir/build.json"

"$bench" zstd inspect "$test_dir/archive.zra" >"$test_dir/inspect.json"
grep '"files": 3' "$test_dir/inspect.json" >/dev/null
grep '"block_size": 8' "$test_dir/inspect.json" >/dev/null

"$bench" zstd extract-bytes "$test_dir/archive.zra" alpha.txt 5 12 \
  >"$test_dir/actual-bytes"
printf 'one\ntwo' >"$test_dir/expected-bytes"
cmp "$test_dir/expected-bytes" "$test_dir/actual-bytes"

"$bench" zstd extract-lines "$test_dir/archive.zra" alpha.txt 1 3 \
  >"$test_dir/actual-lines"
printf 'one\ntwo\n' >"$test_dir/expected-lines"
cmp "$test_dir/expected-lines" "$test_dir/actual-lines"

"$bench" zstd extract-bytes "$test_dir/archive.zra" link 0 9 \
  >"$test_dir/actual-link"
printf 'alpha.txt' >"$test_dir/expected-link"
cmp "$test_dir/expected-link" "$test_dir/actual-link"

"$pixie" archive build \
  --root "$test_dir/corpus" \
  --files "$test_dir/manifest.nul" \
  --files-format nul \
  --output "$test_dir/archive.pixar" \
  --build-type huffman

"$bench" read-lines \
  --root "$test_dir/corpus" \
  --pixie "$test_dir/archive.pixar" \
  --zstd "$test_dir/archive.zra" \
  --queries 1 \
  --lines 1 \
  --repetitions 1 \
  >"$test_dir/read-lines.json"
grep '"raw_full_file_scan"' "$test_dir/read-lines.json" >/dev/null
grep '"pixie_huffman"' "$test_dir/read-lines.json" >/dev/null
grep '"zstd_blocked_l3"' "$test_dir/read-lines.json" >/dev/null
