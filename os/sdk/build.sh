#!/bin/bash
# Nucleo SDK - compila un'app: os/sdk/build.sh os/sdk/apps/Text [CARTELLA]  ->  CARTELLA/Text.par
# (di base os/sdk/build; il firmware la chiama da CMake per le app incluse)
# Serve la toolchain di ESP-IDF (. tools/idfenv.sh): xtensa-esp32-elf-gcc.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
app="${1:?cartella della app}"
name="$(basename "$app")"
out="$(mkdir -p "${2:-$here/build}" && cd "${2:-$here/build}" && pwd)"
mkdir -p "$out/$name"
cc=xtensa-esp32-elf-gcc
command -v $cc >/dev/null || { echo "serve la toolchain: . tools/idfenv.sh" >&2; exit 1; }
flags=(-Os -g0 -mlongcalls -mtext-section-literals -ffunction-sections -fdata-sections -fno-common
       -fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-stack-protector
       -Wall -Wextra -Wno-unused-parameter -Werror=implicit-function-declaration -I "$here/include" -DNUCLEO_PAR=1)
# flag in piu' per le prove (per esempio un simulatore al posto di un servizio vero): NUCLEO_SDK_CFLAGS
# shellcheck disable=SC2206
flags+=(${NUCLEO_SDK_CFLAGS:-})
objs=()
for c in "$app"/*.c; do
    o="$out/$name/$(basename "${c%.c}").o"
    $cc "${flags[@]}" -c "$c" -o "$o"
    objs+=("$o")
done
$cc -nostdlib -Wl,-T,"$here/par.ld" -Wl,-q -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-all \
    -Wl,-e,NUIMain "${objs[@]}" -lgcc -o "$out/$name/$name.elf"
python3 "$here/tools/mkpar.py" "$out/$name/$name.elf" "$out/$name.par"
