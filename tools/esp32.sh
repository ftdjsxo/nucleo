#!/bin/bash
# Nucleo su ESP32 (WROOM-32, 4 MB, senza PSRAM) con un modulo display ILI9341 240x320 SPI e
# touch resistivo XPT2046: la versione leggera, in due profili (Grafica e Rete: Wi-Fi, Spotify, Terminale;
# niente Video, Photos, Sync). Guida passo passo nel README, sezione ESP32 + ILI9341.
#
#   tools/esp32.sh pins                    come collegare il modulo
#   tools/esp32.sh build                   compila per la scheda (os/build-esp32-board-net; l'emulatore usa os/build-esp32-net)
#   tools/esp32.sh flash [PORTA]           compila e carica
#   tools/esp32.sh log [PORTA] [SECONDI]   riavvia la scheda e mostra la console (20 s)
#   tools/esp32.sh sdktest [PORTA]         prova dell'SDK: le app .par si aprono da sole, log filtrato
#   tools/esp32.sh bench [PORTA]           benchmark a copione sulla scheda vera: tabella per scena
#                                          (run/esp32-bench.txt); funziona anche senza display
#   tools/esp32.sh restore FILE [PORTA]    riscrive un'immagine intera della flash (copia fatta
#                                          prima di caricare Nucleo: run/esp32-backup/)
#   tools/esp32.sh emu [--bench] [opz.]    il firmware per ESP32 nell'emulatore (macchina esp32-ili9341:
#                                          ESP32, ILI9341, XPT2046, microSD): --sd IMG, --real-size,
#                                          --headless...; con --bench il copione a tempo esatto a 240 MHz
#   tools/esp32.sh emu-s3 [opz.]           la versione leggera compilata per l'S3, nella sua macchina con
#                                          un vetro 240x320 (per confronto)
#
# PORTA: la prima /dev/cu.usbserial-* se non indicata. ESPBAUD: velocita' di caricamento
# (230400; i convertitori USB-seriale economici perdono dati a 921600).
# ATTENZIONE: flash e bench sovrascrivono il firmware della scheda.
set -euo pipefail
cd "$(dirname "$0")/.."
cmd="${1:-build}"
shift || true
baud="${ESPBAUD:-230400}"
NET_OFFSET=0x200000     # partizione del profilo Rete (os/partitions_esp32.csv)

port_arg() {
    local p="${1:-}"
    if [ -z "$p" ]; then
        p=$(ls /dev/cu.usbserial-* /dev/cu.SLAB_USBtoUART* /dev/cu.wchusbserial* 2>/dev/null | head -1 || true)
    fi
    [ -n "$p" ] || { echo "Nessuna porta seriale: collega l'ESP32 o indica la porta" >&2; exit 1; }
    echo "$p"
}

# build dir, file di default in piu' (separati da ;), poi opzioni CMake
cfg_with() {
    local b="$1" more="$2"
    shift 2
    echo -C os -B "$b" -D IDF_TARGET=esp32 -D SDKCONFIG="$PWD/$b/sdkconfig" \
        -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.esp32$more" "$@"
}
cfg() { local b="$1"; shift; cfg_with "$b" "" "$@"; }                  # emulatore: il modulo nel suo verso
cfg_net() { local b="$1"; shift; cfg_with "$b" ";sdkconfig.esp32.net;sdkconfig.esp32.netemu" -D NUCLEO_NET=1 "$@"; }
cfg_board() { local b="$1"; shift; cfg_with "$b" ";sdkconfig.esp32.board" "$@"; }  # come e' montato il display
cfg_board_net() { local b="$1"; shift; cfg_with "$b" ";sdkconfig.esp32.board;sdkconfig.esp32.net" -D NUCLEO_NET=1 "$@"; }

console() {     # porta, secondi, file; si ferma prima su "pilota: fine"
    python - "$1" "$2" "$3" <<'PY'
import sys, time, serial
port, secs, log = sys.argv[1], float(sys.argv[2]), sys.argv[3]
s = serial.Serial(port, 115200, timeout=0.3)
s.dtr = False; s.rts = True; time.sleep(0.1); s.rts = False       # reset (EN) senza entrare nel bootloader
out, t_end = open(log, "w"), time.time() + secs
while time.time() < t_end:
    line = s.readline().decode(errors="replace")
    if not line:
        continue
    out.write(line); out.flush()
    print(line.rstrip(), flush=True)
    if "pilota: fine" in line:
        break
PY
}

