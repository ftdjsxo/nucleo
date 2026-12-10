/*
 * Nucleo - display: stessa interfaccia per tutte le schede
 *
 * - Waveshare ESP32-S3-Touch-LCD-1.47 (lcd.c): JD9853 172x320, GPSPI2 + GDMA programmati
 *   direttamente, strisce concatenate dall'interrupt senza buchi.
 * - ESP32 (WROOM-32) + modulo ILI9341 240x320 SPI (lcd_ili9341.c): VSPI sui pin IOMUX, DMA del
 *   driver SPI di ESP-IDF.
 * In entrambi: CS fisso basso (unico dispositivo sul bus), D/C da GPIO, pixel gia' nell'ordine
 * di byte del pannello (RGB565 big endian).
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "nucleo_cfg.h"

#if NUCLEO_BOARD_ILI9341
#define LCD_W           240
#define LCD_H           320
#define LCD_SPI_HZ      (CONFIG_NUCLEO_LCD_SPI_MHZ * 1000000)
#define LCD_NAME        "ILI9341  240X320"
#else
/* NUCLEO_GLASS_240: prova nell'emulatore con un vetro 240x320 (come l'ILI9341), vedi --glass 240 */
#ifdef NUCLEO_GLASS_240
#define LCD_W           240
#else
#define LCD_W           172
#endif
#define LCD_H           320
#define LCD_SPI_HZ      80000000
#define LCD_NAME        (LCD_W == 172 ? "JD9853  172X320" : "JD9853  240X320")
#endif
#if defined(NUCLEO_STRIP24)
/* strisce piu' basse: 8 KB in meno (prova) */
#define LCD_STRIP_ROWS  24
#else
#define LCD_STRIP_ROWS  32
#endif
#define LCD_STRIP_PIX   (LCD_W * LCD_STRIP_ROWS)    /* pixel per buffer di striscia (11 KB a 172, 15 KB a 240) */

void lcd_init(void);

/* Finestra di scrittura [x0,x1) x [y0,y1); aspetta che la DMA precedente sia finita */
void lcd_window(int x0, int y0, int x1, int y1);

/* Buffer di striscia libero (blocca finche' la DMA non ne libera uno) */
uint16_t *lcd_get_buffer(void);

/* Accoda una striscia: i pixel (RGB565 gia' in ordine di byte del pannello) seguono la finestra */
void lcd_push(uint16_t *buf, size_t pixels);

/* Aspetta la fine di tutte le DMA accodate */
void lcd_wait_idle(void);
/* Bus occupato? Istante in cui e' finita l'ultima DMA */
bool lcd_busy(void);
int64_t lcd_idle_time(void);

/*
 * Linea che il pannello sta scansionando (45h, 0 = inizio del VSYNC), letta
 * sul pin dati a 3 fili; -1 se il pannello non risponde. Aspetta il bus libero.
 */
/* Linea della scansione (45h); *t_a e *t_b racchiudono l'istante in cui il pannello l'ha fissata */
int lcd_read_scanline(int64_t *t_a, int64_t *t_b);

#if NUCLEO_BOARD_ILI9341
/*
 * Avvicina il refresh a 60 Hz partendo da quello misurato (vsync.c): l'oscillatore dell'ILI9341
 * varia da modulo a modulo. true se ha cambiato la temporizzazione (va rimisurata).
 */
bool lcd_tune_refresh(double measured_hz);

/* Riavvio caldo (cambio di profilo): prima del riavvio software, e dopo per sapere se lo e' stato */
void lcd_warm_handover(void);
bool lcd_warm(void);
#endif

/* Retroilluminazione 0..1 (PWM 10 bit) */
void lcd_set_backlight(float level);
/* Standby: pannello spento e in sleep (28h, 10h), poi fuori dallo sleep (11h) ma ancora spento: lo si
   accende con lcd_display_on dopo il primo fotogramma intero (main.c) */
void lcd_sleep(bool on);
void lcd_display_on(void);

/* Statistiche: byte inviati e tempo di bus occupato (us) dall'avvio */
uint64_t lcd_bytes_sent(void);
void lcd_bus_stats(uint32_t *n, int64_t *busy_us, int64_t *gap_us);
