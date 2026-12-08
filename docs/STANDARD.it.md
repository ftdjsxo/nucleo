# Lo standard Nucleo

*Versione 0.1. [English](STANDARD.md)*

Nucleo è un sistema operativo con interfaccia grafica per schede ESP32-S3 con un piccolo display. Questo documento definisce cosa intende Nucleo per *fluido*, come lo si misura e quali componenti e regole di movimento usa ogni schermata. Un'app, o il porting su un'altra scheda, è conforme a Nucleo quando rispetta tutti i requisiti segnati **deve**.

I numeri vengono dal codice in `os/main` e dal benchmark di riferimento. Se questo documento e il codice non coincidono, l'errore è nel codice.

## 1. Hardware di riferimento

| | |
|---|---|
| Scheda | Waveshare ESP32-S3-Touch-LCD-1.47 |
| SoC | ESP32-S3, 2 × Xtensa LX7 a 240 MHz, estensione vettoriale PIE |
| Memoria | 512 KB di SRAM interna, 8 MB di PSRAM octal, 16 MB di flash |
| Display | JD9853, 172 × 320, RGB565, SPI a 4 fili a 80 MHz, refresh del pannello a 60 Hz (338 linee per frame) |
| Touch | AXS5106L, I²C, letto una volta per frame |
| Audio | buzzer passivo sul GPIO2, pilotato dall'I2S0 in PDM a 52 083 Hz |
| Memoria di massa | microSD su SDMMC a 4 bit, 40 MHz, FAT32 con nomi lunghi |
| Radio | Wi-Fi 2,4 GHz e Bluetooth LE 5.0 (niente Bluetooth classico, niente LE Audio) |

Sulle altre schede ESP32-S3 le regole restano le stesse. Cambiano solo i numeri legati al pannello: risoluzione, velocità del bus, refresh.

**Profilo leggero: ESP32 + ILI9341.** L'ESP32 classico senza PSRAM, con un modulo ILI9341 240 × 320 SPI, fa girare la stessa shell senza Video, Photos, Spotify e Sync.
- **Bus:** uno schermo intero vuole 15,4 ms di SPI a 80 MHz, il 92% di un refresh a 59,3 Hz. Gli aggiornamenti a schermo intero possono quindi durare più di un frame dall'inizio alla fine, purché nessun refresh vada perso: la scena successiva si costruisce mentre le ultime strisce sono sul bus.
- **Misurato sul chip:** 0 frame persi in tutte le scene del benchmark tranne Water (vedi il README).

## 2. Requisiti di fluidità

**F1. Ritmo dei frame.** L'interfaccia **deve** girare a 60 frame al secondo, agganciata al refresh del pannello, con 16,67 ms per frame. Un frame si presenta solo se sta nella scansione: le righe cambiate vanno al pannello davanti o dietro al fascio, mai a cavallo. Sulla scheda di riferimento la posizione del fascio si legge con il comando `45h` del pannello; un pin TE funziona allo stesso modo.

