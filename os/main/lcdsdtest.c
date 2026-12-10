/*
 * Nucleo - prova dei disturbi fra microSD e display (-D NUCLEO_LCD_SDTEST=1, solo sulla scheda)
 *
 * Ferma i disegni della UI, riempie lo schermo con un disegno noto (80 MHz, come i frame) e ne
 * rilegge tre rettangoli dalla memoria del pannello. Prima con la scheda ferma, poi con lo swap che
 * scrive e legge di continuo e un file letto come da un film. Se i pixel sbagliati compaiono solo con la
 * scheda al lavoro, i dati del display si rovinano per colpa sua (fili vicini o alimentazione).
 */
#if defined(NUCLEO_LCD_SDTEST)
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lcd.h"
#include "swap.h"

static const char *TAG = "lcdsd";
volatile bool g_lcd_hold;
static volatile bool s_stress;
static volatile int s_mode;             /* 0 tutto, 1 solo letture, 2 solo scritture */
static volatile bool s_pause, s_paused;
int lcd_readback(int x0, int y0, int w, int h, uint8_t *raw, size_t n);

#define RW 32
#define RH 16
#define ITER 40

static inline uint16_t pat(int x, int y, int k)
{
    uint32_t v = (uint32_t) (x * 73 + y * 151 + k * 977) * 2654435761u;
    return (uint16_t) (v >> 16);
}

/* lo schermo intero con il disegno k, a strisce come i frame */
static void fill(int k)
{
    const int rows = LCD_STRIP_PIX / LCD_W;
    lcd_window(0, 0, LCD_W, LCD_H);
    for (int y = 0; y < LCD_H; y += rows) {
        const int n = y + rows <= LCD_H ? rows : LCD_H - y;
        uint16_t *b = lcd_get_buffer();
        for (int r = 0; r < n; r++) {
            for (int x = 0; x < LCD_W; x++) {
                b[r * LCD_W + x] = __builtin_bswap16(pat(x, y + r, k));
            }
        }
        lcd_push(b, (size_t) n * LCD_W);
    }
    lcd_wait_idle();
}

static int s_off = 1, s_shift;          /* allineamento della lettura: byte fittizio, bit fittizio */

static int check(const uint8_t *raw, int x0, int y0, int k, int off, int shift)
{
    int bad = 0;
    for (int i = 0; i < RW * RH; i++) {
        const int x = x0 + i % RW, y = y0 + i / RW;
        const uint16_t c = pat(x, y, k);
        uint8_t b[3];
        for (int j = 0; j < 3; j++) {
            const int at = off + i * 3 + j;
            b[j] = (uint8_t) ((raw[at] << shift) | (shift ? raw[at + 1] >> (8 - shift) : 0));
        }
        const int r5 = (b[0] >> 2) >> 1, g6 = b[1] >> 2, b5 = (b[2] >> 2) >> 1;
        if (r5 != (c >> 11) || g6 != ((c >> 5) & 63) || b5 != (c & 31)) {
            bad++;
        }
    }
    return bad;
}

