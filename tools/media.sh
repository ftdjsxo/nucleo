#!/bin/bash
# Prova di Musica e Video con la microSD di esempio (run/media.img, da tools/mkmedia.sh samples):
# gesti scriptati, screenshot, log del firmware e audio del buzzer in WAV.
#   tools/media.sh [--window] [--cpu-mhz N] [--bench] [cartella screenshot]
# --window: nella finestra di QEMU con l'audio sulle casse; alla fine resta aperto.
cd "$(dirname "$0")/.."
. tools/idfenv.sh
mhz=""; shots=""; window=0
while [ $# -gt 0 ]; do
    case "$1" in --window) window=1; shift ;; --cpu-mhz) mhz="$mhz --cpu-mhz $2"; shift 2 ;; --bench) mhz="$mhz --bench"; shift ;; *) shots="$1"; shift ;; esac
done
[ -f run/media.img ] || tools/mkmedia.sh samples
inst_name=prova
[ "$window" = 1 ] && inst_name=finestra
S=state/qmp-esp32s3-touch-lcd147-$inst_name.sock
inst="--instance $inst_name"
C() { python3 tools/boardctl.py $S "$@"; }
shot() { [ -n "$shots" ] && mkdir -p "$shots" && C screenshot "$shots/$1.png"; }
# la finestra resta aperta e continua a scrivere: un log suo, per non mescolarsi con le prove
log=run/media.txt
[ "$window" = 1 ] && log=run/media-window.txt
# la scheda si scrive solo se l'emulatore la modifica: una copia per non toccare l'originale
cp run/media.img run/media-run.img
if [ "$window" = 1 ]; then
    ./esp32s3-lcd147 --fresh -b touch $inst --sd run/media-run.img $mhz os/build < /dev/null > $log 2>&1 &
else
    rm -f run/buzzer.wav
    ./tools/tmo 150 ./esp32s3-lcd147 --headless --fresh -b touch $inst --sd run/media-run.img --wav run/buzzer.wav $mhz os/build < /dev/null > $log 2>&1 &
fi
sleep 12; C swipe 86 300 86 100 300; sleep 1.5   # sblocco (schermata di blocco all'accensione)
shot 01-home

# Musica: libreria, un brano, comandi
C touch 127 300; sleep 1.5; shot 02-music-library
C touch 86 71; sleep 4.0; shot 03-music-playing
sleep 3.0; shot 04-music-visualizer
C touch 136 280; sleep 3.0; shot 05-music-next
C touch 86 280; sleep 1.0; shot 06-music-paused
C touch 86 280; sleep 1.0
C swipe 40 222 120 222 500; sleep 2.5; shot 07-music-seek
C swipe 40 160 150 160 300; sleep 1.2; shot 08-music-back-to-library
C swipe 86 316 86 120 280; sleep 2.0; shot 09-home-music-on

# Video: in fondo alla home, a sinistra
C swipe 86 300 86 40 1500; sleep 1.5
C touch 45 120; sleep 5.0; shot 10-video
sleep 4.0; shot 11-video-later
# in orizzontale: un tocco libero (lontano dai comandi) mostra i comandi, poi play/pausa al centro
C touch 120 40; sleep 0.8; shot 12-video-controls
C touch 89 160; sleep 1.0; shot 13-video-paused
C touch 89 160; sleep 1.0
C touch 89 228; sleep 4.0; shot 14-video-other
C touch 120 40; sleep 0.6
C swipe 25 70 25 200 900; sleep 3.0; shot 15-video-scrub
sleep 6.0; shot 16-video-end
C swipe 4 160 150 160 300; sleep 2.0; shot 17-home

C tears
if [ "$window" = 1 ]; then
    echo "Giro finito: l'emulatore resta aperto. Log in $log"
else
    C quit; sleep 1
    grep -E "sd:|media:|video|audio|frame|W \(|E \(" $log | grep -v "^I.*gfx" | tail -40
fi
