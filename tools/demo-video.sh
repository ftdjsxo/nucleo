#!/bin/bash
# Video e screenshot del prodotto, dal pannello emulato a tempo esatto (60 fps veri):
#   tools/demo-video.sh [--reuse] [cartella di uscita, default docs/media]
#   --reuse: rifa' solo video e immagini dall'ultima registrazione (run/demo)
# - build dimostrativa (NUCLEO_DEMO: copione in autopilot.c, Spotify sul simulatore)
# - ogni refresh del pannello in un file grezzo (ESP32S3_PANEL_DUMP), l'audio del buzzer in WAV
# - ffmpeg: nucleo-demo.mp4 (con l'audio), nucleo-hero.gif (sblocco e home), screenshot scelti
set -euo pipefail
cd "$(dirname "$0")/.."
reuse=0
[ "${1:-}" = "--reuse" ] && { reuse=1; shift; }
out="${1:-docs/media}"
FF=tools/media/bin/ffmpeg
work=run/demo
mkdir -p "$out"
if [ $reuse = 0 ]; then
. tools/idfenv.sh >/dev/null
rm -rf "$work"
mkdir -p "$work"
idf.py -C os -B os/build-demo -D NUCLEO_AUTOPILOT=1 -D NUCLEO_DEMO=1 \
    -D NUCLEO_SPOTIFY_MOCK=http://10.0.2.2:8099 build > "$work/build.log" 2>&1
[ -f run/media.img ] || tools/mkmedia.sh samples
cp run/media.img "$work/sd.img"

# Spotify: brani e copertine di pubblico dominio (fotogrammi NASA della scheda d'esempio)
P=media/sd/photos
python3 tools/spotsim.py --port 8099 --cover "$P/Earth 12 s.jpg" "$P/Pulsar 34 s.jpg" "$P/Earth 27 s.jpg" \
    > "$work/spotsim.log" 2>&1 &
sim=$!
trap 'kill $sim 2>/dev/null || true' EXIT

S=state/qmp-esp32s3-touch-lcd147-demo.sock
ESP32S3_PANEL_DUMP="$work/frames.rgb" ./tools/tmo 900 ./esp32s3-lcd147 --headless --fresh -b touch --instance demo \
    --sd "$work/sd.img" --http 8098 --wav "$work/audio.wav" --cpu-mhz 240 --bench os/build-demo \
    < /dev/null > "$work/run.log" 2>&1 &
qemu=$!
for _ in $(seq 1 1800); do
    grep -aq "pilota: fine" "$work/run.log" 2>/dev/null && break
    kill -0 $qemu 2>/dev/null || break
    sleep 0.5
done
python3 tools/boardctl.py "$S" quit 2>/dev/null || true
wait $qemu 2>/dev/null || true
frames=$(( $(stat -f %z "$work/frames.rgb") / (172 * 320 * 3) ))
echo "fotogrammi registrati: $frames ($(( frames / 60 )) s)"
fi

# Il giro comincia quando il copione parte: si taglia l'avvio (logo e calibrazione)
start=$(python3 - "$work/run.log" <<'PY'
import re, sys
t0 = f0 = None
for line in open(sys.argv[1], errors="replace"):
    m = re.search(r"panel dump: primo fotogramma a ([\d.]+) s", line)
    if m and f0 is None:
        f0 = float(m.group(1))
    m = re.search(r"I \((\d+)\) \w+: pilota: scena demo: blocco", line)
    if m and t0 is None:
        t0 = int(m.group(1)) / 1000.0
if t0 is None or f0 is None:
    sys.exit("inizio del giro non trovato nel log")
print(f"{max(0.0, t0 - f0 - 0.3):.3f}")
PY
)
raw=(-f rawvideo -pix_fmt rgb24 -s 172x320 -r 60 -i "$work/frames.rgb")
# 2x senza sfumare i punti, su un fondo scuro con un po' di margine, come una foto del prodotto
look="scale=344:640:flags=neighbor,pad=392:688:24:24:color=0x0b0b0b"

# l'audio della scheda e' basso (volume di sistema a meta'): picco portato a -1 dB
peak=$("$FF" -hide_banner -ss "$start" -i "$work/audio.wav" -af volumedetect -f null - 2>&1 |
       sed -n 's/.*max_volume: \(-*[0-9.]*\) dB.*/\1/p')
gain=$(python3 -c "print(max(0.0, -1.0 - float('${peak:-0}')))")
"$FF" -v error -y -ss "$start" "${raw[@]}" -ss "$start" -i "$work/audio.wav" -map 0:v -map 1:a \
    -vf "$look" -af "volume=${gain}dB" -c:v libx264 -crf 18 -preset slow -pix_fmt yuv420p -c:a aac -b:a 128k \
    -shortest -movflags +faststart "$out/nucleo-demo.mp4"
# GIF per il README: sblocco, home, 3D (i primi 14 s)
"$FF" -v error -y -ss "$start" -t 14 "${raw[@]}" \
    -vf "fps=25,$look,split[a][b];[a]palettegen=max_colors=64:stats_mode=diff[p];[b][p]paletteuse=dither=none" \
    "$out/nucleo-hero.gif"

# Screenshot: secondi dall'inizio del giro (vedi il copione in autopilot.c); "nome:l" = orizzontale,
# girato come si tiene la scheda
shots="1.3 lock 5.2 passcode 7.3 home 13.0 3d-points 17.4 3d-solid 20.6 3d-waves 32.5 music 35.1 music-library
38.3 videos 41.0 video:l 51.6 photos 54.8 photo 57.6 photo-zoom:l 67.8 spotify 70.8 spotify-devices
74.8 spotify-playlists 81.8 files 83.6 files-music 89.6 settings 94.3 sync"
set -- $shots
while [ $# -ge 2 ]; do
    name=${2%:l}
    vf="scale=344:640:flags=neighbor"
    [ "$name" != "$2" ] && vf="$vf,transpose=2"
    "$FF" -v error -y -ss "$(python3 -c "print($start + $1)")" "${raw[@]}" -frames:v 1 -vf "$vf" "$out/screen-$name.png"
    shift 2
done
# Mosaico per il README: dodici schermate verticali
grid=(lock passcode home 3d-points 3d-solid music photos spotify spotify-playlists files settings sync)
args=()
for g in "${grid[@]}"; do args+=(-i "$out/screen-$g.png"); done
"$FF" -v error -y "${args[@]}" -filter_complex "$(python3 -c "
n=${#grid[@]}
print(''.join(f'[{k}:v]' for k in range(n)) + f'xstack=inputs={n}:fill=0x0b0b0b:layout=' +
      '|'.join(f'{(k % 6) * 368 + 24}_{(k // 6) * 664 + 24}' for k in range(n)) +
      ',pad=6*368+24:2*664+24:0:0:color=0x0b0b0b')
")" -frames:v 1 "$out/screens.png"
ls -la "$out"
