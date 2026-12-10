/*
 * Nucleo - periferiche della scheda (touch AXS5106L, batteria, temperatura del chip)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool down;
    float x, y;         /* pixel del vetro */
    int64_t t_us;       /* istante dell'ultima lettura */
    uint32_t seq;       /* cresce a ogni nuovo campione */
    float rx, ry;       /* posizione ricampionata all'istante del frame (vedi board_touch) */
    float x0, y0;       /* dove il dito si e' appoggiato: il primo frame che lo vede puo' arrivare
                           ~25 ms dopo (antirimbalzo del resistivo + attesa del frame), a dito gia'
                           partito, e i gesti dal bordo si decidono da qui */
} touch_state_t;

void board_init(void);
/*
 * Ultimo campione del touch e posizione del dito ricampionata per l'istante
 * del frame t_frame_us: il touch e lo schermo hanno ritmi diversi, e usare
 * l'ultimo campione cosi' com'e' fa avanzare lo scroll a scatti irregolari.
 */
void board_touch(touch_state_t *out, int64_t t_frame_us);
float board_battery_v(void);
float board_temp_c(void);
bool board_boot_pressed(void);
/* Standby (ESP32 + ILI9341): il task del touch si ferma; il tocco (T_IRQ, GPIO32) e BOOT svegliano dal light sleep */
void board_touch_pause(bool on);
/* il buco piu' lungo fra due letture del touch (ESP32 + ILI9341; 0 altrove), e lo azzera */
uint32_t board_touch_gap_us(bool reset);
void board_standby_arm(bool on);
/* ESP32 + ILI9341: bus SPI condiviso tra il touch e la microSD del modulo */
int board_sd_spi_host(void);
