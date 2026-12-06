#!/bin/bash
# Giro guidato di Foto, File, libreria Video e Sync (rete emulata + API della scheda):
#   tools/newapps.sh [--window] [cartella screenshot] [cartella di foto da caricare]
# Le foto si caricano con l'API vera della scheda (PUT /api/file), come fa la webapp.
cd "$(dirname "$0")/.."
. tools/idfenv.sh >/dev/null 2>&1
window=0
[ "${1:-}" = "--window" ] && { window=1; shift; }
shots="${1:-run/shots-newapps}"
photos="${2:-}"
mkdir -p "$shots"
port=8097
inst=nuove
S=state/qmp-esp32s3-touch-lcd147-$inst.sock
C() { python3 tools/boardctl.py $S "$@"; }
shot() { C screenshot "$shots/$1.png"; }
log=run/newapps.txt
[ -f run/media.img ] || tools/mkmedia.sh samples
cp run/media.img run/newapps.img
display=--headless
[ "$window" = 1 ] && display=""
./esp32s3-lcd147 $display --fresh -b touch --instance $inst --sd run/newapps.img --http $port os/build \
    < /dev/null > $log 2>&1 &
sleep 13
C swipe 86 300 86 100 300; sleep 1.5   # sblocco (schermata di blocco all'accensione)

# Sync: in fondo alla home, Settings, giu' fino alla riga Sync
C swipe 86 300 86 40 1500; sleep 1.5; shot 01-home-bottom
C touch 45 285; sleep 1.5
C swipe 86 280 86 60 600; sleep 1.5
C touch 86 165; sleep 1.0; shot 02-sync-starting
sleep 4.0; shot 03-sync-ready
B=http://127.0.0.1:$port
curl -s -m 5 "$B/api/info?now=$(date +%s)"; echo
if [ -n "$photos" ]; then
    for f in "$photos"/*.jpg; do
        n=$(python3 -c "import sys,urllib.parse; print(urllib.parse.quote('/photos/' + sys.argv[1].split('/')[-1]))" "$f")
        curl -s -m 60 -X PUT --data-binary @"$f" "$B/api/file?path=$n" > /dev/null &
        up=$!
        sleep 0.5; shot 04-sync-receiving; wait $up
    done
fi
sleep 2.5; shot 05-sync-done
# indietro alle impostazioni: la rete si spegne
C touch 50 44; sleep 1.2; shot 06-settings-after
C swipe 86 316 86 120 260; sleep 1.5

# Foto (home in cima, a destra nella seconda riga): griglia, visore, scorrimento, doppio tocco
C swipe 86 120 86 300 300; sleep 1.5
C touch 127 300; sleep 3.0; shot 07-photos-grid
C touch 30 75; sleep 2.0; shot 08-photo-viewer
C swipe 150 160 20 160 250; sleep 1.5; shot 09-photo-next
C doubletap 86 200; sleep 1.5; shot 10-photo-rotated
C doubletap 86 200; sleep 1.0
C touch 86 160; sleep 0.6; C touch 50 26; sleep 1.2; shot 11-photos-back
C swipe 86 316 86 120 260; sleep 1.5

# File (home in fondo, prima riga visibile a sinistra): radice, cartella music, un brano
C swipe 86 300 86 40 1500; sleep 1.5
C touch 45 50; sleep 2.0; shot 12-files-root
C touch 86 70; sleep 2.0; shot 13-files-music
C touch 86 70; sleep 3.0; shot 14-files-opened-music
C touch 50 26; sleep 1.2; shot 15-music-library
C swipe 86 316 86 120 260; sleep 1.5

# Video: libreria, un video, comandi, ritorno alla libreria
C swipe 86 300 86 40 1500; sleep 1.5
C touch 45 120; sleep 2.0; shot 16-video-library
C touch 86 71; sleep 4.0; shot 17-video-playing
C touch 120 40; sleep 0.8; shot 18-video-controls
C touch 120 40; sleep 0.6; C touch 150 50; sleep 1.5; shot 19-video-back-library
C swipe 86 316 86 120 260; sleep 1.0

C tears
if [ "$window" = 1 ]; then
    echo "Giro finito: l'emulatore resta aperto. Log in $log"
else
    C quit; sleep 1
    grep -aE "foto|sync:|net:|media:|E \(|W \(" $log | grep -v "^I.*gfx" | tail -30
fi
