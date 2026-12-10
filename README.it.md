# Emulatore QEMU — Waveshare ESP32-S3 1.47" (versione B con IMU e versione Touch)

*[English](README.md) · [Lo standard Nucleo](docs/STANDARD.it.md) · Licenza: GPL-3.0 con un permesso aggiuntivo per le librerie Espressif ([LICENSING.md](LICENSING.md))*

Due macchine QEMU che riproducono le schede Waveshare con ESP32-S3R8 e display IPS 1,47" 172×320:

| Macchina QEMU | Scheda | Periferiche di scheda |
|---|---|---|
| `esp32s3-lcd147b` | ESP32-S3-LCD-1.47B | ST7789, IMU QMI8658, LED RGB WS2812, batteria (ADC1_CH0), TF card, BOOT |
| `esp32s3-touch-lcd147` | ESP32-S3-Touch-LCD-1.47 | JD9853, touch capacitivo AXS5106L, batteria (ADC2_CH1), TF card, BOOT |

Entrambe: ESP32-S3 dual core, 8 MB di PSRAM ottale, 16 MB di flash, Wi-Fi + BLE, USB-Serial-JTAG.

Lo stesso `.bin` che si scrive sulla scheda vera parte invariato. Collaudati i firmware di
fabbrica Waveshare (`ref/*/firmware/*FactoryOnly*.bin`) e le demo ESP-IDF compilate da sorgente.

Sopra la versione Touch gira **Nucleo** (`os/`), il sistema operativo di questo repository:

<p align="center"><img src="docs/media/nucleo-hero.gif" width="260" alt="Nucleo: schermata di blocco con il codice, home, app 3D"></p>

