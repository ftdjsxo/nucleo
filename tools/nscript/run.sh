#!/bin/bash
# Prove di NucleoScript sul Mac (AddressSanitizer e UndefinedBehaviorSanitizer)
set -e
here="$(cd "$(dirname "$0")" && pwd)"
out="${TMPDIR:-/tmp}/nscript_test"
clang -std=gnu17 -Wall -Wextra -Wno-unused-parameter -g -O1 -fsanitize=address,undefined \
    "$here/test.c" "$here/../../os/main/nscript.c" -lm -o "$out"
"$out"
