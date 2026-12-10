#!/bin/bash
# La memoria di uno script sulla scheda, stimata sul Mac: tools/nscript/mem.sh FILE.js...
set -e
here="$(cd "$(dirname "$0")" && pwd)"
out="${TMPDIR:-/tmp}/nscript_mem"
clang -std=gnu17 -O1 -w "$here/mem.c" "$here/../../os/main/nscript.c" -lm -o "$out"
for f in "$@"; do "$out" "$f"; done
