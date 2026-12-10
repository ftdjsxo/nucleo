/*
 * Nucleo - scheda e funzioni della build
 *
 * - NUCLEO_BOARD_ILI9341: ESP32 (WROOM-32) con il modulo ILI9341 240x320 SPI e touch XPT2046.
 * - NUCLEO_FULL: le app che vogliono la PSRAM o la rete (Video, Photos, Spotify, Sync). Le schede
 *   senza PSRAM hanno la versione leggera; -D NUCLEO_LITE=1 la forza anche sull'S3, per provarla
 *   nell'emulatore.
 * - NUCLEO_HAS_PIE: kernel vettoriali dell'ESP32-S3 (pie.S); -D NUCLEO_NO_PIE=1 li spegne per
 *   misurare il codice scalare, quello che gira sull'ESP32.
 */
#pragma once
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32
#define NUCLEO_BOARD_ILI9341 1
#else
#define NUCLEO_BOARD_ILI9341 0
#endif

#if CONFIG_SPIRAM && !defined(NUCLEO_LITE)
#define NUCLEO_FULL 1
#else
#define NUCLEO_FULL 0
#endif

/* Profilo del firmware (kernel.h): Rete con -D NUCLEO_NET=1, altrimenti Grafica */
#ifndef NUCLEO_NET
#define NUCLEO_NET 0
#endif

#if CONFIG_IDF_TARGET_ESP32S3 && !defined(NUCLEO_NO_PIE)
#define NUCLEO_HAS_PIE 1
#else
#define NUCLEO_HAS_PIE 0
#endif

/* Memoria grande: nella PSRAM se c'e', altrimenti nella RAM interna */
#include "esp_heap_caps.h"
#define big_malloc(n)       heap_caps_malloc_prefer((n), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_8BIT)
#define big_calloc(n, s)    heap_caps_calloc_prefer((n), (s), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_8BIT)

/*
 * Codice caldo in IRAM, tranne nel profilo Rete: li' la IRAM libera ospita la copertina di Spotify
 * (32 KB contigui, spotify_lite.c) e il codice del light sleep. Water non ci gira mai (passa a
 * Grafica) e la copertina si disegna bene anche dalla flash.
 */
#include "esp_attr.h"
/* le funzioni del disegno nella IRAM: i 60 fps (nel firmware unico, con la radio, ci stanno ancora) */
#define HOT_IRAM IRAM_ATTR