static void stress(void *arg)
{
    (void) arg;
    uint8_t *buf = heap_caps_malloc(8192, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    int fd = open("/sd/video/Earth at Night.mp4", O_RDONLY);
    if (fd < 0) {
        fd = open("/sd/nucleo.swp", O_RDONLY);
    }
    uint32_t n = 0;
    while (s_stress && buf) {
        if (s_pause) {
            s_paused = true;
            vTaskDelay(1);
            continue;
        }
        s_paused = false;
        if (s_mode != 1) {
            memset(buf, (int) n, 8192);
            const swap_id_t id = swap_out(buf, 8192);
            if (id >= 0) {
                if (s_mode == 0) {
                    swap_in(id, buf, 8192);
                }
                swap_drop(id);
            }
        }
        if (s_mode != 2 && fd >= 0 && read(fd, buf, 4096) <= 0) {
            lseek(fd, 0, SEEK_SET);
        }
        n++;
    }
    if (fd >= 0) {
        close(fd);
    }
    ESP_LOGI(TAG, "scheda: %u giri di swap (8 KB scritti e riletti) e letture", (unsigned) n);
    heap_caps_free(buf);
    s_stress = false;
    vTaskDelete(NULL);
}

static void pause_sd(bool on)
{
    if (!s_stress) {
        return;
    }
    s_pause = on;
    for (int i = 0; on && !s_paused && i < 500; i++) {
        vTaskDelay(1);
    }
}

/* during: 0 scheda attiva sempre, 1 solo mentre si scrive il pannello, 2 solo mentre si rilegge */
static void phase(const char *name, uint8_t *raw, size_t n, int during)
{
    static const int RX[3] = { 8, 104, 200 }, RY[3] = { 20, 150, 290 };
    int bad = 0, total = 0, worst = 0;
    for (int k = 0; k < ITER; k++) {
        pause_sd(during == 2);
        fill(k);
        pause_sd(during == 1);
        for (int r = 0; r < 3; r++) {
            memset(raw, 0, n);
            lcd_readback(RX[r], RY[r], RW, RH, raw, n);
            const int b = check(raw, RX[r], RY[r], k, s_off, s_shift);
            bad += b;
            worst = b > worst ? b : worst;
            total += RW * RH;
        }
    }
    pause_sd(false);
    ESP_LOGI(TAG, "%s: %d pixel sbagliati su %d (peggior rettangolo %d)", name, bad, total, worst);
}

static void stress_start(int mode)
{
    s_mode = mode;
    s_pause = false;
    s_stress = true;
    xTaskCreatePinnedToCore(stress, "sdstress", 4096, NULL, 5, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(200));
}

static void stress_stop(void)
{
    s_pause = false;
    s_stress = false;
    for (int i = 0; i < 200 && !s_paused; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(300));
}

static void test_task(void *arg)
{
    (void) arg;
    vTaskDelay(pdMS_TO_TICKS(2000));
    g_lcd_hold = true;
    vTaskDelay(pdMS_TO_TICKS(200));
    lcd_wait_idle();
    const size_t n = RW * RH * 3 + 8;
    uint8_t *raw = heap_caps_malloc(n, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!raw) {
        ESP_LOGW(TAG, "niente RAM");
        g_lcd_hold = false;
        vTaskDelete(NULL);
    }
    /* l'allineamento della lettura: quello con meno errori a scheda ferma */
    fill(0);
    lcd_readback(8, 20, RW, RH, raw, n);
    int best = RW * RH + 1;
    for (int off = 0; off <= 2; off++) {
        for (int sh = 0; sh <= 1; sh++) {
            const int b = check(raw, 8, 20, 0, off, sh);
            if (b < best) {
                best = b;
                s_off = off;
                s_shift = sh;
            }
        }
    }
    ESP_LOGI(TAG, "lettura del pannello: byte %d, bit %d, %d pixel sbagliati nel primo rettangolo", s_off, s_shift,
             best);
    phase("scheda ferma", raw, n, 0);
    stress_start(0);
    phase("scheda attiva sempre", raw, n, 0);
    phase("scheda attiva solo mentre si scrive il pannello", raw, n, 1);
    phase("scheda attiva solo mentre si rilegge", raw, n, 2);
    stress_stop();
    stress_start(1);
    phase("solo letture della scheda, sempre", raw, n, 0);
    stress_stop();
    stress_start(2);
    phase("solo scritture della scheda, sempre", raw, n, 0);
    stress_stop();
    phase("di nuovo ferma", raw, n, 0);
    heap_caps_free(raw);
    ESP_LOGI(TAG, "fine");
    g_lcd_hold = false;
    vTaskDelete(NULL);
}

void lcd_sd_test_start(void)
{
    xTaskCreatePinnedToCore(test_task, "lcdsd", 4096, NULL, 6, NULL, 1);
}
#endif