<p align="center"><b><a href="docs/media/nucleo-demo.mp4">Il giro completo in video (1:44, con l'audio)</a></b>: blocco, home, 3D, Musica, Video, Foto, Spotify, File, Sync.</p>

![Schermate di Nucleo: blocco, codice, home, 3D punti, 3D solido, lettore musicale, foto, Spotify, playlist, file, impostazioni, Sync](docs/media/screens.png)

<p align="center">
<img src="docs/media/screen-video.png" width="400" alt="Lettore video in orizzontale con i comandi">
<img src="docs/media/screen-spotify-devices.png" width="172" alt="Spotify: il dispositivo che suona">
<img src="docs/media/screen-music-library.png" width="172" alt="Libreria musicale con il mini lettore">
</p>

![App web Sync: la libreria musicale](docs/media/web-music.png)

Il sito di prodotto è `docs/index.html` (GitHub Pages: Settings › Pages, ramo `main`, cartella
`/docs`). Ha lo stesso aspetto del sistema: font, matrice di punti, colori e molle. Le animazioni
sono il codice del firmware portato nel browser:
- la schermata di blocco che si sblocca davvero (codice 1234) con la sua nuvola (`lock.c`);
- le tre pagine 3D in WebGL (`app3d.c`);
- l'equazione delle onde in interi dell'acqua (`water.c`);
- le app che si aprono dal loro riquadro con le molle di `motion.c`.

Il grafico usa i risultati veri del benchmark. Il testo è in inglese e in italiano.

Ogni fotogramma del video e degli screenshot viene dal pannello emulato, a tempo virtuale esatto a
240 MHz: un fotogramma per refresh (60 al secondo), a piena luminosità, niente di ritoccato. Nel
giro registrato nessun frame ha superato i 16,7 ms e nessuno è andato perso. Spotify risponde da un
simulatore locale delle sue API, le copertine sono immagini NASA. Si rifà tutto con
`tools/demo-video.sh` (firmware dimostrativo, registrazione, video e screenshot in `docs/media/`) e
`tools/web-screens.sh` (l'app web Sync in Chrome senza finestra, sul dispositivo simulato).

## Avvio rapido

```bash
# Versione B, firmware di fabbrica, con finestra
./esp32s3-lcd147 -b b ref/ESP32-S3-LCD-1.47B/firmware/ESP32-S3-LCD-1.47B_FactoryOnly_20260827.bin

# Versione Touch, con scheda microSD
./esp32s3-lcd147 -b touch --sd run/sd.img ref/ESP32-S3-Touch-LCD-1.47/firmware/ESP32-S3-Touch-LCD-1.47_FactoryOnly_20250508.bin

# Un tuo progetto ESP-IDF: passa la cartella build (serve l'ambiente: . tools/idfenv.sh)
./esp32s3-lcd147 -b touch ~/mio-progetto/build
```

Il firmware si dà come immagine unita da scrivere a `0x0` (`esptool merge_bin`), oppure come cartella
`build/` di ESP-IDF. La flash di lavoro sta in `state/<macchina>-<firmware>/flash.bin`: NVS, calibrazioni
e file salvati restano tra un avvio e l'altro. `--fresh` riparte da flash pulita.

Opzioni: `./esp32s3-lcd147 --help`.

## Comandi

Nella finestra:

| Azione | Effetto |
|---|---|
| clic / trascinamento sul display | dito sul touch (versione Touch): un cerchio mostra dove si tocca, anche per i gesti degli script; il cursore del Mac resta visibile |
| `B` o `Spazio` | pulsante BOOT (GPIO0) |
| frecce | inclina la scheda: l'IMU legge gravità e rotazione (versione B) |
| `R` | scheda in piano |

La striscia sotto il display mostra il LED RGB, lo stato di BOOT, la retroilluminazione e l'inclinazione.

Con `--real-size` la finestra si apre grande quanto la scheda vera: il display misura 1,47" di
diagonale sullo schermo del Mac (calcolati dalle sue dimensioni fisiche), cornice e striscia crescono
in proporzione. La finestra si può ridimensionare (l'immagine segue, sfumata), e View › Real Size
(Cmd-0) la riporta alla misura vera. Il tocco resta preciso a qualsiasi dimensione.

Nel terminale compare la USB-Serial-JTAG, cioè quello che vedresti col cavo nella porta USB-C.
UART0 va in `state/.../uart0.log`; `--console uart` le scambia. `Ctrl-A C` apre il monitor QEMU,
`Ctrl-A X` esce.

Da script, anche a emulatore avviato con `--headless`:

```bash
tools/boardctl.py state/qmp-esp32s3-touch-lcd147.sock touch 86 160      # tocco nel punto (x, y)
tools/boardctl.py state/qmp-esp32s3-touch-lcd147.sock swipe 150 200 20 200
tools/boardctl.py state/qmp-esp32s3-lcd147b.sock boot                   # premi BOOT
tools/boardctl.py state/qmp-esp32s3-lcd147b.sock battery 3700           # batteria a 3,7 V
tools/boardctl.py state/qmp-esp32s3-lcd147b.sock tilt 30 -15            # rollio, beccheggio (gradi)
tools/boardctl.py state/qmp-esp32s3-lcd147b.sock screenshot /tmp/lcd.png
```

## Cosa è emulato

Periferiche del chip (nuovi modelli in `qemu/hw/...`):

| Periferica | Modello |
|---|---|
| GPIO, matrice GPIO, IO_MUX | uscite, ingressi, pull-up, interrupt per pin, instradamento dei segnali (`hw/gpio/esp32s3_gpio.c`) |
| SPI2 / SPI3 (GPSPI) | master con fasi cmd/addr/dummy/data, buffer W0–W15 e GDMA, temporizzazione dal clock SPI (`hw/ssi/esp32s3_gpspi.c`) |
| I2C0 / I2C1 | master a lista di comandi (RSTART/WRITE/READ/STOP/END), FIFO, interrupt (`hw/i2c/esp32s3_i2c.c`) |
| RMT | canali TX, memoria, soglia/ping-pong, loop, temporizzazione reale (`hw/misc/esp32s3_rmt.c`) |
| LEDC | 8 canali e 4 timer, duty, dissolvenze hardware (`hw/misc/esp32s3_ledc.c`) |
| I2S0 / I2S1 | uscita TX standard e PDM: divisori di clock come li programma ESP-IDF, un descrittore GDMA alla volta al ritmo dei campioni, EOF e interrupt (`hw/audio/esp32s3_i2s.c`) |
| SAR ADC (SENS) | conversioni oneshot ADC1/ADC2 e sensore di temperatura; la curva è quella che la calibrazione ESP-IDF inverte, quindi le tensioni lette in mV sono esatte (`hw/misc/esp32s3_sens.c`) |
| USB-Serial-JTAG | porta CDC verso il terminale, SOF, interrupt (`hw/char/esp32s3_usb_serial_jtag.c`) |
| eFuse | quelli di un ESP32-S3R8 di fabbrica: MAC, revisione v0.2, PSRAM 8 MB, calibrazione ADC v1 |
| Radio (Wi-Fi, BLE, PHY) | bus analogico regi2c, registri del core BLE e del MAC Wi-Fi quanto basta perché calibrazione e driver completino |

Già presenti nel QEMU Espressif: CPU, cache/MMU, flash, PSRAM (qui in modalità ottale), timer,
interrupt, GDMA, crittografia, UART, SDMMC (aggiunta la rilettura dei divisori di clock).
Corretto nella CPU: le istruzioni vettoriali PIE e i loro registri appartengono al coprocessore 3,
come sul chip. Prima QEMU le eseguiva anche con CPENABLE spento, FreeRTOS non salvava mai i
registri Q/QACC al cambio di task e due task sullo stesso core se li rovinavano (nel video: blocchi
neri a caso nei fotogrammi JPEG, decodificati mentre il disegno usava gli stessi registri).

Dispositivi di scheda, collegati ai pin come sul PCB (`hw/xtensa/esp32s3_lcd147.c.inc`):

- **display** (`hw/display/mipi_dcs_panel.c`): controller MIPI-DCS con CASET/RASET, MADCTL, COLMOD
  565/666, inversione, sleep, display on/off, RAMCTRL endian dell'ST7789, reset; vetro 172×320 con
  offset 34 e orientamento proprio di ciascuna scheda; retroilluminazione dal PWM reale;
- **touch AXS5106L** (`hw/input/axs5106l.c`): I2C 0x63, impulsi INT a ogni report, pin di reset;
- **IMU QMI8658** (`hw/sensor/qmi8658.c`): mappa registri dal datasheet, CTRL9, fondo scala, rumore del sensore;
- **LED WS2812**: decodifica la forma d'onda RMT sul GPIO38;
- **batteria**: partitore 1/3 sul pin ADC; **BOOT** sul GPIO0 con pull-up; **TF card** sull'SDMMC;
- **buzzer passivo** (`hw/audio/pwm_buzzer.c`), da collegare a mano: sulla Touch è sul GPIO2
  (`--buzzer-pin N` per un altro pin, anche sulla B). Suona dagli altoparlanti del Mac il PWM del
  canale LEDC instradato su quel pin: l'altezza è la frequenza del timer, il volume segue il duty.
  `--wav FILE` registra invece di suonare; `--mute` (implicito con `--headless`) tace.
  Se sul pin del buzzer c'e' l'uscita dati dell'I2S (in PDM, come fa Nucleo), suonano i campioni
  PCM che l'I2S preleva in DMA: la musica e l'audio dei video. `ESP32S3_I2S_DUMP=FILE` salva i
  campioni grezzi (mono, 16 bit) per verificarli. In tempo reale, se il Mac ferma il thread di un
  core per piu' di un buffer (4,6 ms), l'I2S aspetta che il firmware serva l'interrupt precedente
  invece di suonare un buffer vecchio; con `--cpu-mhz` il modello resta esattamente quello del chip.
  Ogni buffer parte alla sua scadenza esatta (52.083 campioni al secondo anche quando i timer del
  Mac scattano in ritardo). Fra l'I2S e le casse c'e' una riserva di 50 ms: la velocita' di lettura
  si corregge al massimo dello 0,2% per tenerla piena, cosi' l'audio esce continuo (in finestra si
  sente quindi ~50 ms dopo; sulla scheda vera questo ritardo non c'e').
  `PWM_BUZZER_LOG=1` scrive ogni secondo riserva, buchi e scarti; `ESP32S3_I2S_LOG=1` i buffer al
  secondo e le attese; `PWM_BUZZER_DUMP=FILE` salva cio' che va alle casse (mono, 16 bit, 44,1 kHz).

Il display rifà la scansione del pannello: 60 volte al secondo percorre VSYNC + VBP + 320 righe + VFP
(338 linee) e ogni riga passa al vetro con il contenuto della GRAM nell'istante in cui la scansione
la raggiunge. Le scritture arrivano alla GRAM con i tempi del bus (QEMU consegna un trasferimento
SPI tutto insieme; il pannello lo distribuisce sui microsecondi che dura davvero). La finestra
mostra l'ultimo refresh completo, quindi uno strappo si vede solo se c'è davvero.

Il pin TE del controller non arriva all'ESP32-S3, ma nell'interfaccia seriale a 4 fili "I" il
JD9853 risponde sul suo pin dati SDA: con la SPI in modo 3 fili (SIO) e l'ingresso FSPID collegato
allo stesso GPIO, il comando 45h (Get Scanline) restituisce la linea in corso. L'emulatore lo
modella, compresi il ciclo di clock fittizio e il limite di 150 ns per ciclo di lettura.
Da verificare sulla scheda vera che il modulo sia cablato in modalità I.

Conteggio degli strappi: `tools/boardctl.py SOCKET tears` (refresh in cui un aggiornamento è
apparso in parte nuovo e in parte vecchio, a pannello acceso); `ESP32S3_TEAR_LOG=1` stampa ogni
strappo con le righe.

Registrazione: `ESP32S3_PANEL_DUMP=FILE` accoda a FILE, alla fine di ogni refresh, quello che il vetro
mostra (RGB24 grezzo, 172×320 nella finestra visibile). Con `--cpu-mhz N --bench` il tempo è esatto e
il file è un video vero a 60 fps: `ffmpeg -f rawvideo -pix_fmt rgb24 -s 172x320 -r 60 -i FILE ...`.
I pixel vanno a piena luce come in uno screenshot; con `ESP32S3_PANEL_DUMP_BACKLIGHT=1` conta anche
la retroilluminazione. Il primo fotogramma è annunciato su stderr con il suo tempo virtuale, per
allineare il video al log del firmware.

La scelta di quale controller raggiunge un dispositivo segue la matrice GPIO programmata dal
firmware: se un firmware usa SPI3 invece di SPI2, o I2C1 invece di I2C0, sui pin giusti funziona
come sulla scheda vera.

## Limiti

- **Prestazioni.** QEMU traduce le istruzioni e non simula i cicli: cache, latenze di flash e PSRAM e
  stalli non sono modellati. Di default il tempo segue l'orologio reale e la CPU va alla velocità
  che il Mac consente. `--cpu-mhz 240` lega il tempo al numero di istruzioni (un'istruzione ogni
  2ⁿ ns, quindi 125 o 250 MHz): il comportamento è deterministico, ma non coincide ciclo per ciclo
  con il chip. LVGL misura 33 FPS e 22% di CPU con `--cpu-mhz 240`, 31 FPS e 32% senza.
  Sulla scheda vera i valori saranno diversi.
- **Tempo esatto con due core.** Con `--cpu-mhz` QEMU esegue i core a turno su un solo thread e il
  tempo virtuale avanza con le istruzioni di entrambi: se lavorano tutti e due insieme, ciascuno
  va a meta' velocita' (stima prudente). I turni durano al massimo 10 µs di tempo virtuale
  (`QEMU_ICOUNT_SLICE_NS` per cambiarli): con i turni lunghi di QEMU un core restava fermo per
  millisecondi mentre l'altro girava, cosa che sul chip non succede mai.
- **Wi-Fi e BLE.** Gli stack si avviano, calibrano, scansionano e gestiscono gli eventi come su una
  scheda vera, ma non c'è un canale radio: le scansioni trovano 0 reti e 0 dispositivi, la
  connessione a un AP fallisce come se fosse fuori portata, nessun pacchetto entra o esce.
- **USB OTG** (TinyUSB, ad esempio Arduino con "USB Mode: USB-OTG") non è emulato: serve la
  USB-Serial-JTAG ("Hardware CDC and JTAG").
- **Valori dedotti dai driver.** In mancanza degli schemi e dei datasheet sono ricavati dai driver
  Waveshare:
  - ID di lettura del JD9853 e dell'AXS5106L (nessuno dei due firmware li controlla);
  - orientamento dei vetri e verso degli assi del touch;
  - partitore della batteria sul GPIO12 della versione Touch, che il firmware legge.
- Il punto rosso del test touch di fabbrica appare blu: il firmware invia `0xF800` senza scambiare
  i byte, quindi è blu anche sulla scheda vera.

## Nucleo (os/)

Sistema minimale con interfaccia grafica per la versione Touch, scritto da zero per i 60 fps:

- **driver del display** bare-metal: GPSPI2 + GDMA a 80 MHz, strisce da 32 righe in quattro buffer;
- **sincronizzazione con la scansione** senza pin TE (`vsync.c`): la linea letta con 45h tiene
  agganciato il ritmo dei frame al refresh del pannello; prima di scrivere si controlla che la zona
  cambiata appaia tutta nello stesso refresh, davanti o dietro al fascio, altrimenti si aspetta;
- **motore grafico** con display list, ridisegno solo delle zone cambiate, strisce disegnate dai
  due core insieme e kernel di riempimento e miscela in assembler con le istruzioni vettoriali
  PIE (`pie.S`, 8–16 pixel per istruzione, verificati all'avvio contro il codice scalare);
- **code con priorità** come il main thread di iOS (`runloop.h`): il core 1 fa solo UI; input,
  disegno, simulazioni, sensori e log hanno ciascuno la sua priorità sul core 0;
- animazioni a molla; app 3D (punti, solido, onde), Water (onde sulla foto), Piano (un'ottava sul
  buzzer), Music, Video, Photos, Files, Spotify, Glyph, Timer, System, Settings (con la pagina Sync), più il
  centro di controllo dall'alto;
- **audio** (`audio.c`): l'I2S0 in PDM sul GPIO2 del buzzer passivo, PCM in DMA, mixer a priorità
  massima (piano + flusso dei lettori), pausa e ripresa con dissolvenza di 5 ms (niente click);
- **microSD** (`storage.c`): SDMMC a 4 bit sui pin della scheda (CLK 16, CMD 15, D0 17, D1 18, D2 13,
  D3 14), FAT con nomi lunghi in `/sd`, montata in background.

### Musica e video

- **Music** legge `/music/*.mp3` (fino a 128 kbit/s, mono o stereo, CBR o VBR con tag Xing): libreria
  con titolo e artista dai tag ID3, riproduzione con visualizzatore a matrice di punti (12 bande,
  allineate a cio' che esce in quel momento dal buzzer, non a cio' che e' stato decodificato),
  brano precedente/successivo, pausa, trascinamento nella barra. La musica continua a app chiusa.
- **Video** legge `/video/*.mp4` con MJPEG e audio AAC-LC, a tutto schermo in orizzontale (scheda
  ruotata a sinistra): comandi che si nascondono dopo 3 s, pausa, video precedente/successivo,
  trascinamento con anteprima dei fotogrammi. Il fotogramma si decodifica gia' ruotato (core 0, sotto
  il disegno); il tempo del video avanza con i refresh (cadenza regolare 2-2-2 a 30 fps) ed e'
  agganciato all'audio che esce dal buzzer.
- Formati preparati da `tools/mkmedia.sh` (ffmpeg in `tools/media`, ambiente micromamba separato):
  MP3 CBR 128 kbit/s 44,1 kHz; MP4 con MJPEG 320×176 a 30 fps (il pannello in orizzontale è 320×172:
  i blocchi JPEG sono da 8 righe, una per lato resta fuori) e AAC-LC mono 64 kbit/s.

```bash
tools/mkmedia.sh samples                       # brani e video d'esempio -> run/media.img (128 MB)
tools/mkmedia.sh music canzone.flac "Titolo" "Artista"
tools/mkmedia.sh video film.mkv "Titolo"
tools/mkmedia.sh image run/mia.img 256         # immagine FAT32 con tutto media/sd
./esp32s3-lcd147 -b touch --sd run/media.img os/build
tools/media.sh --window                        # giro guidato di Music e Video con l'audio
```

Costi misurati a 240 MHz in tempo esatto (`tools/bench.sh`, che monta da solo `run/media.img`):
un fotogramma JPEG 320×176 ruotato costa 9–10 ms sul core 0 (30% del core a 30 fps); tutte le scene
di Music e Video, anche con la musica sotto la home, girano a 60 fps senza frame persi né strappi,
e l'uscita audio resta continua (verificata con un contatore al posto dei campioni).

Esempi sulla scheda d'esempio (`media/src`, `media/sd/CREDITS.txt`): Satie, *Gymnopédie No. 1*
(pubblico dominio); Bach, *Goldberg Variations: Aria* (Musopen, CC0); Chopin, *Nocturne Op. 72 No. 1*
(CC0); NASA, *What is a Pulsar* e *Rotating Earth at Night* (pubblico dominio), tutti da Wikimedia
Commons. I decoder sono i componenti Espressif `esp_audio_codec` ed `esp_new_jpeg` (binari, licenza
MIT Espressif: uso solo su chip Espressif).

### Schermata di blocco

All'accensione, con il pulsante BOOT (fa da tasto di blocco) e dopo il tempo di inattivita' scelto
in Settings › Auto-lock (mai, 30 s, 1 min, 5 min; non mentre c'e' un video aperto) compare la
schermata di blocco. In alto l'ora a punti, sotto una nuvola 3D di 300 punti (come nell'app 3D) che
ruota e respira; col dito la si fa girare come una trottola. Uno scorrimento verso l'alto sblocca,
oppure, se c'e' un codice, porta al tastierino: la nuvola sale e si fa piccola, batte a ogni cifra,
diventa rossa e i quattro pallini tremano a un codice sbagliato (dopo 5 errori 30 s di attesa);
allo sblocco i punti esplodono verso l'esterno mentre la home rientra con la cascata dell'accensione.
Il codice si imposta, cambia o toglie da Settings › Passcode con lo stesso tastierino; in NVS c'e'
solo SHA-256 di un sale casuale e delle cifre. Mentre la schermata copre tutto, sotto non si
disegna niente.

### Foto, File e sincronizzazione

- **Photos** legge `/photos/*.jpg`: griglia di miniature quadrate (le prepara un task in sottofondo
  sul core 1, poi restano in memoria), visore a tutto schermo che scorre di lato. Un doppio tocco
  gira una foto orizzontale e le fa riempire lo schermo (si tiene la scheda di lato, come per il
  video); un altro doppio tocco la rimette dritta.
- **Files** esplora tutta la microSD (cartelle prima, poi i file). Un tocco su un brano, un video o
  una foto lo apre nell'app giusta; gli altri file mostrano nome, misura e data. La cartella si legge
  sulla coda utility, mai sul thread della UI.
- **Video** si apre sulla libreria (titolo e durata, "RESUME" dove lo si era lasciato); nel lettore
  il pulsante LIBRARY in alto a sinistra torna alla lista. Anche **Music** ha il suo pulsante
  LIBRARY. Nelle app a schermo intero il centro di controllo si tira solo dal bordo (12 px), cosi'
  quei pulsanti ricevono il tocco.
- Il lettore video accetta anche l'audio **MP3 dentro l'MP4** (quello che produce la webapp): lo
  stesso decoder della musica, un frame per campione.

**Settings › Sync** accende la rete e il server della webapp. L'animazione e' fatta come Glyph: due
archi con la punta girano in un campo di punti, piu' veloci e nel colore d'accento mentre arrivano
file. Sotto: l'indirizzo da aprire nel browser e cosa sta arrivando. Uscendo dalla pagina (o
chiudendo Settings) rete e server si spengono.

- **Scheda vera:** se nella webapp si e' salvata la Wi-Fi di casa, Nucleo ci si collega (12 s al
  massimo) e mostra l'IP sulla rete di casa; altrimenti crea la sua rete `NUCLEO-xxxx` (WPA2, una
  password di 8 cifre scelta la prima volta e mostrata sullo schermo) e si apre `192.168.4.1`.
