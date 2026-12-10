/*
 * Nucleo - display ILI9341 240x320 (moduli SPI 2,4"/2,8"/3,2" con touch XPT2046) per l'ESP32
 *
 * Bus VSPI (SPI3) sui pin IOMUX, SCK 18 e MOSI 23: solo cosi' l'ESP32 arriva a 80 MHz, e a 80 MHz
 * lo schermo intero (153 KB) passa in 15,4 ms, poco meno di un refresh. Il driver SPI di ESP-IDF
 * manda le strisce in DMA, una transazione per striscia; la callback di fine transazione (in
 * interrupt) libera il buffer e tiene le statistiche del bus come lcd.c.
 *
 * Refresh a 59,3 Hz (o 61, menuconfig): a 59,3 Hz lo schermo intero sta in un frame.
 *
 * Il pannello e' l'unico dispositivo sul bus: CS basso (rialzato un istante dopo ogni lettura, vedi
 * read24), D/C da GPIO, comandi in polling.
 * Orientamento verticale, come la scansione del pannello: le righe si scrivono nello stesso
 * ordine in cui il fascio le ridisegna, e cosi' si puo' scrivere davanti o dietro al fascio
 * (vsync.c) senza strappi. In orizzontale non sarebbe possibile.
 *
 * Riga di scansione (45h) sul pin SDO, a 5 MHz in un secondo dispositivo half-duplex. Il
 * datasheet non e' chiaro sul ciclo fittizio della lettura seriale: all'avvio si provano le tre
 * letture possibili e si tiene quella le cui righe avanzano come una scansione. Senza pannello
 * (o senza il filo dell'SDO) nessuna va bene e Nucleo prende il ritmo dal timer.
 */
#include "lcd.h"
#if NUCLEO_BOARD_ILI9341
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_attr.h"
#include "esp_system.h"

#define HOST        SPI3_HOST
#define PIN_SCLK    18
#define PIN_MOSI    23
#define PIN_MISO    CONFIG_NUCLEO_PIN_LCD_MISO
#define PIN_CS      CONFIG_NUCLEO_PIN_LCD_CS
#define PIN_DC      CONFIG_NUCLEO_PIN_LCD_DC
#define PIN_RST     CONFIG_NUCLEO_PIN_LCD_RST
#define PIN_BL      CONFIG_NUCLEO_PIN_LCD_BL
#define NBUF        4           /* due in disegno (un core ciascuno), due in coda alla DMA */
#define READ_HZ     5000000     /* lettura: almeno 150 ns per ciclo */

static const char *TAG = "lcd";

/*
 * Frame rate: oscillatore pieno e 31 clock per riga (B1h 00 1F), 615 kHz / (31 x 324) = 61 Hz sul
 * valore tipico. Con l'oscillatore diviso per 2 (B1h 01 ..) un modulo vero resta bianco: il
 * controller dice di essere acceso, ma il vetro non viene pilotato. Il refresh si porta a 60 Hz
 * allungando la pausa verticale (B5h), vedi lcd_tune_refresh.
 */
#if CONFIG_NUCLEO_LCD_ROTATE_180
#define MADCTL_EXPECT   "08"
#else
#define MADCTL_EXPECT   "48"
#endif

static int s_porch = 4;

/*
 * Riavvio caldo (cambio di profilo, kernel): il riavvio software non tocca i pin di CS e RESET ne'
 * il PWM della retroilluminazione, e il pannello tiene la sua GRAM. Se il profilo che se ne va
 * lo segnala qui (memoria RTC, sopravvive al riavvio), il nuovo non resetta il pannello: si
 * riaggancia e lo schermo non si spegne. s_warm_porch: la pausa verticale gia' impostata.
 */
#define WARM_MAGIC  0x4e55574du      /* "NUWM" */
static RTC_NOINIT_ATTR uint32_t s_warm_magic;
static RTC_NOINIT_ATTR int s_warm_porch;
static RTC_NOINIT_ATTR uint32_t s_warm_duty;
static bool s_warm;
static uint32_t s_duty;
#define BL_HZ       300000          /* retroilluminazione: vedi lcd_init */
#define BL_FULL     256             /* 8 bit: 256 = sempre accesa */

void lcd_warm_handover(void)
{
    s_warm_porch = s_porch;
    s_warm_duty = s_duty;
    s_warm_magic = WARM_MAGIC;
}

bool lcd_warm(void)
{
    return s_warm;
}         /* righe di pausa verticale, VFP + VBP (B5h, 2 + 2 dopo il reset) */

