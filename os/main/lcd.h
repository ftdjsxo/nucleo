/*
 * Nucleo - driver video bare-metal per il JD9853 della Waveshare ESP32-S3-Touch-LCD-1.47
 *
 * GPSPI2 + GDMA programmati direttamente: CS fisso basso (unico dispositivo
 * sul bus), D/C pilotato da GPIO, comandi in modo CPU, pixel in DMA a strisce
 * concatenate dall'interrupt senza buchi tra una striscia e l'altra.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define LCD_W           172
#define LCD_H           320
#define LCD_STRIP_PIX   (LCD_W * 32)    /* pixel per buffer di striscia (11 KB) */
#define LCD_SPI_HZ      80000000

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

/* Retroilluminazione 0..1 (PWM 10 bit) */
void lcd_set_backlight(float level);

/* Statistiche: byte inviati e tempo di bus occupato (us) dall'avvio */
uint64_t lcd_bytes_sent(void);
void lcd_bus_stats(uint32_t *n, int64_t *busy_us, int64_t *gap_us);