- **Emulatore:** QEMU non emula la radio. Con `CONFIG_NUCLEO_NET_EMULATOR` (default della build
  `os/build`) il server gira sulla scheda di rete emulata (OpenCores Ethernet, DHCP 10.0.2.15) e il
  lanciatore inoltra una porta del Mac: `http://127.0.0.1:8080` (in finestra, se libera; altrimenti
  `--http PORTA`). Tutto il resto, server e webapp compresi, e' identico.
- **Build per la scheda vera** (Wi-Fi):
  `idf.py -C os -B os/build-board -D SDKCONFIG=$PWD/os/build-board/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.board" build`.
  Compila (1,6 MB, 85 KB di RAM interna statica liberi), ma il Wi-Fi qui non si puo' provare: va
  verificato sulla scheda, compresa la memoria interna che resta con lo stack radio acceso.

La webapp (`os/web/`, "iTunes" semplificato nel tema di Nucleo) sta in flash compressa con gzip
(tabella generata dalla build). Converte tutto **nel browser** prima di mandarlo: musica in MP3 CBR
128 kbit/s 44,1 kHz con tag ID3v2.3 (lamejs, LGPL, servito a parte; gli MP3 gia' adatti passano
senza ricodifica), video in MP4 MJPEG 320×176 a 30 fps con audio MP3 mono, foto in JPEG non piu'
grande dello schermo nel suo verso. Ha anche l'esplora file della scheda e il modulo per la Wi-Fi
di casa. API (tutte su `/api`): `info`, `library`, `list`, `file` (GET, PUT, DELETE), `rename`,
`mkdir`, `wifi`. I file arrivano in un temporaneo nella cartella di destinazione e prendono il nome
solo a caricamento finito; dopo le modifiche la libreria si rilegge una volta sola. La scheda non ha
un orologio: l'ora per le date dei file la porta il browser. Provata in Chrome contro la scheda
emulata: i file convertiti nel browser (MP3 da Ogg, MP4 MJPEG+MP3 da WebM VP9/Opus, foto con EXIF
ruotato) si caricano a ~1 MB/s e si riproducono sulla scheda. Safari, iOS e Firefox non sono provati.

