#!/bin/bash
# Lo stesso benchmark di tools/bench.sh, ma sulla scheda vera (ESP32-S3-Touch-LCD-1.47):
# compila la build di prova per la scheda (Wi-Fi, copione interno), la carica dalla USB-C,
# legge la console e stampa la tabella per scena e la velocita' della memoria.
#   tools/bench-board.sh PORTA          (per esempio /dev/cu.usbmodem1101)
# Per le scene di Music, Video e Photos la microSD deve contenere media/sd (FAT32).
# ATTENZIONE: sovrascrive il firmware della scheda (quello di fabbrica si ricarica da ref/).
set -euo pipefail
cd "$(dirname "$0")/.."
port="${1:?porta seriale della scheda, per esempio /dev/cu.usbmodem1101}"
. tools/idfenv.sh >/dev/null
b=os/build-board-bench
mkdir -p "$b" run
idf.py -C os -B "$b" -D SDKCONFIG="$PWD/$b/sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.board" \
    -D NUCLEO_AUTOPILOT=1 -p "$port" flash
log=run/bench-board.txt
python - "$port" "$log" <<'PY'
import sys, time, serial
port, log = sys.argv[1], sys.argv[2]
s = serial.Serial(port, 115200, timeout=0.5)
s.dtr = False; s.rts = True; time.sleep(0.1); s.rts = False   # reset della scheda
out, t_end = open(log, "w"), time.time() + 240
while time.time() < t_end:
    line = s.readline().decode(errors="replace")
    if not line:
        continue
    out.write(line); out.flush()
    if "memoria:" in line or "pilota:" in line and ("risultati" in line or "|" not in line):
        print(line.rstrip())
    if "pilota: fine" in line:
        break
PY
echo "Log completo in $log"