case "$cmd" in
pins)
    cat <<'EOF'
Modulo ILI9341 (2,4"/2,8"/3,2" SPI con touch)  ->  ESP32 DevKit (WROOM-32)

  Display                 Touch (XPT2046)          microSD del modulo
  VCC    -> VIN (5 V)     T_CLK  -> GPIO14         SD_SCK  -> GPIO14
  GND    -> GND           T_CS   -> GPIO25         SD_MOSI -> GPIO13
  CS     -> GPIO27        T_DIN  -> GPIO13         SD_MISO -> GPIO16
  RESET  -> GPIO33        T_DO   -> GPIO16         SD_CS   -> GPIO4
  DC     -> GPIO26        T_IRQ  -> GPIO32 (sveglia dallo standby)
  SDI    -> GPIO23        Audio (facoltativo): GPIO22 -> buzzer passivo con transistor,
  SCK    -> GPIO18          o filtro RC (1 kOhm + 10 nF) e amplificatore
  LED    -> GPIO21 (PWM: sul modulo va alla base di un transistor tramite 1 kOhm)
  SDO    -> GPIO19 (serve a leggere la riga di scansione: niente strappi)

VCC su VIN con J1 aperto: il modulo ha il suo regolatore a 3,3 V (con J1 chiuso, VCC va a 3V3).
Il touch sta su un bus suo (SPI2, con la microSD): il display ha il VSPI tutto per se'.
I pin della microSD sono sul connettore a 4 poli J4, che su alcuni moduli arriva senza pin
saldati. Il DO della scheda non ha pull-up sul modulo: SD_MISO va su un pin col pull-up interno.

SCK e SDI devono stare su GPIO18 e GPIO23 (pin IOMUX del VSPI): solo cosi' l'SPI arriva a 80 MHz.
Fili corti (meno di 10 cm). Se l'immagine si sporca: idf.py -B os/build-esp32-board menuconfig,
Nucleo > ESP32 + ILI9341 > Clock SPI 40. Gli altri pin si cambiano nello stesso menu.
EOF
    ;;
build)
    . tools/idfenv.sh >/dev/null
    # un firmware solo: grafica, musica, File, app .par e la rete come servizio del sistema
    # shellcheck disable=SC2046
    idf.py $(cfg_board_net os/build-esp32-board-net) build
    ;;
flash)
    p=$(port_arg "${1:-}")
    "$0" build > /dev/null || { echo "build fallita: tools/esp32.sh build" >&2; exit 1; }
    . tools/idfenv.sh >/dev/null
    # bootloader, tabella, otadata (si riparte dalla prima partizione) e il firmware, come idf.py flash
    ( cd os/build-esp32-board-net && python -m esptool --chip esp32 -p "$p" -b "$baud" --before default_reset \
        --after hard_reset write_flash @flash_args )
    ;;
sdktest)
    # prova dell'SDK sulla scheda: un firmware che apre da solo Text, Photos e Video (os/main/sdktest.c);
    # poi si rimette quello normale con tools/esp32.sh flash
    p=$(port_arg "${1:-}")
    . tools/idfenv.sh >/dev/null
    mkdir -p run
    # shellcheck disable=SC2046
    idf.py $(cfg_board_net os/build-esp32-board-net-sdktest -D NUCLEO_SDK_TEST=1) -p "$p" -b "$baud" flash > /dev/null ||
        { echo "build o scrittura fallita" >&2; exit 1; }
    console "$p" 175 run/esp32-sdktest.txt | grep --line-buffered -a -E " (sdk|par|nm): |RAM dopo|Guru|assert" || true
    echo "Log completo in run/esp32-sdktest.txt"
    ;;
log)
    p=$(port_arg "${1:-}")
    . tools/idfenv.sh >/dev/null
    mkdir -p run
    console "$p" "${2:-20}" run/esp32-log.txt
    ;;