```bash
./esp32s3-lcd147 -b touch --sd run/media.img os/build    # poi Settings > Sync e http://127.0.0.1:8080
tools/newapps.sh --window                                 # giro guidato: Sync, Photos, Files, Video
python3 tools/websim.py                                   # la webapp senza scheda (API simulata)
```

### Spotify

- **App Spotify (API ufficiali).** Mostra cosa sta suonando sul tuo account (copertina, titolo,
  artista, avanzamento), con precedente, play/pausa, successivo e salto nella barra. La pillola in
  alto apre "PLAY ON": volume e dispositivi (telefono, computer, casse Spotify Connect, un Raspberry
  con Spotify Soloist); toccandone uno l'ascolto passa li'. Il volume segue il dito (un comando ogni
  400 ms al massimo, in coda conta solo l'ultimo) e resta dove lo si lascia finche' Spotify non lo
  conferma. Il pulsante in alto a destra apre le playlist dell'account, con le miniature e per prima
  "Liked Songs": un tocco la fa partire sul dispositivo attivo, o sul primo disponibile. L'app usa il
  verde di Spotify al posto del colore d'accento. L'audio esce dal dispositivo scelto, non da Nucleo. Le richieste HTTPS (certificati di ESP-IDF, connessioni tenute aperte) le fa un task suo
  sul core 0; la UI legge solo lo stato pubblicato.
- **Login dalla webapp** (Sync › Spotify): crei un'app gratuita su developer.spotify.com/dashboard,
  aggiungi il Redirect URI `http://127.0.0.1:8080/`, incolli il Client ID e fai il login (OAuth
  PKCE, nel browser). Nucleo riceve solo il refresh token e da li' rinnova da solo l'accesso. Per
  comandare serve Premium; le app in "development mode" vogliono il tuo account in User Management.
  Se Spotify risponde 429 (troppe richieste) Nucleo aspetta quanto indica `Retry-After`; il nome
  dell'account, se al login non arriva, lo recupera Nucleo piu' tardi.
  Nell'emulatore il ritorno dal login e' automatico (la webapp e' proprio su 127.0.0.1:8080); sulla
  scheda vera il browser atterra su una pagina che non si apre e se ne incolla l'indirizzo. Sulla
  scheda vera serve la Wi-Fi di casa: con la rete propria di Nucleo non c'e' internet.
- **Cassa Bluetooth.** L'ESP32-S3 ha solo il Bluetooth Low Energy: niente A2DP (il Bluetooth
  "classico" di casse e cuffie) e niente LE Audio, quindi Nucleo non puo' mandare audio a una cassa
  Bluetooth. Ci si arriva da "PLAY ON": si sceglie il telefono o il computer collegato alla cassa.
- **Nucleo come altoparlante (cspot, sperimentale e fermo).** Da fine 2025 Spotify nega la chiave
  audio ai ricevitori non ufficiali (cspot, librespot) per gli account creati dopo una certa data,
  e ha detto che questi dispositivi vengono dismessi: gli utenti di cspot su ESP32-S3 a novembre 2026
  si collegano ma restano muti. La webapp ha gia' il login dell'altoparlante e la scheda le richieste
  `/api/spotify/speaker`, ma il ricevitore non e' compilato (`speaker.c` risponde "not in this
  firmware build"): per generare i suoi protocolli servono strumenti Python aggiuntivi che non sono
  stati installati. cspot e' GPL-3.0.
- **Prove senza un account:** `tools/spotsim.py` risponde come le API di Spotify (brani, copertine,
  dispositivi, comandi) e la build `idf.py -C os -B os/build-spotmock -D
  NUCLEO_SPOTIFY_MOCK=http://10.0.2.2:8099 build` lo usa al posto dei server veri. Con i server veri,
  nell'emulatore, la scheda arriva a accounts.spotify.com in HTTPS attraverso la rete del Mac.

### Le prestazioni sono quelle vere?

Non del tutto, e la differenza va nella direzione sbagliata. Il tempo esatto conta un'istruzione
per ciclo e in QEMU la memoria non costa niente: sulla scheda ci sono cache miss su flash e PSRAM,
istruzioni da piu' cicli e salti. Il riferimento piu' affidabile sono i numeri pubblicati da
Espressif per i suoi decoder sull'ESP32-S3 vero (README di `esp_new_jpeg` ed `esp_audio_codec`):

| | scheda vera (Espressif) | emulatore a 240 MHz |
|---|---|---|
| JPEG 320×240, 4:2:0, ruotato di 90° | 70,8 fps = 14,1 ms | — |
| stesso conto riportato a 320×176 | ~10,4 ms (qualita' 60) | 9–10 ms (qualita' piu' alta) |
| MP3 44,1 kHz stereo | 8,2% di un core | — |

Il JPEG vero costa quindi circa il 20–40% in piu' di quello che dice l'emulatore. Per questo il
benchmark si fa anche a **125 MHz**, cioe' con la CPU a meta' velocita': quello che regge li', regge
sulla scheda con margine. Il primo giro a 125 MHz perdeva fino a 57 fotogrammi nel video con i
comandi visibili. La causa erano le sfumature del pannello comandi: dodici rettangoli trasparenti che,
ruotati in orizzontale, diventavano colonne larghe 8 px e finivano sul codice scalare (619 000 cicli a
fotogramma). Ora la sfumatura si applica mentre si copia il fotogramma, con un kernel PIE che ha l'alfa
per colonna (`pie_shade_blocks`, 50 000 cicli). Le transizioni fra libreria e lettore, e fra griglia
e foto, non mescolano piu' i pixel delle immagini: passano dal nero o fanno scorrere la foto sopra la
griglia scurita.

Cosa l'emulatore non conta: cache, PSRAM e flash (una lettura costa come un'istruzione; sul chip le
copie fra PSRAM e RAM interna vanno a circa 40-55 MB/s, quindi un fotogramma intero letto dalla PSRAM
costa 2-3 ms in piu'), i cicli in piu' di load, salti e moltiplicazioni, e i "240 MHz" sono in realta'
250 (il tempo esatto va a potenze di due). Il riferimento resta la scheda: `tools/bench-board.sh PORTA`
compila lo stesso benchmark per la scheda vera, lo carica dalla USB e raccoglie la stessa tabella; la
build del benchmark misura anche sul chip la velocita' di PSRAM e flash (riga `memoria:`).

Ultimo giro (`tools/bench.sh`, tempo esatto, 47 scene con Music, Video, Photos e blocco): a 240 MHz
0 frame in ritardo e 0 persi in tutte le scene, 0 strappi su 7102 refresh. A 125 MHz la riproduzione
video, con e senza comandi, e tutto Photos restano a 0 persi; si perde qualcosa solo nelle transizioni
a schermo intero (5 frame nelle chiusure delle app, 1 aprendo Video, 1 alla comparsa del blocco), con
3 strappi. Restano fuori dal modello: la banda della PSRAM, il carico dello stack Wi-Fi durante la
sincronizzazione e la velocita' vera della microSD.

- **PDM a 52 083 Hz.** In PDM TX ESP-IDF tiene solo la parte intera del divisore di MCLK: chiedendo
  44,1 kHz si ottengono 160 MHz / 3072 = 52 083 Hz e la musica suonerebbe il 18% piu' acuta. Il
  mixer ricampiona verso la frequenza vera.
- **Canale GDMA.** Il driver del display ora chiede un canale all'allocatore (`gdma_new_ahb_channel`):
  quello fisso 0 era lo stesso che l'I2S riceveva, e l'audio perdeva un blocco ogni tanto.
- **Linea della scansione.** Il pannello fissa la linea quando riceve il comando 45h: l'istante si
  misura attorno a quel solo byte. Dove cada la prima riga visibile nel blanking non si sa (il modello
  usa VSYNC 2 + VBP 8): la finestra vietata ha mezzo blanking di margine per lato. Il modulo deve
  essere cablato nell'interfaccia seriale "I" (SDA bidirezionale), altrimenti si va a timer.
- **FatFs fast seek** attivo (`CONFIG_FATFS_USE_FASTSEEK`): il video torna indietro di qualche byte a
  ogni fotogramma (letture allineate ai settori, DMA diretta) e senza la mappa dei cluster FatFs
  rifaceva la catena dall'inizio del file: la decodifica passava da 9 a 23 ms in mezzo minuto.

```bash
. tools/idfenv.sh && idf.py -C os build
./esp32s3-lcd147 -b touch os/build            # finestra, audio del piano sulle casse
tools/apps.sh --window                         # giro guidato di 3D, Water e Piano
tools/bench.sh --mhz 240 run/shots           # copione interno su tutte le app, a tempo virtuale
                                              # esatto: tabella per scena e strappi del pannello
tools/bench.sh --mhz 125                       # lo stesso con la CPU pessimistica
```

Due modi di guardarlo:

- **finestra, tempo reale** (default): i due core girano su due thread del Mac, più veloci del
  chip; i tempi del bus e del pannello sono quelli veri. È l'anteprima fluida da usare a mano.
- **misura, tempo virtuale esatto** (`--cpu-mhz 240 --bench`, `tools/bench.sh`): un'istruzione per
  ciclo a 240 MHz (o 125 MHz, il caso pessimistico che tiene conto di cache e latenze che QEMU
  non modella). È il riferimento per dire se un frame sulla scheda vera sta nei 16,7 ms.

QEMU su macOS non ha `ppoll` e `poll()` conta i millisecondi: la patch usa `select()` per le
attese brevi, così i timer dei dispositivi (una striscia DMA da 1,1 ms) non vengono arrotondati.

`tools/bench.sh` usa la build di prova `os/build-bench` (`-D NUCLEO_AUTOPILOT=1`): i gesti li dà
un copione dentro il firmware (`autopilot.c`), scandito dal suo orologio, quindi ogni misura è
ripetibile. `-D NUCLEO_NO_VSYNC=1` toglie la sincronizzazione, per confronto.

La foto di Water è *Turquoise Waters in the Bahamas* (NASA, ISS069-E-60929, pubblico dominio).
Per usarne un'altra: `python3 tools/mkphoto.py FOTO.jpg [--crop X Y W H] [--credit TESTO]` e
ricompila.

## ESP32 + ILI9341 (versione leggera)

Nucleo gira anche su un **ESP32** classico (WROOM-32, 4 MB di flash, niente PSRAM) con un comune
**modulo ILI9341 240 × 320 SPI da 2,4"/2,8"/3,2"** (touch resistivo XPT2046, slot microSD). Shell, molle
e matrice di punti sono gli stessi, disposti per 240 × 320. Provato su un DevKit HW-394 (30 pin) con un
modulo LAFVIN da 3,2" (la scheda lcdwiki MSP3218).

Senza PSRAM la RAM interna non regge grafica e radio insieme. Per questo il firmware è fatto di due
**profili**, due immagini nei due slot OTA della flash. Nucleo passa dall'uno all'altro da solo con un
riavvio a caldo: meno di un secondo, lo schermo resta acceso e l'app aperta ritorna.
- **Grafica** (senza radio): schermata di blocco, 3D, Water, Piano, Music, Files, Glyph, Timer, System e Settings.
- **Rete** (Wi-Fi): Impostazioni › Wi-Fi, il telecomando Spotify e il Terminale SSH, più Glyph, Timer, System e Settings.
- **Restano fuori:** Video, Photos e Sync, che vogliono la PSRAM. Non ci sta nemmeno una tastiera Bluetooth:
  il solo Bluetooth Classic sfora la RAM statica di 22 KB.

**/Library sulla microSD.** Ogni app ha la sua cartella `/Library/<App>/`: il suo `<App>.state` (le
preferenze, come le user defaults di iOS: righe `chiave=valore`) e i file che le servono per funzionare
(cache, documenti). Cifrato o in chiaro lo sceglie l'app, file per file: cifrato vuol dire AES-128 con una
chiave del dispositivo tenuta nella flash, quindi resta valido dopo il riavvio ma tolta la scheda non si
legge altrove. I segreti (token, password, chiavi) non vanno sulla scheda: restano nella flash
(`NFKeychain`). Senza scheda le preferenze stanno nella flash come prima. API dell'SDK: `NFLibrary*`,
`NFDefaults*`, `NFKeychain*` in `NucleoFoundation.h`. Spotify ci tiene le copertine: ogni immagine si
scarica a pezzi in `/Library/Spotify/Caches` (uno scaricamento interrotto riprende da dove era), si
decodifica da li' e resta pronta sulla scheda, cifrata; in RAM c'e' solo quello che si vede.

**Claude** (`os/sdk/apps/Claude`, app `.par`): una chat con Claude via Messages API, in streaming.
L'accesso usa una chiave API del proprio account della Claude Console (platform.claude.com, fatturata li',
a parte dai piani di claude.ai): la si incolla dal telefono su una pagina servita dal dispositivo o la si
scrive; si prova con una richiesta gratuita e resta nella flash (`NFKeychain`). Con la scheda la
conversazione sta cifrata in `/Library/Claude` e resta dopo il riavvio; il corpo di ogni richiesta si
legge da li' a pezzi. La risposta si legge byte per byte mentre arriva (i blocchi di ragionamento e le
loro firme tornano invariati, come vuole l'API). Modello di base Claude Opus 5.5 (effort low), Sonnet 5.5
e Haiku 5.5 dal menu. `tools/claudesim.py` simula l'API per l'emulatore.

**App scritte da Claude** (Claude > Menu > New app, con la scheda). Descrivi un'app e Claude la scrive in
**NucleoScript**, un piccolo sottoinsieme di JavaScript che il firmware esegue (`os/main/nscript.c`: un
compilatore in bytecode in una passata, una macchina a pila e un garbage collector mark-and-sweep). Il
linguaggio, le funzioni di disegno e di sistema e il formato della risposta stanno nelle istruzioni di
sistema (`NFScriptGuide`). Prima di installarla il dispositivo prova l'app: la compila e la fa girare
qualche frame senza schermo, con qualche tocco. Se trova un errore lo rimanda a Claude con la riga, e
Claude lo corregge (fino a due volte). L'app diventa un vero `.par` in `/sd/apps/Claude/<Nome>.par`, con
il suo nome, la sua icona 7×7 e il flag `NFProcessScript`, e va nella home se c'è posto. Gira nella zona
delle app come le altre (15 KB: programma compilato, oggetti e macchina), va nello swap e torna da dov'era.
Le API: disegno immediato a ogni frame (`draw`, `update(dt)`, `touch`), pulsanti che dicono quando sono
toccati, salvataggio nella sua cartella di `/Library`, `fetch`, tastiera, menu e avvisi. Anche queste app
seguono il tema chiaro. Cicli infiniti e codice troppo annidato diventano errori, non blocchi.
`tools/nscript/run.sh` prova l'interprete sul Mac, `mem.sh` stima la memoria di uno script sulla scheda,
`mkpar.py` impacchetta un `.js` in un `.par`. `tools/claudesim.py --app-bug` simula anche una prima
versione con un errore.

Per le app l'SDK ha ora la rete
(`NFHTTPRequest*`, `NFNetworkUse`, gli eventi `didConnectToNetwork` / `isNegotiating` /
`didLoseConnection`, `NFWebFormPresent`). Tema chiaro (Impostazioni > Light mode, salvato nella flash): tutto il
sistema diventa chiaro, tastiera e app dell'SDK comprese; i grigi si invertono, i colori veri (accento,
verde di Spotify) e le immagini restano. Un'app puo' forzare il suo aspetto nell'entitlement:
`appearance = APPEARANCE_DARK` per quelle di sistema (Spotify, Terminale, 3D, Water),
`NFProcessDarkAppearance` / `NFProcessLightAppearance` in `NUCLEO_APP` per le `.par` (Video). Chiusura dal
bordo basso: se l'app ha comandi in fondo o la
tastiera aperta, il primo swipe accende solo la barra e il secondo, entro 3 s, chiude (come iOS a schermo
intero).

