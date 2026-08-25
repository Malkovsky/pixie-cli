#!/usr/bin/env sh
set -eu

root=${1:-.}
output=${2:-repository.pixie}
pixie_bin=${PIXIE_BIN:-pixie}

git -C "$root" ls-files -z --cached --others --exclude-standard |
  "$pixie_bin" archive build --root "$root" --files-format nul \
    --output "$output"
