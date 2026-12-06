#!/bin/bash
# Screenshot dell'app web Sync (docs/media/web-*.png): Chrome senza finestra sul finto dispositivo
# (tools/websim.py) con le musiche, i video e le foto d'esempio, rete di casa e Spotify collegato
# come nel firmware (telecomando si', altoparlante no).
#   tools/web-screens.sh [cartella di uscita, default docs/media]
set -euo pipefail
cd "$(dirname "$0")/.."
out="${1:-docs/media}"
CHROME="${CHROME:-/Applications/Google Chrome.app/Contents/MacOS/Google Chrome}"
FF=tools/media/bin/ffmpeg
work=run/web-screens
port=8097
rm -rf "$work"
mkdir -p "$work/shots" "$out"
cp -R media/sd "$work/sd"
rm -f "$work/sd/CREDITS.txt"
python3 tools/websim.py --root "$work/sd" --port $port --host 127.0.0.1 --spotify-state remote,disabled --sta \
    --ip 192.168.1.42 --quiet > "$work/websim.log" 2>&1 &
sim=$!
trap 'kill $sim 2>/dev/null || true' EXIT
for _ in $(seq 1 50); do curl -s -o /dev/null "http://127.0.0.1:$port/api/info" && break; sleep 0.1; done
curl -s -X POST -H 'Content-Type: application/json' --data '{"ssid":"Studio","password":"example-pass"}' \
    "http://127.0.0.1:$port/api/wifi" > /dev/null
for v in music photos files spotify device; do
    "$CHROME" --headless=new --disable-gpu --no-first-run --no-default-browser-check --user-data-dir="$work/chrome" \
        --window-size=1280,800 --force-device-scale-factor=2 --hide-scrollbars --virtual-time-budget=6000 \
        --screenshot="$work/shots/$v.png" "http://127.0.0.1:$port/#/$v" > /dev/null 2>&1
    "$FF" -v error -y -i "$work/shots/$v.png" -vf "scale=1600:-1:flags=lanczos" "$out/web-$v.png"
done
ls -la "$out"/web-*.png
