# Repository archive examples

Build an archive from Git's tracked and unignored files:

```sh
sh examples/archive/build-git.sh . repository.pixie
```

Build from every regular file and symlink below a directory:

```sh
sh examples/archive/build-tree.sh . repository.pixie
```

Set `PIXIE_BIN=build/release/pixie` when `pixie` is not installed. Both
scripts use a NUL-delimited manifest, so UTF-8 paths containing newlines are
unambiguous.

Extract a complete file and two line ranges:

```sh
printf '%s\n' \
  '{"op":"extract","path":"README.md"}' \
  '{"op":"extract","path":"src/application.cpp","ranges":[[0,20],[100,110]]}' |
  pixie archive query --index repository.pixie
```