static spi_device_handle_t s_wr, s_rd;
static uint16_t *s_buf[NBUF];
static spi_transaction_t s_tr[NBUF];
static SemaphoreHandle_t s_free;
static int s_next_buf;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_inflight;
static TaskHandle_t s_idle_waiter;
static volatile uint64_t s_bytes;
static volatile int64_t s_t_start, s_t_prev_done, s_busy_us, s_gap_us, s_t_idle;
static volatile uint32_t s_ntrans;
static int s_rd_mode = -1;      /* lettura di 45h che funziona (vedi probe_scanline), -1 nessuna */

/* Inizio e fine di ogni striscia (solo le transazioni con user, non i comandi in polling) */
static void IRAM_ATTR pre_cb(spi_transaction_t *t)
{
    if (!t->user) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (s_t_prev_done) {
        s_gap_us += now - s_t_prev_done;    /* buco tra la striscia precedente e questa */
    }
    s_t_start = now;
}

static void IRAM_ATTR post_cb(spi_transaction_t *t)
{
    if (!t->user) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    s_busy_us += now - s_t_start;
    s_ntrans++;
    s_bytes += t->length / 8;
    BaseType_t woken = pdFALSE;
    TaskHandle_t waiter = NULL;
    portENTER_CRITICAL_ISR(&s_lock);
    if (--s_inflight == 0) {
        s_t_idle = now;
        s_t_prev_done = 0;
        waiter = s_idle_waiter;
        s_idle_waiter = NULL;
    } else {
        s_t_prev_done = now;
    }
    portEXIT_CRITICAL_ISR(&s_lock);
    xSemaphoreGiveFromISR(s_free, &woken);
    if (waiter) {
        vTaskNotifyGiveFromISR(waiter, &woken);
    }
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

/* I risultati delle transazioni finite vanno ritirati, o la coda del driver si riempie */
static void drain(void)
{
    spi_transaction_t *r;
    while (spi_device_get_trans_result(s_wr, &r, 0) == ESP_OK) {
    }
}

static void send(const uint8_t *data, size_t n)
{
    spi_transaction_t t = { .length = n * 8 };
    if (n <= 4) {
        t.flags = SPI_TRANS_USE_TXDATA;
        memcpy(t.tx_data, data, n);
    } else {
        t.tx_buffer = data;
    }
    spi_device_polling_transmit(s_wr, &t);
}

static void lcd_cmd(uint8_t cmd, const uint8_t *params, size_t n)
{
    gpio_set_level(PIN_DC, 0);
    send(&cmd, 1);
    gpio_set_level(PIN_DC, 1);
    if (n) {
        send(params, n);
    }
}

bool lcd_busy(void)
{
    return s_inflight > 0;
}

int64_t lcd_idle_time(void)
{
    return s_t_idle;
}

void lcd_wait_idle(void)
{
    for (;;) {
        portENTER_CRITICAL(&s_lock);
        const bool busy = s_inflight > 0;
        if (busy) {
            s_idle_waiter = xTaskGetCurrentTaskHandle();
        }
        portEXIT_CRITICAL(&s_lock);
        if (!busy) {
            break;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
    drain();
}

void lcd_window(int x0, int y0, int x1, int y1)
{
    lcd_wait_idle();
    const uint16_t c1 = x1 - 1, r1 = y1 - 1;
    const uint8_t caset[4] = { x0 >> 8, x0 & 0xff, c1 >> 8, c1 & 0xff };
    const uint8_t raset[4] = { y0 >> 8, y0 & 0xff, r1 >> 8, r1 & 0xff };
    lcd_cmd(0x2A, caset, 4);
    lcd_cmd(0x2B, raset, 4);
    lcd_cmd(0x2C, NULL, 0);
    /* da qui in poi tutti i byte sono pixel di RAMWR (D/C resta alto) */
}

uint16_t *lcd_get_buffer(void)
{
    xSemaphoreTake(s_free, portMAX_DELAY);
    uint16_t *b = s_buf[s_next_buf];
    s_next_buf = (s_next_buf + 1) % NBUF;
    return b;
}

void lcd_push(uint16_t *buf, size_t pixels)
{
    int idx = 0;
    while (s_buf[idx] != buf) {
        idx++;
    }
    spi_transaction_t *t = &s_tr[idx];
    memset(t, 0, sizeof(*t));
    t->length = pixels * 16;
    t->tx_buffer = buf;
    t->user = (void *) 1;
    drain();
    portENTER_CRITICAL(&s_lock);
    s_inflight++;
    portEXIT_CRITICAL(&s_lock);
    spi_device_queue_trans(s_wr, t, portMAX_DELAY);
}

#if defined(NUCLEO_LCD_SDTEST)
/* Rilettura grezza della memoria del pannello (RAMRD 2Eh) per la prova dei disturbi (lcdsdtest.c):
   n byte, il primo fittizio, poi 3 per pixel */
int lcd_readback(int x0, int y0, int w, int h, uint8_t *raw, size_t n)
{
    if (PIN_MISO < 0 || !s_rd) {
        return -1;
    }
    lcd_wait_idle();
    const uint16_t c1 = x0 + w - 1, r1 = y0 + h - 1;
    const uint8_t caset[4] = { x0 >> 8, x0 & 0xff, c1 >> 8, c1 & 0xff };
    const uint8_t raset[4] = { y0 >> 8, y0 & 0xff, r1 >> 8, r1 & 0xff };
    lcd_cmd(0x2A, caset, 4);
    lcd_cmd(0x2B, raset, 4);
    spi_transaction_t t = { .cmd = 0x2E, .rxlength = n * 8, .rx_buffer = raw };
    gpio_set_level(PIN_DC, 0);
    spi_device_polling_transmit(s_rd, &t);
    gpio_set_level(PIN_CS, 1);
    gpio_set_level(PIN_CS, 0);
    gpio_set_level(PIN_DC, 1);
    return 0;
}
#endif

/* Lettura grezza di 24 bit dopo un comando, a bus libero e D/C basso */
static uint32_t read24(uint8_t cmd, int64_t *t_a, int64_t *t_b)
{
    spi_transaction_t t = { .cmd = cmd, .rxlength = 24, .flags = SPI_TRANS_USE_RXDATA };
    gpio_set_level(PIN_DC, 0);
    if (t_a) {
        *t_a = esp_timer_get_time();
    }
    spi_device_polling_transmit(s_rd, &t);
    if (t_b) {
        *t_b = esp_timer_get_time();
    }
    /*
     * CS su e giu': chiude la lettura. Con CS sempre basso il pannello conta i bit di seguito, e le
     * letture con il ciclo fittizio (04h, 09h, 45h) durano un clock in piu' dei 24 che diamo: il
     * comando dopo arriva sfasato di un bit, e da li' ogni comando e ogni pixel e' spazzatura
     * (schermo bianco sul modulo vero). Il fronte di CS riporta a zero il contatore.
     */
    gpio_set_level(PIN_CS, 1);
    gpio_set_level(PIN_CS, 0);
    gpio_set_level(PIN_DC, 1);
    return ((uint32_t) t.rx_data[0] << 16) | ((uint32_t) t.rx_data[1] << 8) | t.rx_data[2];
}

/* Le tre letture possibili di 45h: byte fittizio, un ciclo fittizio, nessuno */
static int scanline_from(uint32_t raw, int mode)
{
    const uint32_t v = mode == 0 ? (raw & 0xFFFF) : (mode == 1 ? ((raw >> 7) & 0xFFFF) : (raw >> 8));
    return v < 512 ? (int) v : -1;
}

int lcd_read_scanline(int64_t *t_a, int64_t *t_b)
{
    if (s_rd_mode < 0) {
        return -1;
    }
    lcd_wait_idle();
    return scanline_from(read24(0x45, t_a, t_b), s_rd_mode);
}

/*
 * Quale lettura di 45h da' righe vere: 48 letture a 300 us l'una dall'altra devono stare sotto
 * le 400 righe e avanzare di poche righe ogni volta (una riga dura circa 50 us), col giro.
 */
static void probe_scanline(void)
{
    if (PIN_MISO < 0) {
        ESP_LOGI(TAG, "SDO non collegato: ritmo dal timer");
        return;
    }
    uint32_t raw[48];
    for (int i = 0; i < 48; i++) {
        raw[i] = read24(0x45, NULL, NULL);
        esp_rom_delay_us(300);
    }
    int best = -1, best_score = 0;
    for (int m = 0; m < 3; m++) {
        int score = 0, prev = scanline_from(raw[0], m);
        for (int i = 1; i < 48; i++) {
            const int l = scanline_from(raw[i], m);
            if (l >= 0 && prev >= 0) {
                const int d = l - prev;
                if ((d >= 2 && d <= 14) || (d < -200 && l < 14)) {
                    score++;
                }
            }
            prev = l;
        }
        if (score > best_score) {
            best_score = score;
            best = m;
        }
    }
    if (best_score >= 36) {
        s_rd_mode = best;
        ESP_LOGI(TAG, "riga di scansione (45h): lettura %d, %d/47 coerenti", best, best_score);
    } else {
        ESP_LOGW(TAG, "riga di scansione (45h) non leggibile (%d/47, grezzo %06lx %06lx): ritmo dal timer",
                 best_score, (unsigned long) raw[0], (unsigned long) raw[1]);
    }
}

/*
 * I 615 kHz dell'oscillatore sono un valore tipico: un modulo misurato andava a 70 Hz (715 kHz).
 * A 70 Hz lo schermo intero (15,4 ms di bus a 80 MHz) non sta in un refresh (14,3 ms) e le
 * transizioni perdono frame. Dalla misura si ricavano le righe per refresh che portano a 60 Hz o
 * appena sopra, e la differenza va in pausa verticale, meta' prima e meta' dopo le righe visibili
 * (vsync.c la vuole simmetrica). Una pausa lunga lascia anche piu' tempo per scrivere senza strappi.
 */
bool lcd_tune_refresh(double hz)
{
    const double k = hz * (LCD_H + s_porch);                        /* righe al secondo */
    int porch = (int) floor(k / 60.0) - LCD_H;
    porch = porch < 4 ? 4 : (porch > 254 ? 254 : porch);
    if (porch == s_porch) {
        return false;
    }
    ESP_LOGI(TAG, "refresh %.1f Hz con %d righe di pausa: passo a %d (%.1f Hz previsti)", hz, s_porch, porch,
             k / (LCD_H + porch));
    s_porch = porch;
    const uint8_t b5[4] = { (uint8_t) (porch / 2), (uint8_t) (porch - porch / 2), 0x0A, 0x14 };
    lcd_cmd(0xB5, b5, 4);
    return true;
}

void lcd_bus_stats(uint32_t *n, int64_t *busy_us, int64_t *gap_us)
{
    *n = s_ntrans;
    *busy_us = s_busy_us;
    *gap_us = s_gap_us;
    s_ntrans = 0;
    s_busy_us = s_gap_us = 0;
}

uint64_t lcd_bytes_sent(void)
{
    return s_bytes;
}

static uint32_t s_madctl0, s_colmod0;   /* MADCTL e COLMOD riletti all'avvio: il pannello "giusto" */
static uint32_t panel_setup(void);

/*
 * Standby. Il CS del pannello e' sempre basso (unico dispositivo sul bus): durante il light sleep un
 * disturbo su SCK o MOSI lo sfasava di un bit, e al risveglio ogni comando era spazzatura (schermo
 * bianco, "il pannello non risponde"). Nel sonno quindi CS alto e tenuto, e RESET tenuto: il pannello
 * non ascolta. Al risveglio il fronte di CS lo rimette in passo; se comunque non e' quello di prima
 * (registri persi, sfasato) si rifa' da capo. Il display si riaccende solo con lcd_display_on, dopo che
 * il primo fotogramma intero e' arrivato (main.c): mai un bianco o un'immagine vecchia a meta'.
 */
void lcd_sleep(bool on)
{
    lcd_wait_idle();
    if (on) {
        lcd_cmd(0x28, NULL, 0);
        lcd_cmd(0x10, NULL, 0);
        vTaskDelay(pdMS_TO_TICKS(6));
        gpio_set_level(PIN_CS, 1);
        gpio_hold_en(PIN_CS);
        if (PIN_RST >= 0) {
            gpio_hold_en(PIN_RST);
        }
        return;
    }
    gpio_hold_dis(PIN_CS);
    if (PIN_RST >= 0) {
        gpio_hold_dis(PIN_RST);
    }
    gpio_set_level(PIN_CS, 0);              /* il fronte di discesa: il conteggio dei bit riparte */
    esp_rom_delay_us(2);
    /* dopo lo sleep out il pannello rifa' le tensioni e l'autodiagnosi (120 ms, display spento) */
    lcd_cmd(0x11, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    if (PIN_MISO >= 0 && s_colmod0) {
        const uint32_t pm = read24(0x0A, NULL, NULL), madctl = read24(0x0B, NULL, NULL), colmod = read24(0x0C, NULL, NULL);
        /* 0Ah: sleep out (bit 4 del primo byte); MADCTL e COLMOD come all'avvio */
        if (!((pm >> 16) & 0x10) || (madctl >> 16) != (s_madctl0 >> 16) || (colmod >> 16) != (s_colmod0 >> 16)) {
            ESP_LOGW(TAG, "risveglio: pannello diverso da prima (0Ah %06lx, MADCTL %06lx, COLMOD %06lx): si rifa'",
                     (unsigned long) pm, (unsigned long) madctl, (unsigned long) colmod);
            panel_setup();
        }
    }
}

void lcd_display_on(void)
{
    lcd_wait_idle();
    lcd_cmd(0x29, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(20));          /* un refresh con l'immagine prima della luce */
}

void lcd_set_backlight(float level)
{
    if (PIN_BL < 0) {
        return;
    }
    level = level < 0 ? 0 : (level > 1 ? 1 : level);
    s_duty = level >= 1 ? BL_FULL : (uint32_t) (level * (BL_FULL - 1) + 0.5f);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, s_duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

#if NUCLEO_BL_TEST
/*
 * Prova di integrita' del bus con la retroilluminazione in PWM: uno schema pseudo-casuale scritto a
 * 80 MHz e riletto dal pannello (2Eh, a 5 MHz, una riga per volta), contando i pixel diversi.
 */
static uint8_t bit_at(const uint8_t *b, int bit)
{
    return (uint8_t) ((b[bit >> 3] >> (7 - (bit & 7))) & 1);
}

static uint8_t byte_at(const uint8_t *b, int bitoff)
{
    uint8_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (uint8_t) (v << 1 | bit_at(b, bitoff + i));
    }
    return v;
}

static int row_errors(const uint8_t *rx, const uint16_t *exp, int shift, int npix)
{
    int bad = 0;
    for (int x = 0; x < npix; x++) {
        const uint16_t e = __builtin_bswap16(exp[x]);
        const uint8_t r = byte_at(rx, shift + x * 24), g = byte_at(rx, shift + x * 24 + 8),
                      b = byte_at(rx, shift + x * 24 + 16);
        bad += (r >> 3) != (e >> 11) || (g >> 2) != ((e >> 5) & 63) || (b >> 3) != (e & 31);
    }
    return bad;
}

static void bus_test(void)
{
    if (!s_rd) {
        return;
    }
    uint16_t *b = s_buf[0];
    uint8_t *rx = heap_caps_malloc(LCD_W * 3 + 8, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    static const struct { uint32_t freq; int res; float level; const char *what; } cases[] = {
        { 20000, 10, 1.0f, "100% (PWM fermo)" }, { 20000, 10, 0.5f, "50% a 20 kHz" },
        { 300000, 8, 0.5f, "50% a 300 kHz" }, { 300000, 8, 0.2f, "20% a 300 kHz" },
        { 1250000, 6, 0.5f, "50% a 1,25 MHz" }, { 1250000, 6, 0.2f, "20% a 1,25 MHz" },
        { 200, 10, 0.5f, "50% a 200 Hz" },
    };
    int shift = -1;
    uint32_t seed = 12345;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ledc_timer_config_t tc = {
            .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = (ledc_timer_bit_t) cases[c].res,
            .timer_num = LEDC_TIMER_0, .freq_hz = cases[c].freq, .clk_cfg = LEDC_AUTO_CLK,
        };
        ledc_timer_config(&tc);
        const uint32_t full = (1u << cases[c].res) - (cases[c].level >= 1 ? 0 : 1);
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, cases[c].level >= 1 ? (1u << cases[c].res) : (uint32_t) (full * cases[c].level));
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        vTaskDelay(pdMS_TO_TICKS(50));
        int bad_px = 0, bad_strips = 0;
        const int rounds = 80;
        for (int r = 0; r < rounds; r++) {
            const int y0 = (r * LCD_STRIP_ROWS) % (LCD_H - LCD_STRIP_ROWS);
            for (int i = 0; i < LCD_STRIP_PIX; i++) {
                seed = seed * 1103515245u + 12345u;
                b[i] = (uint16_t) (seed >> 8);
            }
            uint8_t ca[4] = { 0, 0, (LCD_W - 1) >> 8, (LCD_W - 1) & 0xff };
            uint8_t ra[4] = { y0 >> 8, y0 & 0xff, (y0 + LCD_STRIP_ROWS - 1) >> 8, (y0 + LCD_STRIP_ROWS - 1) & 0xff };
            lcd_cmd(0x2A, ca, 4);
            lcd_cmd(0x2B, ra, 4);
            lcd_cmd(0x2C, NULL, 0);
            spi_transaction_t t = { .length = LCD_STRIP_PIX * 16, .tx_buffer = b };
            spi_device_polling_transmit(s_wr, &t);
            int strip_bad = 0;
            for (int y = 0; y < LCD_STRIP_ROWS; y++) {
                const int yy = y0 + y;
                uint8_t r1[4] = { yy >> 8, yy & 0xff, yy >> 8, yy & 0xff };
                lcd_cmd(0x2B, r1, 4);
                spi_transaction_t q = { .cmd = 0x2E, .rxlength = (LCD_W * 3 + 4) * 8, .rx_buffer = rx };
                gpio_set_level(PIN_DC, 0);
                spi_device_polling_transmit(s_rd, &q);
                gpio_set_level(PIN_CS, 1);
                gpio_set_level(PIN_CS, 0);
                gpio_set_level(PIN_DC, 1);
                if (shift < 0) {
                    /* il primo giro trova dove cominciano i pixel (byte o ciclo fittizio) */
                    int best = 0, best_bad = 1 << 30;
                    for (int sh = 0; sh < 24; sh++) {
                        const int e = row_errors(rx, b + y * LCD_W, sh, 64);
                        if (e < best_bad) {
                            best_bad = e;
                            best = sh;
                        }
                    }
                    shift = best;
                    ESP_LOGI(TAG, "[BUS] lettura 2Eh: pixel dal bit %d (%d errori su 64)", shift, best_bad);
                }
                strip_bad += row_errors(rx, b + y * LCD_W, shift, LCD_W);
            }
            bad_px += strip_bad;
            bad_strips += strip_bad > 0;
        }
        ESP_LOGI(TAG, "[BUS] %-18s: %d strisce rovinate su %d, %d pixel sbagliati", cases[c].what, bad_strips, rounds,
                 bad_px);
    }
    heap_caps_free(rx);
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT, .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tc);
}
#endif

/* Sequenza d'avvio dei moduli ILI9341 (come Adafruit e TFT_eSPI), con il refresh di Nucleo */
static const struct {
    uint8_t cmd, n;
    uint8_t p[15];
} INIT[] = {
    { 0xEF, 3, { 0x03, 0x80, 0x02 } },
    { 0xCF, 3, { 0x00, 0xC1, 0x30 } },                  /* power control B */
    { 0xED, 4, { 0x64, 0x03, 0x12, 0x81 } },            /* power on sequence */
    { 0xE8, 3, { 0x85, 0x00, 0x78 } },                  /* driver timing A */
    { 0xCB, 5, { 0x39, 0x2C, 0x00, 0x34, 0x02 } },      /* power control A */
    { 0xF7, 1, { 0x20 } },                              /* pump ratio */
    { 0xEA, 2, { 0x00, 0x00 } },                        /* driver timing B */
    { 0xC0, 1, { 0x23 } },                              /* power control 1 */
    { 0xC1, 1, { 0x10 } },                              /* power control 2 */
    { 0xC5, 2, { 0x3E, 0x28 } },                        /* VCOM 1 */
    { 0xC7, 1, { 0x86 } },                              /* VCOM 2 */
#if CONFIG_NUCLEO_LCD_ROTATE_180
    /*
     * Capovolto: la scansione stessa va dal basso in alto (B6h GS) e le colonne si scrivono da
     * destra (niente MX). Le righe arrivano ancora nell'ordine in cui il fascio le ridisegna, e
     * vsync.c continua a scrivere davanti o dietro al fascio.
     */
    { 0x36, 1, { 0x08 } },                              /* MADCTL: ordine BGR */
#else
    { 0x36, 1, { 0x48 } },                              /* MADCTL: verticale (MX), ordine BGR */
#endif
    { 0x3A, 1, { 0x55 } },                              /* 16 bit per pixel */
    { 0xB1, 2, { 0x00, 0x1F } },                        /* frame rate: fosc, 31 clock per riga (vedi s_porch) */
#if CONFIG_NUCLEO_LCD_ROTATE_180
    { 0xB6, 3, { 0x08, 0xC2, 0x27 } },                  /* display function: scansione G320 -> G1 (GS) */
#else
    { 0xB6, 3, { 0x08, 0x82, 0x27 } },                  /* display function: scansione G1 -> G320 */
#endif
    { 0xF2, 1, { 0x00 } },                              /* niente 3-gamma */
    { 0x26, 1, { 0x01 } },                              /* curva gamma 1 */
    { 0xE0, 15, { 0x0F, 0x31, 0x2B, 0x0C, 0x0E, 0x08, 0x4E, 0xF1, 0x37, 0x07, 0x10, 0x03, 0x0E, 0x09, 0x00 } },
    { 0xE1, 15, { 0x00, 0x0E, 0x14, 0x03, 0x11, 0x07, 0x31, 0xC1, 0x48, 0x08, 0x0F, 0x0C, 0x31, 0x36, 0x0F } },
};

static void gpio_out(int pin, int level)
{
    if (pin < 0) {
        return;
    }
    gpio_config_t c = { .pin_bit_mask = BIT64(pin), .mode = GPIO_MODE_OUTPUT };
    gpio_config(&c);
    gpio_set_level(pin, level);
}

/* reset, registri, sleep out e memoria a nero; il display resta spento. Lo stato 0Ah dopo il reset */
static uint32_t panel_setup(void)
{
    /* Reset: hardware se c'e' il filo, altrimenti software */
    if (PIN_RST >= 0) {
        gpio_set_level(PIN_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(PIN_RST, 1);
    } else {
        lcd_cmd(0x01, NULL, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(130));
    /*
     * Diagnosi: stato di alimentazione (0Ah) subito dopo il reset, prima di qualunque byte veloce
     * (08h se il pannello risponde), e di nuovo a display acceso (9Ch). Se risponde qui e non dopo,
     * il clock e' troppo alto per i fili: con CS fisso basso un fronte spurio sfasa il pannello
     * fino al prossimo reset. Se non risponde nemmeno qui: alimentazione, CS, RESET, SCK o SDO.
     */
    const uint32_t pm_reset = PIN_MISO >= 0 ? read24(0x0A, NULL, NULL) : 0;
    for (size_t i = 0; i < sizeof(INIT) / sizeof(INIT[0]); i++) {
        lcd_cmd(INIT[i].cmd, INIT[i].p, INIT[i].n);
    }
#if CONFIG_NUCLEO_LCD_INVERT
    lcd_cmd(0x21, NULL, 0);         /* INVON: vetro invertito (alcuni moduli, come TFT_INVERSION_ON) */
#endif
    lcd_cmd(0x11, NULL, 0);         /* sleep out */
    vTaskDelay(pdMS_TO_TICKS(120));

    /* GRAM a nero prima di accendere: niente rumore */
    lcd_window(0, 0, LCD_W, LCD_H);
    for (int y = 0; y < LCD_H; y += LCD_STRIP_ROWS) {
        uint16_t *b = lcd_get_buffer();
        memset(b, 0, LCD_STRIP_PIX * 2);
        lcd_push(b, LCD_STRIP_PIX);
    }
    lcd_wait_idle();
    return pm_reset;
}

void lcd_init(void)
{
    s_warm = s_warm_magic == WARM_MAGIC && esp_reset_reason() == ESP_RST_SW;
    s_warm_magic = 0;
    if (s_warm) {
        /* il riavvio puo' essere caduto a meta' di un byte: un fronte di CS rimette in passo il pannello */
        gpio_out(PIN_CS, 1);
        esp_rom_delay_us(1);
    }
    gpio_out(PIN_CS, 0);            /* unico dispositivo sul bus */
    gpio_out(PIN_DC, 1);
    gpio_out(PIN_RST, 1);

    /*
     * Retroilluminazione: LEDC a 300 kHz, 8 bit, spenta finche' lo schermo non e' pulito.
     * Non 20 kHz: sul modulo vero i gradini di corrente del LED (S8050 dietro 1 kOhm) disturbano
     * l'alimentazione del pannello e la scrittura a 80 MHz perde bit (immagine che salta sotto il
     * 100%). Misurato rileggendo la memoria del pannello: a 20 kHz e al 50% 31 strisce su 80 rovinate,
     * a 2 kHz 23, a 200 Hz 3; a 300 kHz e 1,25 MHz nessuna: il transistor non si spegne del tutto
     * fra un impulso e l'altro e la corrente resta quasi continua (prova: -D NUCLEO_BL_TEST=1).
     */
    if (PIN_BL >= 0) {
        ledc_timer_config_t tc = {
            .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_8_BIT, .timer_num = LEDC_TIMER_0,
            .freq_hz = BL_HZ, .clk_cfg = LEDC_AUTO_CLK,
        };
        ledc_timer_config(&tc);
        /* a caldo la luce resta com'era: il PWM ha continuato durante il riavvio */
        s_duty = s_warm ? s_warm_duty : 0;
        ledc_channel_config_t cc = {
            .gpio_num = PIN_BL, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0,
            .duty = s_duty,
        };
        ledc_channel_config(&cc);
    }

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = PIN_MISO,
        .sclk_io_num = PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_STRIP_PIX * 2 + 64,
        /* interrupt sul core della UI, l'unica che usa il bus dopo l'avvio (vedi board.c) */
        .isr_cpu_id = ESP_INTR_CPU_AFFINITY_1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t wr = {
        .clock_speed_hz = LCD_SPI_HZ,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = NBUF + 2,
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY,
        .pre_cb = pre_cb,
        .post_cb = post_cb,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(HOST, &wr, &s_wr));
    if (PIN_MISO >= 0) {
        spi_device_interface_config_t rd = {
            .command_bits = 8,
            .clock_speed_hz = READ_HZ,
            .mode = 0,
            .spics_io_num = -1,
            .queue_size = 1,
            .flags = SPI_DEVICE_HALFDUPLEX,
        };
        ESP_ERROR_CHECK(spi_bus_add_device(HOST, &rd, &s_rd));
    }

    s_free = xSemaphoreCreateCounting(NBUF, NBUF);
    for (int i = 0; i < NBUF; i++) {
        s_buf[i] = heap_caps_malloc(LCD_STRIP_PIX * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        assert(s_buf[i]);
    }

    if (s_warm) {
        s_porch = s_warm_porch >= 4 && s_warm_porch <= 254 ? s_warm_porch : 4;
        const uint32_t pm = PIN_MISO >= 0 ? read24(0x0A, NULL, NULL) : 0;
        if (PIN_MISO >= 0) {
            probe_scanline();
        }
        ESP_LOGI(TAG, "riavvio caldo: pannello non toccato, stato 0Ah %06lx (9c.. = acceso), pausa %d righe",
                 (unsigned long) pm, s_porch);
        return;
    }

    const uint32_t pm_reset = panel_setup();
    lcd_cmd(0x29, NULL, 0);         /* display on */

    uint32_t id = 0, pm_on = 0, madctl = 0, colmod = 0;
    if (PIN_MISO >= 0) {
        pm_on = read24(0x0A, NULL, NULL);
        /* i parametri arrivano con D/C alto: se il pannello li rilegge, anche il filo D/C funziona */
        madctl = read24(0x0B, NULL, NULL);
        colmod = read24(0x0C, NULL, NULL);
        s_madctl0 = madctl;
        s_colmod0 = colmod;
        /* immagine (0Dh: bit 5 = inversione), segnali (0Eh), autodiagnosi (0Fh: C0 se la verifica
           interna dopo lo sleep out e' andata bene) */
        ESP_LOGI(TAG, "0Dh %06lx  0Eh %06lx  0Fh %06lx", (unsigned long) read24(0x0D, NULL, NULL),
                 (unsigned long) read24(0x0E, NULL, NULL), (unsigned long) read24(0x0F, NULL, NULL));
        id = read24(0x04, NULL, NULL);
        probe_scanline();
    }
    lcd_set_backlight(1);
#if NUCLEO_BL_TEST
    bus_test();
#endif
#if CONFIG_NUCLEO_LCD_TEST
    /*
     * Velocita' del bus a confronto: ogni colore pieno scritto (comandi compresi) a un clock
     * diverso, 3 s ciascuno. Chi guarda dice quali colori vede (e quali restano bianchi).
     */
    static const struct { uint16_t c; const char *name; int hz; } sp[] = {
        { 0xF800, "rosso a 80 MHz", 80000000 }, { 0x07E0, "verde a 40 MHz", 40000000 },
        { 0x001F, "blu a 26,7 MHz", 26666667 }, { 0x0000, "nero a 20 MHz", 20000000 },
    };
    spi_device_handle_t dv[4];
    for (int k = 0; k < 4; k++) {
        spi_device_interface_config_t c = {
            .clock_speed_hz = sp[k].hz, .mode = 0, .spics_io_num = -1, .queue_size = 1,
            .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY,
        };
        ESP_ERROR_CHECK(spi_bus_add_device(HOST, &c, &dv[k]));
    }
    for (;;) {
        for (int k = 0; k < 4; k++) {
            const uint16_t v = (uint16_t) ((sp[k].c >> 8) | (sp[k].c << 8));
            const uint8_t caset[4] = { 0, 0, (LCD_W - 1) >> 8, (LCD_W - 1) & 0xff };
            const uint8_t raset[4] = { 0, 0, (LCD_H - 1) >> 8, (LCD_H - 1) & 0xff };
            const struct { uint8_t cmd; const uint8_t *p; int n; } seq[3] = {
                { 0x2A, caset, 4 }, { 0x2B, raset, 4 }, { 0x2C, NULL, 0 },
            };
            for (int i = 0; i < 3; i++) {
                spi_transaction_t t = { .length = 8, .flags = SPI_TRANS_USE_TXDATA, .tx_data = { seq[i].cmd } };
                gpio_set_level(PIN_DC, 0);
                spi_device_polling_transmit(dv[k], &t);
                gpio_set_level(PIN_DC, 1);
                if (seq[i].n) {
                    spi_transaction_t q = { .length = seq[i].n * 8, .tx_buffer = seq[i].p };
                    spi_device_polling_transmit(dv[k], &q);
                }
            }
            uint16_t *b = lcd_get_buffer();
            for (int i = 0; i < LCD_STRIP_PIX; i++) {
                b[i] = v;
            }
            for (int y = 0; y < LCD_H; y += LCD_STRIP_ROWS) {
                spi_transaction_t t = { .length = LCD_STRIP_PIX * 16, .tx_buffer = b };
                spi_device_polling_transmit(dv[k], &t);
            }
            xSemaphoreGive(s_free);
            ESP_LOGI(TAG, "[TEST] %s (stato %06lx)", sp[k].name, (unsigned long) read24(0x0A, NULL, NULL));
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
    }
#endif
    ESP_LOGI(TAG, "ILI9341 240x320, SPI %d MHz (VSPI, SCK %d MOSI %d CS %d DC %d RST %d BL %d MISO %d), ID %06lx",
             LCD_SPI_HZ / 1000000, PIN_SCLK, PIN_MOSI, PIN_CS, PIN_DC, PIN_RST, PIN_BL, PIN_MISO, (unsigned long) id);
    ESP_LOGI(TAG, "stato del pannello (0Ah, 24 bit grezzi): dopo il reset %06lx, acceso %06lx (attesi 08.. e 9c..)",
             (unsigned long) pm_reset, (unsigned long) pm_on);
    ESP_LOGI(TAG, "parametri riletti: MADCTL %06lx (atteso %s..), COLMOD %06lx (atteso 05.. o 55..)",
             (unsigned long) madctl, MADCTL_EXPECT, (unsigned long) colmod);
}
#endif