### Caricarlo, passo per passo

1. **Strumenti (macOS):** ESP-IDF v5.5 in `~/esp/esp-idf` (o `$IDF_PATH`), poi `tools/setup.sh` per il resto.
   Un cavo USB che porti i dati.
2. **Collegamenti:** a scheda staccata, collega il modulo come nella tabella qui sotto. Li stampa anche
   `tools/esp32.sh pins`. Fili corti, sotto i 10 cm.
3. **Verso del display:** la build per la scheda presume il display montato capovolto, come sul banco di prova
   (`CONFIG_NUCLEO_LCD_ROTATE_180=y` in `os/sdkconfig.esp32.board`). Se il tuo è dritto, mettila a `n`.
4. **Caricamento:** collega l'ESP32 e lancia:
   ```bash
   tools/esp32.sh flash                       # la prima /dev/cu.usbserial-*
   tools/esp32.sh flash /dev/cu.usbserial-210 # o una porta precisa
   ```
   Compila i due profili e scrive bootloader, tabella delle partizioni, Grafica (0x20000) e Rete (0x200000).
   - Sovrascrive il firmware della scheda. Per tenerne una copia, prima:
     `. tools/idfenv.sh && python -m esptool --chip esp32 -p PORTA read_flash 0 0x400000 backup.bin`;
     `tools/esp32.sh restore backup.bin` la riscrive.
   - Se la scrittura fallisce per disturbi sulla seriale, rallentala: `ESPBAUD=115200 tools/esp32.sh flash`.
