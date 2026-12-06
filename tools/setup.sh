#!/bin/bash
# Prepara tutto da zero su un Mac Apple Silicon, senza sudo ne' Homebrew:
#  1. micromamba (tools/bin) e l'ambiente di build di QEMU (tools/env: glib, pixman, SDL2, libslirp...)
#  2. ffmpeg (tools/media), per preparare musica, video e foto con tools/mkmedia.sh
#  3. QEMU di Espressif al commit di riferimento, con esp32s3-lcd147-qemu.patch, compilato in qemu/build
# ESP-IDF v5.5 si installa a parte (guida Espressif): in ~/esp/esp-idf oppure dove indica $IDF_PATH.
#   tools/setup.sh
set -euo pipefail
cd "$(dirname "$0")/.."
QEMU_COMMIT=093b0c343e5457f16ead57d89cf2a75361cf3acf     # espressif/qemu, 2026-11-20
export MAMBA_ROOT_PREFIX="$PWD/tools/mamba"
if [ ! -x tools/bin/micromamba ]; then
    mkdir -p tools/bin
    curl -Ls https://micro.mamba.pm/api/micromamba/osx-arm64/latest | tar -xj -C tools bin/micromamba
fi
[ -d tools/env ] || tools/bin/micromamba create -y -p "$PWD/tools/env" -c conda-forge \
    python=3.12 glib pixman libgcrypt sdl2 libslirp pkg-config ninja meson cmake libiconv gettext zlib dtc ccache pillow
[ -d tools/media ] || tools/bin/micromamba create -y -p "$PWD/tools/media" -c conda-forge ffmpeg lame
[ -d qemu/.git ] || git clone https://github.com/espressif/qemu.git qemu
if ! git -C qemu diff --quiet HEAD 2>/dev/null; then
    echo "qemu/ ha gia' modifiche: la patch non viene riapplicata"
else
    git -C qemu checkout -q "$QEMU_COMMIT"
    git -C qemu apply --whitespace=nowarn ../esp32s3-lcd147-qemu.patch
fi
source env.sh
mkdir -p qemu/build
cd qemu/build
[ -f build.ninja ] || ../configure --target-list=xtensa-softmmu --without-default-features --enable-gcrypt \
    --enable-sdl --enable-cocoa --enable-pixman --enable-slirp --enable-stack-protector --enable-fdt=internal \
    --disable-docs --disable-plugins --enable-debug-info -Ddebug=false --python="$QPROJ/tools/env/bin/python3" \
    --extra-ldflags="-Wl,-rpath,$QPROJ/tools/env/lib" --enable-coreaudio --audio-drv-list=coreaudio
ninja qemu-system-xtensa
echo "Fatto. Firmware: . tools/idfenv.sh && idf.py -C os build; poi ./esp32s3-lcd147 -b touch os/build"