**F2. Nessun frame perso.** Nel benchmark di riferimento (§3) ogni scena **deve** avere 0 frame oltre il budget e 0 frame persi a 240 MHz. Nel profilo pessimistico (125 MHz) le parti in corso di ogni scena (scorrimenti, video, animazioni) **devono** avere 0 frame persi. Solo i primi frame di una transizione che ridisegna tutto lo schermo (apertura o chiusura di un'app, comparsa della schermata di blocco) possono perderne al massimo pochi.

**F3. Nessuno strappo.** Nessun refresh può mostrare due frame diversi. Il pannello emulato conta i refresh strappati. A 240 MHz il benchmark **deve** riportarne 0.

**F4. Input.** Il dito si legge una volta per frame e si ricampiona all'istante del frame. Una pressione **deve** dare un riscontro (la scala della pressione, §5.4) dal frame successivo. Al rilascio la velocità del dito passa a molle e scorrimenti. Il task della UI **non deve mai** aspettare memoria di massa, rete o decoder.

**F5. Audio.** L'uscita audio **deve** essere continua: niente buchi, niente buffer ripetuti. Il mixer ha la priorità più alta del sistema. Pausa e ripresa usano una rampa di 5 ms, così non ci sono click.

**F6. Video.** Il video **deve** andare alla sua cadenza (30 fps) senza saltare fotogrammi. L'orologio del video segue l'audio che esce davvero dall'altoparlante: salta se l'errore supera 120 ms, altrimenti corregge del 6% per frame.

**F7. Lavoro in sottofondo.** Decodifica, file, rete e immagini **devono** girare su task o code proprie. I risultati arrivano alla UI pubblicati e interi: un doppio buffer o un messaggio, mai una struttura scritta a metà.

**F8. Misurato, non supposto.** Una modifica che tocca il percorso del frame **deve** essere misurata con il benchmark in entrambi i profili di CPU prima di entrare. Un porting **deve** essere misurato sulla sua scheda vera (§3.3).

## 3. Come si misura la fluidità

### 3.1 Il benchmark

`tools/bench.sh` compila Nucleo con `NUCLEO_AUTOPILOT=1`. Un copione dentro il firmware (`os/main/autopilot.c`) fa sempre gli stessi gesti, scanditi dall'orologio del firmware, in più di cinquanta scene: tutte le app, scorrimenti, transizioni, centro di controllo, musica, video, foto e schermata di blocco. Per ogni scena stampa:

| Colonna | Significato |
|---|---|
| frame | refresh nella scena |
| ridis. | frame davvero ridisegnati (rettangoli cambiati) |
| medio / max | tempo medio e peggiore del frame, dall'inizio del lavoro alla fine del trasferimento |
| render | tempo di rasterizzazione |
| >16.7 | frame oltre i 16,67 ms |
| persi | refresh senza niente di nuovo quando un frame era atteso |

L'ultima riga riporta i refresh del pannello e quanti sono stati strappati.

### 3.2 L'emulatore e i suoi limiti

Di solito il benchmark gira in QEMU con le periferiche della scheda di riferimento modellate (`esp32s3-lcd147`), a tempo virtuale esatto: un'istruzione per passo di tempo (`--cpu-mhz 240 --bench`). Bus SPI, scansione del pannello, I2S, DMA e timer mantengono i loro tempi veri.

Cosa l'emulatore **non** modella, e dove è ottimista:

- **Cicli della CPU.** Ogni istruzione costa un ciclo. Sul chip load, salti, moltiplicazioni e divisioni costano di più. In più i "240 MHz" di QEMU sono un passo a potenza di due, quindi in realtà 250 MHz.
- **Memoria.** In QEMU cache miss, PSRAM e flash non costano niente. Sul chip una copia fatta dalla CPU fra PSRAM e RAM interna va a circa 40–55 MB/s, e fra PSRAM e PSRAM a circa 25 MB/s. Leggere dalla PSRAM un frame intero 172 × 320 (110 KB) costa quindi circa 2–3 ms sulla scheda e quasi niente in QEMU.
- **Latenza della microSD.** Sul chip ogni comando costa circa 0,1–0,2 ms; in QEMU è gratis.

Secondo i numeri pubblicati da Espressif per l'ESP32-S3, la decodifica JPEG vera è circa il 20–40% più lenta che nell'emulatore. Il **profilo pessimistico** (`--mhz 125`, metà della velocità della CPU) è il margine di sicurezza per questi effetti. Non ne è la prova.

### 3.3 Verifica sulla scheda vera

Il riferimento è la scheda. `tools/bench-board.sh PORTA` compila lo stesso benchmark per la scheda vera, lo carica dalla USB e raccoglie la stessa tabella. La build del benchmark misura anche, sul chip, la velocità delle copie fra RAM interna, PSRAM e flash, e la stampa come `memoria:`.

Una versione è conforme quando la tabella della scheda rispetta F2 e F3. Dove scheda ed emulatore non coincidono vince la scheda, e si corregge il modello dell'emulatore o il margine del profilo pessimistico.

## 4. Regole di architettura

Sono il modo in cui Nucleo rispetta il §2. Le app le **devono** seguire.

### 4.1 Priorità (`runloop.h`)

| Coda / task | Core | Priorità | A cosa serve |
|---|---|---|---|
| audio | 0 | 21 | mixer: un buco nell'audio si sente più di un frame perso |
| main (UI) | 1 | 20 | input, animazioni, scena, disegno; nient'altro |
| input | 0 | 19 | touch |
| render | 0 | 18 | secondo rasterizzatore delle strisce del frame |
| interactive | 0 | 16 | lavoro che serve al frame successivo (simulazioni) |
| vdec | 0 | 12 | decodifica video |
| media | 1 | 10 | decodifica della musica, scansione della libreria |
| utility | 0 | 8 | lavoro atteso ma non legato al frame (sensori, cartelle, foto, rete, Spotify) |
| background | 0 | 2 | log, statistiche |

Il task della UI non si blocca mai. Con `rl_async()` il lavoro va su una coda di sottofondo, con `rl_main_async()` il risultato torna all'inizio di un frame.

### 4.2 Disegno

- **Display list e rettangoli cambiati.** Ogni frame costruisce una lista di comandi di disegno. Si ridisegnano solo le zone i cui comandi sono cambiati.
- **Strisce.** Strisce da 32 righe ruotano su quattro buffer DMA in RAM interna. Rasterizzano entrambi i core mentre la striscia precedente è sul bus.
- **Kernel vettoriali.** Riempimenti, miscele e sfumature girano sull'unità vettoriale PIE (`pie.S`, 8–16 pixel per istruzione). All'avvio ogni kernel viene confrontato con il codice scalare.
- **Le immagini si copiano, non si miscelano.** Foto, fotogrammi, copertine e miniature si disegnano copiando righe opache (`gfx_custom`). Le transizioni con immagini passano *dal nero* o scorrono sopra un livello scurito. Miscelare un'immagine pixel per pixel passa dal codice scalare, che è lento.
- **Niente colonne trasparenti strette.** Un rettangolo trasparente largo pochi pixel finisce sul codice scalare a ogni riga. Le sfumature sopra le immagini si applicano durante la copia, con l'alfa per colonna (`gfx_shade_span`).
- **Il testo è ASCII.** I font coprono 32–126. Nomi e titoli si convertono in ASCII (`media_fold`).

### 4.3 Memoria

I buffer grandi (fotogrammi, foto, copertine, tabelle dei campioni, JSON) stanno in PSRAM. I buffer DMA e le strutture usate di continuo stanno in RAM interna. Una lettura dalla PSRAM grande quanto lo schermo costa circa 2–3 ms sul chip (§3.2) e **deve** essere contata nel budget del frame.

La RAM interna è la risorsa scarsa: con la rete accesa ne restano poche decine di KB. Da lì vengono le pile dei task e i buffer dei client HTTP. I task di lavoro e le connessioni di un'app **devono** finire quando l'app si chiude (`close`), così chi viene dopo (il server di Sync vuole una pila di 8 KB) trova la memoria. Le cache in PSRAM possono restare.

### 4.4 Memoria di massa, rete, media

- **I file** si scrivono con un nome temporaneo e si rinominano quando sono completi.
- **La libreria** ha due copie e si rilegge una volta sola dopo una serie di modifiche.
- **Le connessioni HTTPS** restano aperte fra una richiesta e l'altra, una per server.
- **Se un server chiede di rallentare** (HTTP 429, `Retry-After`), si rispetta l'attesa.
- **I file video** usano il fast seek di FatFs, con letture allineate ai settori per la DMA diretta.

## 5. Componenti UI/UX

### 5.1 Area e griglia

| | |
|---|---|
| Area | 172 × 320 in verticale. Le app multimediali (video, foto girate) usano 320 × 172 in orizzontale, con la scheda girata a sinistra |
| Margini | 8 px dai bordi dello schermo |
| Spazi | 8 px fra i tile, 6 px fra le righe di un elenco (4 px negli elenchi fitti), 2 px nelle griglie di miniature |
| Barra di stato | 24 px, nascosta nelle app a schermo intero |
| Aree di tocco | almeno 34 × 34 px, 44 px o più per le azioni principali |

### 5.2 Colori

| Nome | Valore | Uso |
|---|---|---|
| `C_BG` | `#000000` | sfondo |
| `C_TILE` | `#161616` | tile, righe, tasti |
| `C_TILE2` | `#262626` | stato premuto, pillole, superfici secondarie, binari |
| `C_TEXT` | `#F4F4F4` | testo e icone principali |
| `C_TEXT2` | `#8E8E8E` | testo secondario, etichette |
| `C_TEXT3` | `#3C3C3C` | testo terziario, punti spenti |
| Accento | `#FF5A1F` arancione (predefinito), `#E8192C` rosso, `#F4F4F4` bianco | lo stato attivo; un solo accento, scelto nelle impostazioni |

Un'app che rappresenta un marchio può usarne il colore al posto dell'accento. Spotify usa `#1ED760`.

### 5.3 Tipografia

- **Testo:** Space Grotesk (OFL), convertito in bitmap durante la build in quattro misure:

| Font | Ascesa / discesa / riga | Uso |
|---|---|---|
| `font_label` | 10 / 3 / 13 px | etichette maiuscole, sottotitoli, dati (spaziatura 0,4–2,0) |
| `font_body` | 13 / 4 / 17 px | titoli degli elenchi, pulsanti |
| `font_title` | 17 / 5 / 22 px | valori grandi |
| `font_head` | 24 / 8 / 32 px | titoli di pagina |

- **Matrice di punti:** una griglia 5 × 7 di punti tondi (`gfx_dottext`, `gfx_doticon`). Si usa per l'orologio, i titoli delle pagine, i contatori e le icone delle app.
  - Orologio: passo 6,2 px, punto 4,6 px, punti spenti al 10%.
  - Titoli: passo 2,4 px, punto 1,9 px.
  - Icone delle app: 7 × 7 punti.

### 5.4 Movimento

Ogni animazione è una molla con *response* (il periodo senza smorzamento, in secondi) e *damping* (la frazione dello smorzamento critico). Si può interrompere in qualunque momento conservando la velocità, come in SwiftUI. I valori standard:

| Movimento | Response / damping |
|---|---|
| Pressione (dito giù) | 0,20 / 1,00 |
| Rilascio | 0,38 / 0,58 |
| Apertura di un'app (zoom dal tile) | 0,36 / 0,88 |
| Chiusura di un'app | 0,34 / 0,90 |
| Pagina o pannello che entra, centro di controllo | 0,34 / 0,90–0,92 |
| Interruttore | 0,30 / 0,78 |
| Pulsante a scelta | 0,26 / 0,85 |
| Rimbalzo dei tile | 0,35 / 0,60 |
| Retroilluminazione | 0,60 / 1,00 |

- **Scala della pressione:** tile 0,95, righe 0,96, pillole 0,92, pulsanti tondi 0,86, tasti del tastierino 0,88.
- **Scorrimento:** segue UIScrollView. Decelerazione 0,998 al millisecondo, effetto elastico con c = 0,55, molla di rientro 0,55 / 1,00.
- **Meno movimento:** l'impostazione "Less motion" sostituisce gli zoom con passaggi diretti.

### 5.5 Componenti

| Componente | Specifica |
|---|---|
| Tile | `C_TILE`, raggio 18, etichetta in `font_body`, icona 7 × 7 a punti |
| Riga di elenco | alta 44–56 px, raggio 12–14, titolo `font_body`, sottotitolo `font_label` `C_TEXT2`; la riga attiva nell'accento con tre barre che si muovono |
| Pulsante indietro | `ui_draw_back()`: pillola `C_TILE2` alta 28 px, freccia di cinque punti, etichetta maiuscola con la destinazione ("LIBRARY", "SETTINGS"), in alto a sinistra a (8, 10–12) |
| Pulsante a pillola | alto 26–40 px, completamente arrotondato; le azioni principali nell'accento con testo nero |
| Pulsante tondo | il principale è un cerchio di 52–56 px nell'accento con l'icona nera; le icone secondarie in `C_TEXT` |
| Interruttore | binario di 40 × 24 px che passa all'accento, manopola di 19 px su una molla |
| Slider | binario di 4–6 px in `C_TILE2`, riempimento in `C_TEXT` o nell'accento, manopola di 14–16 px che cresce mentre la si trascina |
| Barra di avanzamento | binario di 4 px che diventa 6 px mentre si trascina, manopola da 8 a 16 px |
| Freccia | cinque punti: verso destra si entra in una pagina, verso sinistra si torna indietro |
| Barre di attività | tre barre di 3,5 px che si muovono con l'audio: "questo sta suonando" |
| Stato vuoto | parola a punti (passo 3,0) e sotto una riga in `font_label` |
| Pannello | a schermo intero, entra dal basso o da destra sopra la pagina, con il pulsante indietro |
| Tastierino | griglia 3 × 4 di cerchi di 34 px con cifre a punti, "CANCEL" e cancellazione a punti |
| Titolo scorrevole | i titoli più larghi del loro spazio scorrono dopo 2,5 s a 28 px/s, con 36 px di spazio |
| Testo troppo lungo | nelle righe, nelle pillole e negli altri spazi fissi il testo che non ci sta finisce con "..." (`ui_row_text()`, `ui_fit()`), mai tagliato a metà lettera dal ritaglio; si ferma prima delle barre o della freccia della riga, e il sottotitolo lascia la parte secondaria (il proprietario) prima di quella principale (il numero). Scorrono solo i titoli dei lettori |
| Griglia di miniature | 3 colonne di quadrati di 56 px, 2 px di spazio, ritaglio al centro |
| Comandi multimediali | in orizzontale; sfumature sopra e sotto applicate durante la copia del fotogramma; spariscono dopo 3 s |

### 5.6 Gesti e navigazione

| Gesto | Effetto |
|---|---|
| Scorrimento in su dagli ultimi 28 px in basso | chiude l'app (home) |
| Scorrimento verso destra dai primi 14 px a sinistra | chiude l'app (indietro) |
| Trascinamento in giù dai primi 26 px in alto | centro di controllo (12 px nelle app a schermo intero, perché i loro pulsanti in alto restino usabili; disattivato nelle app in orizzontale) |
| Pulsante BOOT | blocca |
| Scorrimento in su sulla schermata di blocco | sblocca, o mostra il tastierino |

Dentro le app gli scorrimenti orizzontali cambiano pagina e quelli verticali scorrono il contenuto. La scelta si fa nei primi 8 px di movimento.

### 5.7 Il contratto delle app (`apps.h`)

Un'app è un `app_t`. Fornisce `prepare` (il lavoro pesante una tantum, fuori dal thread della UI), `open`, `close`, `frame(now, dt)`, `draw(ox, oy)` e `touch(phase, x, y, vx, vy)`, più i flag `fullscreen` e `landscape`.

- `draw` costruisce solo comandi. **Non deve** fare I/O né allocare memoria a ogni frame.
- `frame` fa avanzare le molle e legge lo stato pubblicato dai task in sottofondo.
- Servizi della shell:
  - `ui_accent()`, `ui_draw_back()`, `ui_switch_app()`;
  - `ui_clock_hm()`, `ui_date_text()`;
  - il run loop e i moduli media, rete e Spotify.

## 6. Lista di conformità per un'app nuova

- [ ] Niente di bloccante in `frame`, `draw` o `touch`; l'I/O gira su code o task.
- [ ] Immagini disegnate con copie opache; transizioni dal nero o a scorrimento.
- [ ] Colori, font, molle e scale della pressione presi dal §5.
- [ ] Un pulsante indietro su ogni pagina che non sia la prima dell'app.
- [ ] Stati vuoto, in caricamento ed errore disegnati come al §5.5.
- [ ] Task di lavoro e connessioni finiscono con `close`; il testo lungo finisce con "..." (§4.3, §5.5).
- [ ] Scene aggiunte al benchmark in `autopilot.c`; 0 frame persi a 240 MHz e F2 rispettato a 125 MHz.
- [ ] Misurata sulla scheda vera con `tools/bench-board.sh` prima della pubblicazione.
