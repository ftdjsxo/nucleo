/*
 * Nucleo - driver video bare-metal per il JD9853 (vedi lcd.h)
 *
 * La sequenza di inizializzazione del JD9853 viene dal driver Waveshare
 * esp_lcd_jd9853 (Copyright 2026 Waveshare, Apache License 2.0).
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_private/periph_ctrl.h"
#include "driver/gpio.h"
#include "esp_private/gpio.h"
#include "soc/io_mux_reg.h"
#include "driver/ledc.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_reg.h"
#include "soc/spi_struct.h"
#include "soc/gdma_struct.h"
#include "soc/interrupts.h"
#include "hal/spi_ll.h"
#include "hal/gdma_ll.h"
#include "hal/dma_types.h"
#include "esp_private/gdma.h"
#include "lcd.h"

#define PIN_SCLK    38
#define PIN_MOSI    39
#define PIN_CS      21
#define PIN_DC      45
#define PIN_RST     40
#define PIN_BL      46

#define X_GAP       ((240 - LCD_W) / 2)   /* il vetro da 172 colonne e' centrato nella GRAM da 240 */
/* Canale GDMA chiesto all'allocatore di ESP-IDF: gli altri driver (I2S, ...) non lo riceveranno */
static int s_dma_ch = -1;
#define DMA_CH      s_dma_ch
#define NBUF        4           /* due in disegno (un core ciascuno), due in coda alla DMA */
#define DESC_BYTES  4092        /* massimo per descrittore, multiplo di 4 */
#define DESC_PER_BUF ((LCD_STRIP_PIX * 2 + DESC_BYTES - 1) / DESC_BYTES)

#define SPI         (&GPSPI2)

/* D/C su GPIO45 (registri OUT1: GPIO32..53) */
#define DC_CMD()    REG_WRITE(GPIO_OUT1_W1TC_REG, BIT(PIN_DC - 32))
#define DC_DATA()   REG_WRITE(GPIO_OUT1_W1TS_REG, BIT(PIN_DC - 32))

static uint16_t *s_buf[NBUF];
static DRAM_ATTR dma_descriptor_t s_desc[NBUF][DESC_PER_BUF] __attribute__((aligned(4)));
static uint32_t s_len[NBUF];            /* byte da inviare per buffer */

/* Coda delle strisce da inviare, condivisa con l'ISR */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static int s_q[NBUF];
static volatile int s_q_head, s_q_count;
static volatile bool s_busy;
static TaskHandle_t s_idle_waiter;
static SemaphoreHandle_t s_free;
static int s_next_buf;
static volatile uint64_t s_bytes;
/* Misure del bus: tempo di trasferimento e buchi tra una striscia e la successiva */
static volatile int64_t s_t_start, s_t_done, s_busy_us, s_gap_us, s_isr_lat_us;
static volatile int64_t s_t_idle;       /* fine dell'ultima DMA della coda */
static volatile uint32_t s_ntrans;

static void IRAM_ATTR dma_start(int idx)
{
    spi_dev_t *hw = SPI;
    s_t_start = esp_timer_get_time();

    /* Stessa sequenza del HAL ESP-IDF: reset canale e FIFO, link, poi USR */
    gdma_ll_tx_reset_channel(&GDMA, DMA_CH);
    spi_ll_dma_tx_fifo_reset(hw);
    spi_ll_outfifo_empty_clr(hw);
    spi_ll_dma_tx_enable(hw, 1);
    gdma_ll_tx_set_desc_addr(&GDMA, DMA_CH, (uint32_t) &s_desc[idx][0]);
    gdma_ll_tx_start(&GDMA, DMA_CH);

    spi_ll_set_mosi_bitlen(hw, s_len[idx] * 8);
    spi_ll_clear_int_stat(hw);
    hw->dma_int_ena.trans_done = 1;
    spi_ll_apply_config(hw);
    spi_ll_user_start(hw);
}