bench)
    p=$(port_arg "${1:-}")
    . tools/idfenv.sh >/dev/null
    mkdir -p run
    # shellcheck disable=SC2046
    idf.py $(cfg_board_net os/build-esp32-board-net-bench -D NUCLEO_AUTOPILOT=1) -p "$p" -b 460800 flash
    console "$p" 150 run/esp32-bench.txt | grep --line-buffered -E "memoria:|lcd:|pilota: (risultati|fine)|^.{0,40}pilota: [^s]" || true
    echo "Log completo in run/esp32-bench.txt"
    ;;
restore)
    f="${1:?immagine della flash da riscrivere}"
    p=$(port_arg "${2:-}")
    . tools/idfenv.sh >/dev/null
    esptool.py --chip esp32 --port "$p" --baud "$baud" write_flash 0 "$f"
    ;;
emu)
    # il firmware per ESP32 cosi' com'e', nella macchina esp32-ili9341 (ESP32 + ILI9341 + XPT2046 + microSD)
    . tools/idfenv.sh >/dev/null
    b=os/build-esp32-net
    if [ "${1:-}" != "--bench" ]; then
        # shellcheck disable=SC2046
        idf.py $(cfg_net "$b") build > /dev/null || { echo "build fallita: idf.py -B $b build" >&2; exit 1; }
        exec ./esp32s3-lcd147 -b esp32 "$@" "$b"
    fi
    # --bench: il copione a tempo esatto a 240 MHz; a "pilota: fine" chiude e stampa la tabella
    shift
    b=os/build-esp32-net-bench
    # shellcheck disable=SC2046
    idf.py $(cfg_net "$b" -D NUCLEO_AUTOPILOT=1) build > /dev/null || { echo "build fallita: idf.py -B $b build" >&2; exit 1; }
    S=state/qmp-esp32-ili9341-bench.sock
    log=run/esp32-emu-bench.txt
    ./tools/tmo 1200 ./esp32s3-lcd147 -b esp32 --cpu-mhz 240 --bench --instance bench --fresh "$@" "$b" \
        < /dev/null > "$log" 2>&1 &
    python3 - "$log" "$S" <<'EOF'
import os, subprocess, sys, time
log, sock = sys.argv[1:3]
pos, tail, t_end = 0, "", time.time() + 1190
def ctl(*a):
    return subprocess.run([sys.executable, "tools/boardctl.py", sock, *a], capture_output=True, text=True)
while time.time() < t_end:
    time.sleep(0.1)
    if not os.path.exists(log):
        continue
    with open(log, errors="replace") as f:
        f.seek(pos)
        chunk = f.read()
        pos = f.tell()
    tail = (tail + chunk)[-4096:]     # una riga puo' arrivare a meta'
    if "pilota: fine" in tail:
        with open(log + ".pannello", "w") as f:
            f.write("pannello: " + ctl("tears").stdout.strip() + "\n")
        ctl("quit")
        sys.exit(0)
print("tempo scaduto: il copione non e' arrivato alla fine", file=sys.stderr)
ctl("quit")
EOF
    wait
    echo "== ESP32 + ILI9341 emulato, 240 MHz, tempo virtuale esatto (log: $log)"
    grep -a "pilota:" "$log" | grep -v "pilota: scena\|pilota: fine" | sed 's/^I ([0-9]*) nucleo: pilota: //'
    cat "$log.pannello" 2>/dev/null; rm -f "$log.pannello"
    ;;
emu-s3)
    # la stessa versione compilata per l'S3, nella sua macchina con un vetro 240x320 (confronto)
    . tools/idfenv.sh >/dev/null
    idf.py -C os -B os/build-lite240 -D SDKCONFIG="$PWD/os/build-lite240/sdkconfig" -D NUCLEO_LITE=1 -D NUCLEO_GLASS_240=1 \
        -D NUCLEO_NO_PIE=1 build > /dev/null
    exec ./esp32s3-lcd147 -b touch --glass 240 --instance lite240 "$@" os/build-lite240
    ;;
*)
    sed -n 2,21p "$0"
    exit 1
    ;;
esac
