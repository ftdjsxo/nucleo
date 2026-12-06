#!/bin/bash
# Prova di carico ripetibile di Nucleo: avvio, fling della home, apertura/chiusura
# di un'app, centro di controllo, app Glyph a schermo intero. Stampa le statistiche.
#   tools/stress.sh [--window] [--cpu-mhz N] [--bench] [cartella screenshot]
# Gira come istanza "prova": non tocca un emulatore gia' aperto.
cd "$(dirname "$0")/.."
. tools/idfenv.sh
mhz=""; shots=""; display="--headless"
while [ $# -gt 0 ]; do
    case "$1" in --window) display="--mute"; shift ;; --cpu-mhz) mhz="$mhz --cpu-mhz $2"; shift 2 ;; --bench) mhz="$mhz --bench"; shift ;; *) shots="$1"; shift ;; esac
done
S=state/qmp-esp32s3-touch-lcd147-prova.sock
C() { python3 tools/boardctl.py $S "$@"; }
shot() { [ -n "$shots" ] && C screenshot "$shots/$1.png"; }
log=run/stress.txt
./tools/tmo 75 ./esp32s3-lcd147 $display --instance prova --fresh -b touch $mhz os/build < /dev/null > $log 2>&1 &
sleep 12; C swipe 86 300 86 100 300; sleep 1.5   # sblocco
shot 01-home
C swipe 86 280 86 60 140; sleep 0.25; shot 02-fling; sleep 2
C swipe 86 60 86 300 120; sleep 2
C swipe 86 300 86 40 1500; sleep 1.2       # in fondo alla home: Settings in basso a sinistra
C touch 45 270; sleep 0.18; shot 03-opening; sleep 1.2; shot 04-settings
C swipe 86 316 86 120 260; sleep 0.2; shot 05-closing; sleep 1.5
C swipe 86 4 86 200 220; sleep 0.25; shot 06-cc-opening; sleep 1; shot 07-cc
C touch 45 130; sleep 0.6; C swipe 120 290 120 40 180; sleep 1.5
C touch 127 120; sleep 1.5
C touch 40 80 60; C swipe 30 150 150 250 500; C touch 130 60 60; sleep 0.4; shot 08-glyph; sleep 2
C swipe 86 316 86 100 220; sleep 1.5; shot 09-home
C quit
wait
grep "nucleo: fps" $log