static void IRAM_ATTR lcd_isr(void *arg)
{
    spi_dev_t *hw = SPI;
    if (!hw->dma_int_raw.trans_done) {
        return;
    }
    spi_ll_clear_int_stat(hw);
    const int64_t now = esp_timer_get_time();
    s_busy_us += now - s_t_start;
    s_ntrans++;

    BaseType_t woken = pdFALSE;
    int next = -1;
    TaskHandle_t waiter = NULL;

    portENTER_CRITICAL_ISR(&s_lock);
    s_bytes += s_len[s_q[s_q_head]];
    s_q_head = (s_q_head + 1) % NBUF;
    s_q_count--;
    if (s_q_count > 0) {
        next = s_q[s_q_head];
    } else {
        s_busy = false;
        s_t_idle = now;
        hw->dma_int_ena.trans_done = 0;
        waiter = s_idle_waiter;
        s_idle_waiter = NULL;
    }
    portEXIT_CRITICAL_ISR(&s_lock);

    /* La striscia successiva parte subito: nessun buco sul bus */
    if (next >= 0) {
        dma_start(next);
        s_gap_us += s_t_start - now;
    }
    xSemaphoreGiveFromISR(s_free, &woken);
    if (waiter) {
        vTaskNotifyGiveFromISR(waiter, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

/* Trasferimento breve in modo CPU (comandi e parametri), con attesa attiva */
static void spi_write_cpu(const uint8_t *data, size_t len)
{
    spi_dev_t *hw = SPI;
    uint8_t tmp[64] __attribute__((aligned(4))) = { 0 };
    memcpy(tmp, data, len);

    spi_ll_dma_tx_enable(hw, 0);
    spi_ll_write_buffer(hw, tmp, len * 8);
    spi_ll_set_mosi_bitlen(hw, len * 8);
    hw->dma_int_ena.trans_done = 0;
    spi_ll_clear_int_stat(hw);
    spi_ll_apply_config(hw);
    spi_ll_user_start(hw);
    while (!hw->dma_int_raw.trans_done) {
    }
    spi_ll_clear_int_stat(hw);
}

static void lcd_cmd(uint8_t cmd, const uint8_t *params, size_t n)
{
    DC_CMD();
    spi_write_cpu(&cmd, 1);
    if (n) {
        DC_DATA();
        spi_write_cpu(params, n);
    }
}

bool lcd_busy(void)
{
    return s_busy;
}

int64_t lcd_idle_time(void)
{
    return s_t_idle;
}

void lcd_wait_idle(void)
{
    for (;;) {
        portENTER_CRITICAL(&s_lock);
        const bool busy = s_busy;
        if (busy) {
            s_idle_waiter = xTaskGetCurrentTaskHandle();
        }
        portEXIT_CRITICAL(&s_lock);
        if (!busy) {
            return;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
}

void lcd_window(int x0, int y0, int x1, int y1)
{
    lcd_wait_idle();
    const uint16_t c0 = x0 + X_GAP, c1 = x1 - 1 + X_GAP, r0 = y0, r1 = y1 - 1;
    const uint8_t caset[4] = { c0 >> 8, c0 & 0xff, c1 >> 8, c1 & 0xff };
    const uint8_t raset[4] = { r0 >> 8, r0 & 0xff, r1 >> 8, r1 & 0xff };
    lcd_cmd(0x2A, caset, 4);
    lcd_cmd(0x2B, raset, 4);
    lcd_cmd(0x2C, NULL, 0);
    /* Da qui in poi tutti i byte sono pixel di RAMWR */
    DC_DATA();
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
    /* Catena di descrittori sul buffer */
    size_t bytes = pixels * 2, off = 0;
    int d = 0;
    while (off < bytes) {
        const size_t n = (bytes - off > DESC_BYTES) ? DESC_BYTES : bytes - off;
        dma_descriptor_t *de = &s_desc[idx][d];
        de->dw0.size = n;
        de->dw0.length = n;
        de->dw0.err_eof = 0;
        de->dw0.suc_eof = (off + n == bytes);
        de->dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
        de->buffer = (uint8_t *) buf + off;
        de->next = (off + n == bytes) ? NULL : &s_desc[idx][d + 1];
        off += n;
        d++;
    }
    s_len[idx] = bytes;

    bool start = false;
    portENTER_CRITICAL(&s_lock);
    s_q[(s_q_head + s_q_count) % NBUF] = idx;
    s_q_count++;
    if (!s_busy) {
        s_busy = true;
        start = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (start) {
        dma_start(idx);
    }
}

/*
 * 45h Get Scanline. Il comando parte a 80 MHz; la risposta (un ciclo fittizio,
 * poi 16 bit) si legge in modo SIO sul pin dati, a 5 MHz: il datasheet chiede
 * almeno 150 ns per ciclo di lettura. Interrompe un RAMWR in corso: si chiama
 * a bus libero, prima di lcd_window.
 */
int lcd_read_scanline(int64_t *t_a, int64_t *t_b)
{
    spi_dev_t *hw = SPI;
    lcd_wait_idle();
    DC_CMD();
    const uint8_t cmd = 0x45;
    /* il controller fissa la linea quando riceve il comando: l'istante sta fra questi due */
    *t_a = esp_timer_get_time();
    spi_write_cpu(&cmd, 1);
    *t_b = esp_timer_get_time();
    DC_DATA();

    spi_ll_clock_val_t slow;
    spi_ll_master_cal_clock(80000000, 5000000, 128, &slow);
    spi_ll_master_set_clock_by_reg(hw, &slow);
    spi_ll_set_sio_mode(hw, 1);
    hw->user.usr_mosi = 0;
    hw->user.usr_miso = 1;
    spi_ll_set_dummy(hw, 1);
    spi_ll_set_miso_bitlen(hw, 16);
    hw->dma_int_ena.trans_done = 0;
    spi_ll_clear_int_stat(hw);
    spi_ll_apply_config(hw);
    spi_ll_user_start(hw);
    while (!hw->dma_int_raw.trans_done) {
    }
    spi_ll_clear_int_stat(hw);
    uint8_t rx[4] __attribute__((aligned(4))) = { 0 };
    spi_ll_read_buffer(hw, rx, 16);

    /* di nuovo scrittura a 80 MHz */
    spi_ll_set_dummy(hw, 0);
    hw->user.usr_miso = 0;
    hw->user.usr_mosi = 1;
    spi_ll_set_sio_mode(hw, 0);
    hw->clock.val = 0;
    hw->clock.clk_equ_sysclk = 1;
    spi_ll_apply_config(hw);

    const int line = (rx[0] << 8) | rx[1];
    return line == 0xFFFF ? -1 : line;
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

void lcd_set_backlight(float level)
{
    if (level < 0) {
        level = 0;
    }
    if (level > 1) {
        level = 1;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t) (level * 1023.0f + 0.5f));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* JD9853: sequenza del produttore (Waveshare, Apache 2.0) */
typedef struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t data[32];
    uint16_t delay_ms;
} init_cmd_t;

static const init_cmd_t s_init[] = {
    { 0x11, 0, { 0 }, 120 },
    { 0xDF, 2, { 0x98, 0x53 }, 0 },
    { 0xDF, 2, { 0x98, 0x53 }, 0 },
    { 0xB2, 1, { 0x23 }, 0 },
    { 0xB7, 4, { 0x00, 0x47, 0x00, 0x6F }, 0 },
    { 0xBB, 6, { 0x1C, 0x1A, 0x55, 0x73, 0x63, 0xF0 }, 0 },
    { 0xC0, 2, { 0x44, 0xA4 }, 0 },
    { 0xC1, 1, { 0x16 }, 0 },
    { 0xC3, 8, { 0x7D, 0x07, 0x14, 0x06, 0xCF, 0x71, 0x72, 0x77 }, 0 },
    { 0xC4, 12, { 0x00, 0x00, 0xA0, 0x79, 0x0B, 0x0A, 0x16, 0x79, 0x0B, 0x0A, 0x16, 0x82 }, 0 },
    { 0xC8, 32, { 0x3F, 0x32, 0x29, 0x29, 0x27, 0x2B, 0x27, 0x28, 0x28, 0x26, 0x25, 0x17, 0x12, 0x0D, 0x04, 0x00,
                  0x3F, 0x32, 0x29, 0x29, 0x27, 0x2B, 0x27, 0x28, 0x28, 0x26, 0x25, 0x17, 0x12, 0x0D, 0x04, 0x00 }, 0 },   /* gamma */
    { 0xD0, 5, { 0x04, 0x06, 0x6B, 0x0F, 0x00 }, 0 },
    { 0xD7, 2, { 0x00, 0x30 }, 0 },
    { 0xE6, 1, { 0x14 }, 0 },
    { 0xDE, 1, { 0x01 }, 0 },
    { 0xB7, 5, { 0x03, 0x13, 0xEF, 0x35, 0x35 }, 0 },
    { 0xC1, 3, { 0x14, 0x15, 0xC0 }, 0 },
    { 0xC2, 2, { 0x06, 0x3A }, 0 },
    { 0xC4, 2, { 0x72, 0x12 }, 0 },
    { 0xBE, 1, { 0x00 }, 0 },
    { 0xDE, 1, { 0x02 }, 0 },
    { 0xE5, 3, { 0x00, 0x02, 0x00 }, 0 },
    { 0xE5, 3, { 0x01, 0x02, 0x00 }, 0 },
    { 0xDE, 1, { 0x00 }, 0 },
    { 0x35, 1, { 0x00 }, 0 },
    { 0x36, 1, { 0x00 }, 0 },     /* MADCTL: orientamento naturale, RGB */
    { 0x3A, 1, { 0x05 }, 0 },     /* RGB565 */
    { 0x2A, 4, { 0x00, 0x22, 0x00, 0xCD }, 0 },
    { 0x2B, 4, { 0x00, 0x00, 0x01, 0x3F }, 0 },
    { 0xDE, 1, { 0x02 }, 0 },
    { 0xE5, 3, { 0x00, 0x02, 0x00 }, 0 },
    { 0xDE, 1, { 0x00 }, 0 },
    { 0x21, 0, { 0 }, 0 },        /* inversione: il vetro IPS la richiede */
};

static void gpio_out(int pin, int level)
{
    gpio_config_t c = {
        .pin_bit_mask = BIT64(pin),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&c);
    gpio_set_level(pin, level);
}

void lcd_init(void)
{
    spi_dev_t *hw = SPI;

    /* Linee di controllo: CS sempre attivo, D/C, reset */
    gpio_out(PIN_CS, 0);
    gpio_out(PIN_DC, 1);
    gpio_out(PIN_RST, 1);

    /* SCLK e MOSI dalla matrice GPIO a GPSPI2. MOSI e' anche ingresso: nelle letture
     * a 3 fili il JD9853 (interfaccia seriale I, SDA bidirezionale) risponde sullo stesso pin */
    gpio_set_direction(PIN_SCLK, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_MOSI, GPIO_MODE_INPUT_OUTPUT);
    esp_rom_gpio_connect_out_signal(PIN_SCLK, FSPICLK_OUT_IDX, false, false);
    esp_rom_gpio_connect_out_signal(PIN_MOSI, FSPID_OUT_IDX, false, false);
    esp_rom_gpio_connect_in_signal(PIN_MOSI, FSPID_IN_IDX, false);
    gpio_func_sel(PIN_SCLK, PIN_FUNC_GPIO);
    gpio_func_sel(PIN_MOSI, PIN_FUNC_GPIO);

    /* Clock e reset delle periferiche */
    PERIPH_RCC_ATOMIC() {
        spi_ll_enable_bus_clock(SPI2_HOST, true);
        spi_ll_reset_register(SPI2_HOST);
        gdma_ll_enable_bus_clock(0, true);
        gdma_ll_reset_register(0);
    }
    spi_ll_enable_clock(SPI2_HOST, true);
    gdma_ll_force_enable_reg_clock(&GDMA, true);

    /* GPSPI2 master, modo 0, una linea, MSB first, solo MOSI, 80 MHz */
    spi_ll_master_init(hw);
    hw->clock.val = 0;
    hw->clock.clk_equ_sysclk = 1;       /* SCLK = PLL_F80M */
    spi_ll_master_set_mode(hw, 0);
    spi_ll_set_half_duplex(hw, true);
    spi_ll_set_sio_mode(hw, 0);
    spi_ll_master_set_line_mode(hw, (spi_line_mode_t) { 1, 1, 1 });
    spi_ll_set_tx_lsbfirst(hw, false);
    spi_ll_master_select_cs(hw, -1);    /* CS hardware disattivati: CS e' un GPIO */
    spi_ll_master_keep_cs(hw, 0);
    hw->user.usr_command = 0;
    hw->user.usr_addr = 0;
    hw->user.usr_dummy = 0;
    hw->user.usr_miso = 0;
    hw->user.usr_mosi = 1;
    hw->dma_int_ena.val = 0;
    hw->dma_int_clr.val = 0xffffffff;

    /*
     * GDMA: un canale in uscita prenotato dall'allocatore (cosi' l'I2S e gli altri driver ne
     * ricevono un altro), collegato a SPI2; poi burst e niente controllo owner, a registri.
     */
    gdma_channel_handle_t dma = NULL;
    const gdma_channel_alloc_config_t dcfg = { .direction = GDMA_CHANNEL_DIRECTION_TX };
    ESP_ERROR_CHECK(gdma_new_ahb_channel(&dcfg, &dma));
    ESP_ERROR_CHECK(gdma_connect(dma, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_SPI, 2)));
    ESP_ERROR_CHECK(gdma_get_channel_id(dma, &s_dma_ch));
    gdma_ll_tx_reset_channel(&GDMA, DMA_CH);
    gdma_ll_tx_connect_to_periph(&GDMA, DMA_CH, GDMA_TRIG_PERIPH_SPI, 0);
    gdma_ll_tx_enable_owner_check(&GDMA, DMA_CH, false);
    gdma_ll_tx_enable_auto_write_back(&GDMA, DMA_CH, false);
    gdma_ll_tx_enable_data_burst(&GDMA, DMA_CH, true);
    gdma_ll_tx_enable_descriptor_burst(&GDMA, DMA_CH, true);
    gdma_ll_tx_set_eof_mode(&GDMA, DMA_CH, 1);

    /* Buffer di striscia in SRAM interna accessibile alla DMA */
    s_free = xSemaphoreCreateCounting(NBUF, NBUF);
    for (int i = 0; i < NBUF; i++) {
        s_buf[i] = heap_caps_aligned_alloc(16, LCD_STRIP_PIX * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        assert(s_buf[i]);
    }

    /* Interrupt sul core che chiama lcd_init (il core 0) */
    ESP_ERROR_CHECK(esp_intr_alloc(ETS_SPI2_INTR_SOURCE, ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3,
                                   lcd_isr, NULL, NULL));

    /* Reset hardware del pannello */
    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    for (size_t i = 0; i < sizeof(s_init) / sizeof(s_init[0]); i++) {
        lcd_cmd(s_init[i].cmd, s_init[i].data, s_init[i].len);
        if (s_init[i].delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(s_init[i].delay_ms));
        }
    }

    /* Schermo nero prima di accendere */
    lcd_window(0, 0, LCD_W, LCD_H);
    for (int y = 0; y < LCD_H; y += 32) {
        uint16_t *b = lcd_get_buffer();
        memset(b, 0, LCD_STRIP_PIX * 2);
        lcd_push(b, LCD_STRIP_PIX);
    }
    lcd_wait_idle();
    lcd_cmd(0x29, NULL, 0);             /* DISPON */

    /* Retroilluminazione: LEDC 10 bit a 5 kHz, spenta finche' la UI non la accende */
    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&t));
    ledc_channel_config_t c = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .gpio_num = PIN_BL,
        .duty = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&c));
}
