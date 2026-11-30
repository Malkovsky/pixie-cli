#!/bin/sh
set -eu

fail() { echo "pixie installer: $*" >&2; exit 1; }

version=latest
profile=auto
while [ "$#" -gt 0 ]; do
  case "$1" in
    --profile|--version)
      [ "$#" -ge 2 ] || fail "$1 requires a value"
      case "$1" in
        --profile) profile=$2 ;;
        --version) version=$2 ;;
      esac
      shift 2 ;;
    --help|-h)
      echo 'Usage: install.sh [--version TAG] [--profile auto|sse2|avx2|x86-64-v3|avx512-full]'
      exit 0 ;;
    *) fail "unknown option $1" ;;
  esac
done
case "$(uname -s)-$(uname -m)" in
  Linux-x86_64|Linux-amd64) platform=linux-x86_64 ;;
  *) fail 'prebuilt binaries are available for Linux x86-64' ;;
esac
case "$profile" in auto|sse2|avx2|x86-64-v3|avx512-full) ;; *) fail "unknown profile $profile" ;; esac
base=${PIXIE_CLI_RELEASE_URL:-https://github.com/Malkovsky/pixie-cli/releases}
case "$version" in
  latest) url=$base/latest/download ;;
  ''|*[!A-Za-z0-9._-]*) fail 'invalid release tag' ;;
  *) url=$base/download/$version ;;
esac
dir=${PIXIE_CLI_INSTALL_DIR:-}
if [ -z "$dir" ]; then
  if [ -w /usr/local/bin ]; then dir=/usr/local/bin; else dir=$HOME/.local/bin; fi
fi
mkdir -p "$dir"
work=$(mktemp -d "$dir/.pixie-install.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
fetch() {
  curl -fsSL "$url/$1" -o "$work/$1"
  curl -fsSL "$url/$1.sha256" -o "$work/checksum"
  expected=$(awk 'NR == 1 {print $1}' "$work/checksum")
  actual=$(sha256sum "$work/$1")
  [ "${actual%% *}" = "$expected" ] || fail "checksum mismatch for $1"
  chmod 755 "$work/$1"
}
if [ "$profile" = auto ]; then
  probe=pixie-cpu-$platform
  fetch "$probe"
  profile=$("$work/$probe") || profile=sse2
  case "$profile" in sse2|avx2|x86-64-v3|avx512-full) ;; *) profile=sse2 ;; esac
fi
file=pixie-$platform-$profile
fetch "$file"
mv -fT "$work/$file" "$dir/pixie"
echo "Installed $dir/pixie ($profile)"
