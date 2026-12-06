# Licensing / Licenze

*[Italiano più sotto](#italiano)*

## English

**Nucleo** — the firmware in `os/`, the Sync web app in `os/web/` (except `os/web/vendor/` and `os/web/fonts/`), the scripts in `tools/` and the documentation — is free software: you can redistribute it and/or modify it under the terms of the **GNU General Public License version 3** as published by the Free Software Foundation (see [LICENSE](LICENSE)).

### Additional permission under GNU GPL version 3, section 7

Nucleo is built with the ESP-IDF framework and runs only on Espressif chips. Some of the components it links with are distributed by Espressif as binary libraries under their own licenses: the Wi-Fi, Bluetooth and PHY libraries of ESP-IDF, **esp_audio_codec** and **esp_new_jpeg**.

If you modify Nucleo, or any covered work, by linking or combining it with the ESP-IDF framework or with Espressif Systems' libraries and components for its chips (including the Wi-Fi, Bluetooth and PHY libraries, esp_audio_codec and esp_new_jpeg), the licensors of Nucleo grant you additional permission to convey the resulting work. The Corresponding Source for a non-source form of such a combination shall include the source code of the covered work and of those libraries where their source code is available, and need not include the source code of libraries that Espressif distributes only in binary form.

### Other parts of this repository

| Part | License |
|---|---|
| `esp32s3-lcd147-qemu.patch` (changes to QEMU, including the new board and device models) | GPL-2.0-or-later, like QEMU |
| `os/assets/SpaceGrotesk.ttf`, `os/web/fonts/` | SIL Open Font License 1.1 (`os/assets/OFL.txt`) |
| `os/web/vendor/lame.min.js` (lamejs, MP3 encoder) | LGPL-3.0 (`os/web/vendor/lame.LICENSE`), served unmodified as a separate file |
| `esp_audio_codec`, `esp_new_jpeg` (downloaded by the ESP-IDF component manager, not in this repository) | Espressif's licenses: use with Espressif products |
| ESP-IDF | Apache-2.0 |
| `media/sd/` sample music, videos and photos, the Water photo in `os/main/photo.c` | public domain or CC0 (`media/sd/CREDITS.txt`) |

## Italiano

**Nucleo** — il firmware in `os/`, la webapp di Sync in `os/web/` (tranne `os/web/vendor/` e `os/web/fonts/`), gli script in `tools/` e la documentazione — è software libero: puoi ridistribuirlo e/o modificarlo secondo i termini della **GNU General Public License versione 3** pubblicata dalla Free Software Foundation (vedi [LICENSE](LICENSE)).

### Permesso aggiuntivo secondo la sezione 7 della GNU GPL versione 3

Nucleo è costruito con ESP-IDF e gira solo sui chip Espressif. Alcuni dei componenti con cui viene collegato sono distribuiti da Espressif come librerie binarie con licenze proprie: le librerie Wi-Fi, Bluetooth e PHY di ESP-IDF, **esp_audio_codec** ed **esp_new_jpeg**.

Se modifichi Nucleo, o qualunque opera coperta, collegandolo o combinandolo con ESP-IDF o con le librerie e i componenti di Espressif Systems per i suoi chip (comprese le librerie Wi-Fi, Bluetooth e PHY, esp_audio_codec ed esp_new_jpeg), i licenzianti di Nucleo ti concedono il permesso aggiuntivo di distribuire l'opera risultante. Il Sorgente Corrispondente di una forma non sorgente di questa combinazione deve comprendere il codice sorgente dell'opera coperta e di quelle librerie quando il loro sorgente è disponibile, e può non comprendere il sorgente delle librerie che Espressif distribuisce solo in forma binaria.

Fa fede il testo inglese.

### Le altre parti del repository

Vedi la tabella nella sezione inglese: la patch di QEMU è GPL-2.0 o successiva come QEMU, Space Grotesk è OFL-1.1, lamejs è LGPL-3.0 (servito non modificato come file a parte), i componenti Espressif hanno le loro licenze, i contenuti di esempio sono di pubblico dominio o CC0.
