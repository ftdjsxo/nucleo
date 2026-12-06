#!/bin/bash
# Prove automatiche dell'app web con Chrome headless e il finto dispositivo (tools/websim.py).
#
#   tools/webtest/run.sh WORKDIR PAGE [REPORT] [TIMEOUT_S]
#
# WORKDIR contiene in/ (gli ingressi, serviti su /__samples/); la scheda finta e' WORKDIR/sd,
# i resoconti finiscono in WORKDIR/reports. PAGE e' una pagina sotto /webtest/ con la sua query,
# per esempio "convert-test.html?only=music". La pagina manda il resoconto a /__report.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
W="${1:?workdir}"
PAGE="${2:?page}"
REPORT="${3:-convert.json}"
TMO="${4:-900}"
PORT="${WEBTEST_PORT:-8091}"
CHROME="/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
mkdir -p "$W/sd" "$W/reports"
rm -f "$W/reports/$REPORT"

python3 "$ROOT/tools/websim.py" --root "$W/sd" --port "$PORT" --host 127.0.0.1 --samples "$W/in" \
    --reports "$W/reports" --lag 0.5 --quiet ${WEBSIM_ARGS:-} > "$W/websim.log" 2>&1 &
SIM=$!
trap 'kill $SIM 2>/dev/null; [ -n "${CHR:-}" ] && kill $CHR 2>/dev/null; true' EXIT
for _ in $(seq 50); do
    curl -s "http://127.0.0.1:$PORT/api/info" >/dev/null && break
    sleep 0.1
done

rm -rf "$W/chrome"
"$CHROME" --headless=new --autoplay-policy=no-user-gesture-required --user-data-dir="$W/chrome" \
    --no-first-run --no-default-browser-check --disable-background-timer-throttling \
    --disable-renderer-backgrounding --disable-backgrounding-occluded-windows --window-size=1280,900 \
    --enable-logging=stderr --v=0 "http://127.0.0.1:$PORT/webtest/$PAGE" > "$W/chrome.log" 2>&1 &
CHR=$!

t=0
while [ ! -s "$W/reports/$REPORT" ] && [ $t -lt "$TMO" ]; do
    sleep 1
    t=$((t + 1))
done
if [ -s "$W/reports/$REPORT" ]; then
    echo "report: $W/reports/$REPORT (${t}s)"
else
    echo "TIMEOUT after ${TMO}s" >&2
    grep -a "CONSOLE" "$W/chrome.log" | tail -20 >&2 || true
    exit 1
fi
