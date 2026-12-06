#!/bin/bash
# Prepara musica e video per Nucleo e li mette in un'immagine microSD.
#
#   tools/mkmedia.sh music IN [titolo] [artista]   -> media/sd/music/<titolo>.mp3
#   tools/mkmedia.sh video IN [titolo]             -> media/sd/video/<titolo>.mp4
#   tools/mkmedia.sh photo IN [nome] [secondi]     -> media/sd/photos/<nome>.jpg (da un'immagine o
#                                                     dal fotogramma di un video a quei secondi)
#   tools/mkmedia.sh image [OUT.img] [MB]          -> immagine FAT32 con media/sd (128 MB)
#   tools/mkmedia.sh samples                       -> i brani e i video d'esempio (media/src) + immagine
#
# Formati, scelti per quello che il chip decodifica senza fatica:
#  - musica: MP3 CBR 128 kbit/s (il massimo previsto), 44,1 kHz, tag ID3v2.3 con titolo e artista;
#  - video:  MP4 con MJPEG 320x176 a 30 fps (il pannello in orizzontale e' 320x172: i blocchi
#            JPEG sono di 8 px, le 2 righe in piu' per lato restano fuori) e audio AAC-LC mono
#            64 kbit/s 44,1 kHz; moov in testa, cosi' il lettore parte senza cercarlo in fondo.
#  - foto:   JPEG non piu' grande dello schermo nel suo verso (orizzontale 320x172, verticale
#            172x320), proporzioni intatte. E' quello che fa anche la webapp della sincronizzazione.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FF="$ROOT/tools/media/bin/ffmpeg"
SD="${MEDIA_SD:-$ROOT/media/sd}"     # MEDIA_SD per preparare un'altra scheda
[ -x "$FF" ] || { echo "ffmpeg non trovato in tools/media (vedi README)" >&2; exit 1; }

# Nome di file sicuro per FAT: niente caratteri riservati
safe_name() {
    printf '%s' "$1" | tr '/\\:*?"<>|' '-' | sed 's/  */ /g; s/^ //; s/ $//'
}

music() {
    local in="$1" title="${2:-}" artist="${3:-}"
    [ -n "$title" ] || title="$(basename "${in%.*}")"
    mkdir -p "$SD/music"
    local out
    out="$SD/music/$(safe_name "$title").mp3"
    "$FF" -nostdin -hide_banner -loglevel error -y -i "$in" -map 0:a:0 -map_metadata -1 \
        -c:a libmp3lame -b:a 128k -ar 44100 -ac 2 \
        -id3v2_version 3 -metadata title="$title" -metadata artist="$artist" "$out"
    echo "musica: $out ($(du -h "$out" | cut -f1))"
}

video() {
    local in="$1" title="${2:-}"
    [ -n "$title" ] || title="$(basename "${in%.*}")"
    mkdir -p "$SD/video"
    local out
    out="$SD/video/$(safe_name "$title").mp4"
    # Riempie lo schermo: scala fino a coprire 320x176 e taglia l'eccedenza al centro
    local vf="scale=320:176:force_original_aspect_ratio=increase:flags=lanczos,crop=320:176,fps=30,format=yuvj420p"
    local audio=(-an)
    if "$ROOT/tools/media/bin/ffprobe" -v error -select_streams a -show_entries stream=index -of csv=p=0 "$in" | grep -q .; then
        audio=(-map 0:a:0 -c:a aac -profile:a aac_low -b:a 64k -ac 1 -ar 44100)
    fi
    "$FF" -nostdin -hide_banner -loglevel error -y -i "$in" -map 0:v:0 "${audio[@]}" -map_metadata -1 \
        -vf "$vf" -c:v mjpeg -q:v 4 -huffman optimal \
        -metadata title="$title" -movflags +faststart -f mp4 "$out"
    echo "video: $out ($(du -h "$out" | cut -f1))"
}

