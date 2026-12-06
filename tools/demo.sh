#!/bin/bash
# Giro dimostrativo di Nucleo nella finestra di QEMU, a velocita' reale:
# overlay delle prestazioni acceso, poi home, app, centro di controllo e Glyph.
# Alla fine l'emulatore resta aperto per provarlo a mano.
#   tools/demo.sh
cd "$(dirname "$0")/.."
. tools/idfenv.sh
S=state/qmp-esp32s3-touch-lcd147.sock
C() { python3 tools/boardctl.py $S "$@"; }
log=run/demo.txt
./esp32s3-lcd147 --fresh -b touch os/build < /dev/null > $log 2>&1 &
sleep 7                                          # avvio: i punti dell'orologio compaiono a onda
C swipe 86 300 86 100 300; sleep 1.5               # sblocco (schermata di blocco all'accensione)

# Overlay delle prestazioni dal centro di controllo
C swipe 86 4 86 230 350; sleep 1.2
C touch 45 247; sleep 1.0
C swipe 86 300 86 60 260; sleep 1.5

# Home: lancio verso l'alto e ritorno con rimbalzo elastico
C swipe 86 290 86 90 120; sleep 2.0
C swipe 86 80 86 300 140; sleep 2.0

# In fondo alla home (trascinamento lento: si ferma sul bordo, senza inerzia)
C swipe 86 300 86 40 1500; sleep 1.2

# Settings: apertura a zoom dal tile, scroll, interruttori, chiusura dal bordo basso
C touch 45 270; sleep 1.5
C swipe 86 270 86 100 160; sleep 1.5
C swipe 86 90 86 280 160; sleep 1.2
C touch 140 189; sleep 0.8; C touch 140 189; sleep 1.0
# Luminosita': la manopola segue il dito, poi un tocco sulla barra la riporta su
C swipe 122 276 45 277 900; sleep 0.8; C touch 140 276; sleep 1.2
C swipe 86 316 86 120 280; sleep 1.8

# Timer: avvio, giro, stop
C touch 45 195; sleep 1.5
C touch 127 260; sleep 3.0
C touch 45 260; sleep 1.5
C touch 127 260; sleep 1.5
C swipe 86 316 86 120 280; sleep 1.8

# System: le misure dal vivo
C touch 127 195; sleep 4.0
C swipe 86 316 86 120 280; sleep 1.8

# Glyph: tutto lo schermo cambia a ogni frame
C touch 127 120; sleep 1.5
C touch 60 90 80; sleep 0.5
C swipe 30 120 150 260 700; sleep 0.6
C touch 120 200 80; sleep 0.4
C swipe 150 60 20 280 600; sleep 2.5
C swipe 86 316 86 120 280; sleep 1.8

# Luminosita' dal centro di controllo
C swipe 86 4 86 230 350; sleep 1.0
C swipe 40 63 150 63 600; sleep 0.6
C swipe 150 63 110 63 400; sleep 1.0
C swipe 86 300 86 60 260; sleep 1.0

echo "Giro finito: l'emulatore resta aperto. Statistiche in $log"
wait
