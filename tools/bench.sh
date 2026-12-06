#!/bin/bash
# Misura ripetibile di Nucleo: la build di prova (os/build-bench, gesti dal copione
# interno, autopilot.c) gira nella finestra di QEMU a tempo virtuale esatto. A ogni
# scena salva uno screenshot, alla fine stampa la tabella per scena e chiude.
#   tools/bench.sh [--mhz 125|240] [--headless] [--build DIR] [--no-sd] [cartella screenshot]
# Con run/media.img (tools/mkmedia.sh samples) il copione prova anche Musica e Video.
# Il tempo virtuale corre piu' veloce quando la CPU e' ferma e piu' lento quando
# lavora: nella finestra le animazioni non vanno a velocita' reale, le misure si'.
cd "$(dirname "$0")/.."
. tools/idfenv.sh >/dev/null
mhz=125; display="--mute"; shots=""; build=os/build-bench; sd=1
while [ $# -gt 0 ]; do
    case "$1" in --mhz) mhz="$2"; shift 2 ;; --build) build="$2"; shift 2 ;; --headless) display="--headless"; shift ;; --no-sd) sd=0; shift ;; *) shots="$1"; shift ;; esac
done
sdarg=()
if [ "$sd" = 1 ] && [ -f run/media.img ]; then
    cp run/media.img run/media-bench.img       # una copia: l'originale resta com'e'
    sdarg=(--sd run/media-bench.img)
fi
[ -f "$build/flash_args" ] || idf.py -C os -B "$build" -D NUCLEO_AUTOPILOT=1 build >/dev/null
[ -n "$shots" ] && mkdir -p "$shots"
S=state/qmp-esp32s3-touch-lcd147-prova.sock
log=run/bench-$mhz.txt
./tools/tmo 900 ./esp32s3-lcd147 $display --instance prova --fresh -b touch --cpu-mhz "$mhz" --bench \
    "${sdarg[@]}" "$build" < /dev/null > "$log" 2>&1 &
python3 - "$log" "$S" "$shots" <<'EOF'
import os, re, subprocess, sys, time
log, sock, shots = sys.argv[1:4]
n, pos, t_end = 0, 0, time.time() + 890
def ctl(*a):
    subprocess.run([sys.executable, "tools/boardctl.py", sock, *a], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
while time.time() < t_end:
    time.sleep(0.05)
    if not os.path.exists(log):
        continue
    with open(log, errors="replace") as f:
        f.seek(pos)
        chunk = f.read()
        pos = f.tell()
    for line in chunk.splitlines():
        m = re.search(r"pilota: scena (.*)", line)
        if m and shots:
            n += 1
            name = re.sub(r"[^a-z0-9]+", "-", m.group(1).lower()).strip("-")
            ctl("screenshot", f"{shots}/{n:02d}-{name}.png")
        if "pilota: fine" in line:
            r = subprocess.run([sys.executable, "tools/boardctl.py", sock, "tears"], capture_output=True, text=True)
            with open(log + ".pannello", "w") as f:
                f.write("pannello: " + r.stdout.strip() + "\n")
            ctl("quit")
            sys.exit(0)
print("tempo scaduto: il copione non e' arrivato alla fine", file=sys.stderr)
ctl("quit")
EOF
wait
echo "== $mhz MHz, tempo virtuale esatto"
grep "pilota:" "$log" | grep -v "pilota: scena\|pilota: fine" | sed 's/^I ([0-9]*) nucleo: pilota: //'
cat "$log.pannello" 2>/dev/null; rm -f "$log.pannello"
