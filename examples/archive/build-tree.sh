#!/usr/bin/env sh
set -eu

root=${1:-.}
output=${2:-repository.pixie}
pixie_bin=${PIXIE_BIN:-pixie}

(cd "$root" && find . \( -type f -o -type l \) -print0) |
  "$pixie_bin" archive build --root "$root" --files-format nul \
    --output "$output"