5. **Verifica:** `tools/esp32.sh log` riavvia la scheda e mostra 20 s di console. Devono comparire
   `ILI9341 240x320, SPI 80 MHz`, `T_IRQ (GPIO32) a riposo: alto` e, ogni secondo, una riga con `fps 60`.

### Il primo avvio

- **Sblocco:** scorri verso l'alto sulla schermata di blocco. Impostazioni › Passcode aggiunge un codice di 4 cifre.
- **Wi-Fi:** apri Impostazioni › Wi-Fi (la scheda passa al profilo Rete), scegli la rete e scrivi la password
  sulla tastiera a schermo. La rete e la sua chiave WPA2 restano nella NVS della scheda.
- **Spotify:** apri Spotify. La scheda mostra un indirizzo: aprilo da un telefono o un computer sulla stessa
  rete e segui la pagina.
  - Crea un'app su developer.spotify.com/dashboard e aggiungi `http://127.0.0.1:8080/` come Redirect URI.
  - Incolla il Client ID, fai il login e reincolla l'indirizzo su cui arrivi.
  - La scheda è un telecomando per i dispositivi dove Spotify suona. I comandi di riproduzione vogliono
    Spotify Premium, una regola della Web API.
- **Terminale:** tocca "+ New server" e inserisci host, porta e utente.
  - La prima volta compare l'impronta della chiave del server. Confrontala con quella del server
    (`ssh-keygen -lf /etc/ssh/ssh_host_ecdsa_key.pub`) e accetta.
  - Entra con la password. Con "Save key on server" acceso la scheda installa la sua chiave in
    `~/.ssh/authorized_keys`, e dalla volta dopo la password non serve più.
  - Il server deve avere una chiave host ECDSA o RSA; OpenSSH le ha tutte e due di serie.
- **Data e ora:** Impostazioni › Date & Time. La scheda non ha la batteria dell'orologio: dopo che manca la
  corrente l'ora riparte dall'ultima salvata, ogni 10 minuti.
- **Standby:** qualche secondo sulla schermata di blocco, o il pulsante BOOT, spengono lo schermo e mettono
  l'ESP32 in light sleep. Un tocco o BOOT lo svegliano.

### Se qualcosa non va

- **Schermo bianco:** controlla SDO, CS e VCC. Nel log `0Ah` deve valere `9c…`.
- **Immagine sporca o spostata:** fili più corti, oppure Clock SPI a 40 in
  `idf.py -B os/build-esp32-board menuconfig` › Nucleo. Le animazioni a schermo intero vanno allora a circa 30 fps.
- **Touch specchiato o girato:** nello stesso menu, `NUCLEO_TP_INVERT_X`, `NUCLEO_TP_INVERT_Y` e `NUCLEO_TP_SWAP_XY`.
- **Il Wi-Fi non si collega:** le reti solo WPA3 non sono supportate. Il profilo Rete parla WPA2; i router
  misti WPA2/WPA3 vanno bene.
- **La microSD non si vede** (`sd: nessuna scheda` nel log): la legge solo il profilo Grafica, all'avvio. Controlla i
  quattro fili della SD; sui DevKit a 30 pin GPIO16 è stampato **RX2**. Con i cavetti la scheda può non reggere i
  20 MHz: Nucleo scende da solo a 10, 5 e 1 MHz (sul banco di prova si ferma a 5 MHz, che per la musica bastano).
  `-D NUCLEO_SD_PROBE=1` scrive nel log la linea MISO a riposo e la risposta della scheda al reset.

