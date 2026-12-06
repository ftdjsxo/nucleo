# Ambiente di build isolato (micromamba) per QEMU ESP32-S3 LCD 1.47
export QPROJ="${QPROJ:-$PWD}"      # da usare dalla radice del repository: source env.sh
export PATH="$QPROJ/tools/env/bin:$PATH"
export PKG_CONFIG_PATH="$QPROJ/tools/env/lib/pkgconfig:$QPROJ/tools/env/share/pkgconfig"
export LIBRARY_PATH="$QPROJ/tools/env/lib"