photo() {
    local in="$1" name="${2:-}" at="${3:-}"
    [ -n "$name" ] || name="$(basename "${in%.*}")"
    mkdir -p "$SD/photos"
    local out seek=()
    out="$SD/photos/$(safe_name "$name").jpg"
    [ -n "$at" ] && seek=(-ss "$at")
    local wh w h
    wh=$("$ROOT/tools/media/bin/ffprobe" -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 "$in")
    w=${wh%,*}; h=${wh#*,}
    local box="320:172"
    [ "$h" -gt "$w" ] && box="172:320"
    "$FF" -nostdin -hide_banner -loglevel error -y "${seek[@]}" -i "$in" -frames:v 1 \
        -vf "scale=$box:force_original_aspect_ratio=decrease:flags=lanczos,format=yuvj420p" -q:v 3 "$out"
    echo "foto: $out"
}

image() {
    local out="${1:-$ROOT/run/media.img}" mb="${2:-128}"
    [ "$mb" -ge 64 ] || { echo "FAT32 vuole almeno 64 MB" >&2; exit 1; }
    [ -d "$SD" ] || { echo "Niente da copiare: $SD non esiste" >&2; exit 1; }
    local need
    need=$(du -sm "$SD" | cut -f1)
    [ "$need" -lt $((mb - 8)) ] || { echo "Servono almeno $((need + 8)) MB: usa una dimensione piu' grande" >&2; exit 1; }
    mkdir -p "$(dirname "$out")"
    rm -f "$out"
    mkfile -n "${mb}m" "$out"
    # FAT32 senza tabella delle partizioni (come le schede formattate "superfloppy")
    local dev
    dev=$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount "$out" | awk '{print $1; exit}')
    if ! newfs_msdos -F 32 -v NUCLEO "$dev" >/dev/null; then
        hdiutil detach "$dev" >/dev/null
        echo "Formattazione FAT32 non riuscita (serve almeno 64 MB)" >&2
        exit 1
    fi
    hdiutil detach "$dev" >/dev/null
    local mnt
    mnt=$(hdiutil attach -imagekey diskimage-class=CRawDiskImage "$out" | awk -F'\t' '/\/Volumes\//{print $NF; exit}')
    [ -n "$mnt" ] || { echo "Montaggio dell'immagine non riuscito" >&2; exit 1; }
    # niente file nascosti di macOS sulla scheda
    COPYFILE_DISABLE=1 cp -R "$SD"/ "$mnt"/
    find "$mnt" -name '._*' -delete 2>/dev/null || true
    rm -rf "$mnt/.fseventsd" "$mnt/.Spotlight-V100" "$mnt/.Trashes" 2>/dev/null || true
    hdiutil detach "$mnt" >/dev/null
    echo "immagine: $out (${mb} MB)"
    (cd "$SD" && find . -type f | sort | sed 's/^\./  /')
}

samples() {
    local src="$ROOT/media/src"
    rm -rf "$SD"
    music "$src/4/Erik_Satie_-_gymnopedies_-_la_1_ere._lent_et_douloureux.ogg" "Gymnopédie No. 1" "Erik Satie"
    music "$src/2/Bach,_Goldberg_Variations,_Aria_(Musopen_version).ogg" "Goldberg Variations: Aria" "J. S. Bach"
    music "$src/3/Chopin_-_Nocturne_Op._posth._72_no._1.ogg" "Nocturne Op. 72 No. 1" "Frédéric Chopin"
    video "$src/5/NASA_-_What_is_a_Pulsar-_gjLk_72V9Bw.webm" "What is a Pulsar"
    video "$src/1/Animation_of_Rotating_Earth_at_Night.webm" "Earth at Night"
    local t
    for t in 8 21 34 47 60 73 86; do
        photo "$src/5/NASA_-_What_is_a_Pulsar-_gjLk_72V9Bw.webm" "Pulsar $t s" "$t"
    done
    for t in 4 12 20 27; do
        photo "$src/1/Animation_of_Rotating_Earth_at_Night.webm" "Earth $t s" "$t"
    done
    cat > "$SD/CREDITS.txt" <<'EOF'
Gymnopedie No. 1 (Erik Satie) - public domain, Wikimedia Commons
Goldberg Variations: Aria (J. S. Bach), Musopen - CC0, Wikimedia Commons
Nocturne Op. 72 No. 1 (F. Chopin) - CC0, Wikimedia Commons
What is a Pulsar - NASA, public domain, Wikimedia Commons
Rotating Earth at Night - NASA, public domain, Wikimedia Commons
photos/ - frames of the two NASA videos above, public domain
EOF
    image
}

cmd="${1:-}"
shift || true
case "$cmd" in
    music)   music "$@" ;;
    video)   video "$@" ;;
    photo)   photo "$@" ;;
    image)   image "$@" ;;
    samples) samples ;;
    *) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