```bash
tools/esp32.sh pins            # come collegare il modulo
tools/esp32.sh flash           # compila e carica i due profili (la prima /dev/cu.usbserial-*)
tools/esp32.sh log             # riavvia la scheda e mostra la console
tools/esp32.sh bench           # benchmark a copione sulla scheda: tabella per scena in run/esp32-bench.txt
tools/esp32.sh emu             # lo stesso firmware nell'emulatore (macchina esp32-ili9341, sotto)
tools/esp32.sh restore FILE    # riscrive un'immagine intera della flash (per tornare al firmware di prima)
```

Collegamenti:
- **Display:** SCK → 18, SDI → 23, SDO → 19, CS → 27, DC → 26, RESET → 33, LED → 21 (PWM: sul modulo
  va alla base di un transistor tramite 1 kΩ), VCC → VIN (5 V: con J1 aperto il modulo ha il suo
  regolatore a 3,3 V).
- **Touch e microSD**, sullo stesso bus: CLK → 14, DIN/MOSI → 13, DO/MISO → 16, T_CS → 25, SD_CS → 4.
  Il DO della scheda non ha pull-up sul modulo: serve un pin col pull-up interno (non 34-39). I pin della
  microSD sono sul connettore a 4 poli J4, che su alcuni moduli arriva senza pin saldati.
  T_IRQ → 32: sveglia la scheda dallo standby. Il display ha il VSPI tutto per sé.
- **Audio PDM (facoltativo):** 22.

SCK e SDI devono stare su 18 e 23, i pin IOMUX del VSPI: solo lì l'SPI arriva a 80 MHz. Con l'SDO
collegato Nucleo legge la riga di scansione del pannello e scrive davanti o dietro al fascio, mai
attraverso. Senza, va al ritmo del timer. Pin, clock SPI (80 o 40 MHz) e orientamento del touch sono in
`menuconfig` › Nucleo; lì c'è anche il pin della retroilluminazione.

**Misurato su un ESP32-D0WD-V3 vero** a 240 MHz, SPI a 80 MHz, senza pannello collegato (ritmo dal timer):
- **0 frame persi in tutte le scene del benchmark tranne Water.** Water ne perde 15 in 4,5 s di onde
  (circa 56 fps): i suoi frame sono a schermo intero e la foto si legge dalla flash.
- **Le animazioni continue stanno fra 7 e 14 ms per frame:** 3D, nuvola del blocco, piano, scorrimenti.
- **Le transizioni a schermo intero sono al limite del bus.** Uno schermo intero è 153,6 KB, cioè
  15,4 ms a 80 MHz, contro i 16,9 ms di un refresh a 59,3 Hz. La scena del frame dopo si costruisce
  mentre le ultime strisce sono ancora sul bus, e il ritmo regge.
- **Durante l'uso restano circa 50 KB di RAM interna liberi**, anche con la microSD montata. Water simula su celle di 4 × 4 pixel
  invece che 2 × 2 per starci.

**Con un modulo vero** (un LAFVIN 3,2", la scheda MSP3218 di lcdwiki) e fili volanti, Nucleo va a 60 fps senza
frame persi nelle scene stabili. Gli 80 MHz reggono, la riga di scansione si legge 47 volte su 47, e il touch non
ha avuto bisogno di calibrazione. Il display si può montare capovolto: lo imposta `sdkconfig.esp32.board`, solo
per la build della scheda; l'emulatore tiene il modulo nel suo verso.

Il modulo ha scoperto tre cose che l'emulatore non poteva mostrare:
- **Bastava una lettura per far diventare bianco lo schermo.** Nucleo tiene basso il CS del pannello, quindi il
  controller conta i bit senza interruzioni. Le letture con il ciclo fittizio (04h, 09h, 45h) durano un clock
  più dei 24 che Nucleo fornisce. Il comando seguente arriva sfasato di un bit, e da lì ogni comando e ogni
  pixel è spazzatura. Ora il CS sale e riscende dopo ogni lettura, e il conteggio riparte da zero.
- **Il divisore del frame rate deve restare a 1.** Con l'oscillatore diviso per 2 (B1h 01 ..) il controller dice
  display acceso, sonno finito e booster a posto, ma il vetro resta bianco. Ora Nucleo usa l'oscillatore pieno.
- **L'oscillatore del pannello è più veloce del 16%.** Rinfrescava a 71 Hz invece di 61, e a quel ritmo lo
  schermo intero (15,4 ms di bus a 80 MHz) non sta più in un refresh. All'avvio Nucleo misura il ritmo vero e
  allunga la pausa verticale (B5h) per portarlo a 60 Hz. Una pausa più lunga lascia anche più tempo per
  scrivere senza strappi.

La retroilluminazione si regola dal GPIO21, che sul modulo comanda un transistor. Lo slider della luminosità si
ferma al 20%, circa il 4% della luce, così lo schermo non si spegne per sbaglio. Il PWM va a 300 kHz: a 20 kHz i gradini
della corrente del LED disturbavano l'alimentazione del modulo, e sotto il 100% la scrittura a 80 MHz perdeva bit
(31 strisce su 80 rovinate al 50%, misurato rileggendo la memoria del pannello; nessuna a 300 kHz). Il pannello emulato ora risponde
alle letture dei registri (0Ah, 0Bh, 0Ch, 0Dh, 0Fh, D3h) come questo modulo. Non modella ancora lo sfasamento di un
bit né l'oscillatore dimezzato.

### L'emulatore ESP32 + ILI9341

`tools/esp32.sh emu` fa girare il firmware per ESP32 così com'è, lo stesso binario che va sulla scheda,
in una nuova macchina QEMU, `esp32-ili9341` (`hw/xtensa/esp32_ili9341.c.inc`). È l'ESP32 di Espressif con quello che aggiunge il modulo:
- **i controller SPI generici** SPI2 e SPI3 con il loro DMA (`hw/ssi/esp32_gpspi.c`), come li programma il
  driver `spi_master` di ESP-IDF. Ogni transazione dura quanto dice il registro del clock: un frame a
  80 MHz prende 15,4 ms, come sulla scheda;
- **l'ILI9341** su SPI3: refresh a 59 Hz, riga di scansione leggibile col comando 45h, ID 00 93 41, BGR e
  MADCTL come sul modulo;
- **il touch XPT2046** su SPI2: il mouse è il dito;
- **la microSD in modalità SPI** sullo stesso bus (`--sd IMG`). Al modello di scheda di QEMU sono servite
  tre correzioni per rispondere al driver `sdspi` di ESP-IDF come una scheda vera (`hw/sd/sd.c`,
  `hw/sd/ssi-sd.c`). Ha anche i tempi del modulo vero: un'attesa prima di ogni blocco letto, il tempo
  "occupato" dopo ogni blocco scritto, ed errori di CRC sopra i 5 MHz come sul modulo collegato con i
  cavetti, così anche qui il firmware scende a 5 MHz. Misurato a `--cpu-mhz 240 --bench`: 402 KB/s in
  lettura grezza, 243 in lettura di file e 275 in scrittura, contro 405, 249 e 273 sulla scheda;
- **l'I2S0** con il suo DMA, in modalità PDM su GPIO25 (`hw/audio/esp32_i2s.c`): Music e Piano suonano
  dagli altoparlanti del Mac, alla frequenza che danno i divisori del clock (44.102,8 Hz per 44,1 kHz, come
  sul chip);
- **il tasto BOOT** su GPIO0: B o Spazio;
- **gli eFuse** di un ESP32-D0WD-V3 (revisione 3.0) e un indirizzo MAC suo.

```bash
tools/esp32.sh emu --sd run/media.img           # finestra, 240 × 320 a 2×
tools/esp32.sh emu --real-size                  # finestra grande quanto un modulo da 2,8"
tools/esp32.sh emu --bench --headless --fresh   # benchmark a copione a 240 MHz, tempo virtuale esatto
tools/esp32.sh emu-s3                           # la build leggera compilata per l'S3, su un vetro 240 × 320
```

**Misurato nell'emulatore** (`--bench --sd run/media.img`, 240 MHz, tempo virtuale esatto, 34 scene con Music e
Water mentre suona un brano):
- **Nessun frame perso su 4.937 refresh, nessuno strappato.**
- **Water qui non perde frame, sulla scheda vera ne perde 15:** i suoi frame prendono 16–18 ms e il ritmo
  regge solo costruendo la scena dopo durante le ultime strisce. L'emulatore non fa pagare la lettura della
  foto dalla flash. Glyph, il cui campo di punti ora copre tutti i 240 px di larghezza, è nella stessa
  situazione: frame da 16,4 ms, quindi anche lui potrebbe perderne qualcuno sulla scheda.
