#!/bin/sh
# qbt.sh ELF [cmd...] : backtrace di tutti i core da QEMU in ascolto su :1234
# GDB per Xtensa installato da ESP-IDF (~/.espressif), il piu' recente
gdbdir="$(ls -d "$HOME"/.espressif/tools/xtensa-esp-elf-gdb/*/xtensa-esp-elf-gdb 2>/dev/null | tail -1)"
export XTENSA_GNU_CONFIG="$gdbdir/lib/xtensa_esp32s3.so"
elf=$1; shift
"$gdbdir/bin/xtensa-esp-elf-gdb-no-python" -q -batch -nx "$elf" -ex "target remote :1234" -ex "info threads" -ex "thread apply all bt 15" "$@" 2>&1 | grep -v "^warning"
