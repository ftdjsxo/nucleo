#!/bin/bash
# Prova delle app 3D, Acqua e Piano: gesti scriptati, screenshot, statistiche al
# secondo e audio del buzzer registrato in WAV.
#   tools/apps.sh [--window] [--cpu-mhz N] [--bench] [cartella screenshot]
# --window: nella finestra di QEMU con l'audio sulle casse, a ritmo piu' lento;
#           alla fine l'emulatore resta aperto per provarlo a mano (con --bench si chiude:
#           il tempo virtuale non segue l'orologio, quindi niente audio).
# Gira come istanza separata ("prova", "finestra" con --window): non tocca un emulatore gia' aperto.
cd "$(dirname "$0")/.."
. tools/idfenv.sh
mhz=""; shots=""; window=0
while [ $# -gt 0 ]; do
    case "$1" in --window) window=1; shift ;; --cpu-mhz) mhz="$mhz --cpu-mhz $2"; shift 2 ;; --bench) mhz="$mhz --bench"; shift ;; *) shots="$1"; shift ;; esac
done
inst_name=prova
[ "$window" = 1 ] && inst_name=finestra
S=state/qmp-esp32s3-touch-lcd147-$inst_name.sock
inst="--instance $inst_name"
case "$mhz" in *--bench*) bench=1 ;; *) bench=0 ;; esac
C() { python3 tools/boardctl.py $S "$@"; }
shot() { [ -n "$shots" ] && C screenshot "$shots/$1.png"; }
log=run/apps.txt
if [ "$window" = 1 ]; then
    slow=1.6
    sleep() { command sleep "$(python3 -c "print($1*$slow)")"; }
    [ "$bench" = 1 ] && slow=1 && inst="$inst --mute"
    ./esp32s3-lcd147 --fresh -b touch $inst $mhz os/build < /dev/null > $log 2>&1 &
else
    rm -f run/buzzer.wav
    ./tools/tmo 110 ./esp32s3-lcd147 --headless --fresh -b touch $inst --wav run/buzzer.wav $mhz os/build < /dev/null > $log 2>&1 &
fi
command sleep 12; C swipe 86 300 86 100 300; command sleep 1.5   # sblocco (schermata di blocco)
shot 01-home

# 3D: punti, rotazione con il dito, cambio forma, solido, onde
C touch 45 235; sleep 1.4; shot 02-3d-points
C swipe 40 200 130 230 400; sleep 0.6; shot 03-3d-drag
C touch 86 170; sleep 0.45; shot 04-3d-morph; sleep 1.6
C swipe 150 200 20 205 110; sleep 1.2; shot 05-3d-solid
C touch 86 170; sleep 0.15; shot 06-3d-pulse; sleep 1.0
C swipe 150 200 20 205 110; sleep 1.0
C touch 60 230; sleep 0.5; shot 07-3d-waves; sleep 1.5
C swipe 86 316 86 120 260; sleep 1.5

# Acqua: goccia, scia, ritorno alla calma
C touch 127 235; sleep 1.6; shot 08-water
C touch 70 120 80; sleep 0.3; shot 09-water-drop
C swipe 20 200 150 260 500; sleep 0.2; shot 10-water-trail; sleep 4; shot 11-water-calm
C swipe 86 316 86 120 260; sleep 1.5

# Piano: Do, Mi, Sol tenuti, poi un glissando e un nero
C touch 45 295; sleep 1.4; shot 12-piano
C touch 50 285 350; sleep 0.15
C touch 50 235 350; sleep 0.15
C touch 50 184 350; sleep 0.05; shot 13-piano-g; sleep 0.2
C swipe 50 290 50 110 900; sleep 0.3
C touch 140 272 300; sleep 0.05; shot 14-piano-black; sleep 0.6
C swipe 86 316 86 120 260; sleep 1.5; shot 15-home
if [ "$window" = 1 ] && [ "$bench" = 0 ]; then
    echo "Giro finito: l'emulatore resta aperto. Statistiche in $log"
    wait
else
    C quit
    wait
    grep "nucleo: fps" $log
fi