- **La rotazione dei punti 3D prende 6,8 ms per frame, 7,4 sul chip vero.** L'emulatore è un po'
  ottimista, come per l'S3.

L'emulatore ha anche trovato un difetto che la scheda senza microSD non poteva mostrare. Con la scheda
montata il FAT teneva buffer da 4 KB per ogni file apribile e lasciava 13 KB di RAM: Water non partiva e gli
MP3 non si aprivano. Ora i buffer sono della misura dei settori della scheda (512 byte) e restano liberi 49 KB.

**Water mentre suona la musica.** Durante un brano il lettore MP3 tiene 39 KB, 28 dei quali per lo stato del
decoder di Espressif, che non si può ridurre. Restano liberi 15 KB, non abbastanza per le tre superfici da
10 KB di Water. Allora Water simula su celle 8 × 8 (5 × 5 se c'è posto) ma disegna comunque a blocchi 4 × 4,
con la pendenza interpolata fra i centri delle celle: l'aspetto è quello del modo normale. Nell'emulatore
quella scena disegna in 12,2 ms, non perde frame e l'audio non ha buchi. Sulla scheda, dove Water è già al
limite, resta da misurare.

**Files e Music si contendono gli stessi pochi KB.** Files riservava 14 KB per la lista di qualunque
cartella e li teneva anche ad app chiusa. Mentre suonava un brano non trovava un blocco così grande e restava
su READING. Aperto prima del brano, lasciava il decoder MP3 senza i suoi 28 KB contigui, e Music saltava tutti
i brani in silenzio. Ora la lista cresce con la cartella (meno di 2 KB per pochi file) e si libera quando l'app
si chiude. Se il decoder non trova comunque la memoria, Music si ferma su quel brano e lo dice.

**Interrupt SPI e core.** Nell'emulatore il firmware a volte andava in crash all'avvio, subito dopo il
montaggio della scheda (LoadProhibited in `spi_bus_lock_bg_exit`). Il blocco del bus di ESP-IDF passa il bus
fra l'interrupt e un task che fa transazioni sincrone. Se il task gira sull'altro core, può rilasciare il bus
mentre l'interrupt sta ancora uscendo, e l'interrupt legge un dispositivo che non c'è più. Il display fa questo
scambio a ogni striscia, la microSD a ogni lettura. Ora entrambi i bus hanno l'interrupt sul core 1, con la UI e
il decoder, e tutto ciò che li usa gira lì, compreso l'avvio del display. L'emulazione allarga la finestra, ma
la gara è del chip: ora 10 avvii su 10 sono puliti, prima ne andava in crash circa uno su tre. Un crash lasciava
anche alto l'interrupt I2S dell'emulatore, e il firmware si riavviava in ciclo: era colpa del modello, ed è
corretto.

**Un Mac che mette in pausa l'emulatore.** Lasciata aperta due ore con lo schermo spento, la finestra è finita a
riavviarsi in ciclo. macOS aveva fermato QEMU per un attimo: la scadenza del watchdog degli interrupt è passata
prima che le CPU potessero alimentarlo, e il firmware è andato in panic. Il riavvio ha poi scoperto due lacune
nei modelli di Espressif. Il timer group conservava un interrupt del watchdog di prima del panic, e il registro
DPORT con cui ESP-IDF resetta le periferiche all'avvio (`PERIP_RST_EN`) non faceva nulla. Sul chip quel reset
cancella l'interrupt; nell'emulatore il gestore del watchdog dei task partiva prima di esistere, a ogni avvio.
Ora entrambe sono corrette. In tempo reale, inoltre, i watchdog ripartono quando la loro scadenza è passata da
più di 50 ms: vuol dire che si è fermato il Mac, non il firmware. Un firmware bloccato davvero li fa scattare
come prima, e il benchmark a tempo esatto non cambia.

## Struttura

```
esp32s3-lcd147        script di avvio
tools/boardctl.py     controllo da script (touch, BOOT, batteria, inclinazione, screenshot)
tools/qbt.sh          backtrace GDB dei due core (emulatore avviato con --gdb)
tools/idfenv.sh       attiva ESP-IDF v5.5 (~/esp/esp-idf, toolchain in ~/.espressif)
tools/apps.sh, stress.sh, demo.sh   prove e giri guidati di Nucleo
tools/esp32.sh        ESP32 + ILI9341: collegamenti, build, caricamento, benchmark, emulatore
tools/demo-video.sh   video e screenshot del prodotto (build NUCLEO_DEMO, registrazione del pannello)
tools/web-screens.sh  screenshot dell'app web Sync (Chrome senza finestra su tools/websim.py)
tools/mkphoto.py      foto per l'app Water (172×320 RGB565 con dithering)
tools/mkmedia.sh      musica e video nei formati di Nucleo, immagine microSD
tools/media.sh        giro guidato di Music e Video (screenshot, log, WAV del buzzer)
tools/newapps.sh      giro guidato di Sync (con caricamenti veri), Photos, Files, libreria Video
tools/bench-board.sh  il benchmark sulla scheda vera, con la velocita' di PSRAM e flash misurata sul chip
tools/setup.sh        tutto da zero: ambiente di build, ffmpeg, QEMU di Espressif con la patch
tools/websim.py       la webapp della sincronizzazione con un'API simulata su una cartella
tools/spotsim.py      le API di Spotify simulate, per l'app Spotify senza un account
tools/claudesim.py    la Messages API di Claude simulata, per l'app Claude (chat e app scritte da Claude)
tools/nscript/        NucleoScript sul Mac: prove dell'interprete, memoria di uno script, .js -> .par, esempi
tools/webtest/        prove della webapp in Chrome senza finestra (conversioni validate con ffprobe,
                      struttura degli MP4 confrontata con il formato di Nucleo, giro dell'interfaccia)
tools/media/          ffmpeg (micromamba, separato dall'ambiente di build)
media/src/            originali scaricati (uno per cartella, con la licenza)
media/sd/             contenuto della microSD (music/, video/, photos/, CREDITS.txt)
os/                   Nucleo (progetto ESP-IDF); os/web: la webapp della sincronizzazione;
                      os/sdkconfig.board: la build con il Wi-Fi per la scheda vera
env.sh                ambiente di build di QEMU (micromamba in tools/env, senza sudo)
qemu/                 QEMU Espressif + modelli nuovi (patch completa: esp32s3-lcd147-qemu.patch)
ref/                  repository Waveshare (demo, firmware di fabbrica, schema 1.47B)
fw/                   demo Waveshare compilate con ESP-IDF (ELF con simboli per il debug)
state/                flash di lavoro e log per firmware
run/                  immagini e log dei collaudi (run/sd.img: microSD FAT32 da 64 MB,
                      run/media.img: microSD con gli esempi di Music e Video)
```

Un firmware nuovo (cartella di build) aggiorna nella flash di lavoro solo bootloader, tabella delle
partizioni e app, come `idf.py flash` sulla scheda: NVS (Wi-Fi di casa, login di Spotify) e dati
restano. `--fresh` riparte da una flash vuota.

Per ricompilare QEMU dopo una modifica:

```bash
source env.sh && ninja -C qemu/build qemu-system-xtensa
```
