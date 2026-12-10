/*
 * Nucleo - periferiche della scheda
 *
 * Waveshare ESP32-S3-Touch-LCD-1.47: touch AXS5106L su I2C (SDA 42, SCL 41, INT 47, RST 48), un
 * task sul core 0 legge il controller a ogni impulso di INT. Batteria su ADC2_CH1 (GPIO12)
 * dietro un partitore 1/3, temperatura dal sensore del chip.
 *
 * ESP32 + modulo ILI9341: touch resistivo XPT2046 sul bus SPI2 (condiviso con la microSD del
 * modulo), letto a 200 Hz con mediana di tre e soglia di pressione. Niente batteria ne' sensore
 * di temperatura: board_battery_v() < 0, board_temp_c() NAN.
 *
 * In comune: la storia dei campioni e il ricampionamento all'istante del frame.
 */
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "board.h"
#include "lcd.h"
#include "runloop.h"
#if NUCLEO_BOARD_ILI9341
#include "driver/spi_master.h"
#include "nvs.h"
#include "nvs_flash.h"
#else
#include "driver/i2c_master.h"
#include "driver/temperature_sensor.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#define PIN_SDA     42
#define PIN_SCL     41
#define PIN_TP_INT  47
#define PIN_TP_RST  48
#define TP_ADDR     0x63
#define TP_X_MAX    LCD_W
#endif

static const char *TAG = "board";

static TaskHandle_t s_tp_task;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static touch_state_t s_touch;

/* Storia dei campioni del contatto in corso, per il ricampionamento */
#define HIST 8
static struct {
    int64_t t;
    float x, y;
} s_hist[HIST];
static int s_hn;                    /* campioni validi (fino a HIST), il piu' recente in s_hist[0] */

/* Un campione nuovo (nel thread del touch): stato pubblicato e storia per il ricampionamento */
static void touch_publish(bool down, float x, float y)
{
    static bool was_down;
    touch_state_t t = s_touch;
    t.down = down;
    if (down) {
        t.x = x;
        t.y = y;
    }
    const bool began = down && !was_down;
    if (began) {
        t.x0 = x;
        t.y0 = y;
    }
    was_down = down;
    t.t_us = esp_timer_get_time();
    t.seq++;
    portENTER_CRITICAL(&s_lock);
    s_touch = t;
    if (down) {
        if (began) {
            s_hn = 0;
        }
        memmove(&s_hist[1], &s_hist[0], (HIST - 1) * sizeof(s_hist[0]));
        s_hist[0].t = t.t_us;
        s_hist[0].x = t.x;
        s_hist[0].y = t.y;
        s_hn = s_hn < HIST ? s_hn + 1 : HIST;
    }
    portEXIT_CRITICAL(&s_lock);
}

#if !NUCLEO_BOARD_ILI9341
static i2c_master_dev_handle_t s_tp;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static temperature_sensor_handle_t s_tsens;
static volatile float s_batt_v = 4.0f, s_temp_c = 35.0f;

static void IRAM_ATTR tp_isr(void *arg)
{
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_tp_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void touch_task(void *arg)
{
    uint8_t reg = 0x01, d[14];
    bool down = false;
    for (;;) {
        /* Ogni impulso di INT porta un report; mentre il dito e' giu' si legge anche a 100 Hz */
        ulTaskNotifyTake(pdTRUE, down ? pdMS_TO_TICKS(10) : pdMS_TO_TICKS(100));
        if (i2c_master_transmit(s_tp, &reg, 1, 20) != ESP_OK ||
            i2c_master_receive(s_tp, d, sizeof(d), 20) != ESP_OK) {
            continue;
        }
        const int points = d[1] & 0x0F;
        if (points > 0) {
            int x = ((d[2] & 0x0F) << 8) | d[3];
            int y = ((d[4] & 0x0F) << 8) | d[5];
            x = TP_X_MAX - x;           /* asse X speculare rispetto al vetro */
            touch_publish(true, x < 0 ? 0 : (x > LCD_W - 1 ? LCD_W - 1 : x), y < 0 ? 0 : (y > LCD_H - 1 ? LCD_H - 1 : y));
        } else {
            touch_publish(false, 0, 0);
        }
        down = s_touch.down;
    }
}
#endif

/*
 * Ricampionamento come in Android: posizione all'istante t - 5 ms, interpolata
 * tra i due campioni che lo racchiudono; se e' piu' recente dell'ultimo
 * campione si prolunga il moto degli ultimi due, per al massimo 8 ms e meta'
 * del loro intervallo (oltre si rischia di superare il dito).
 */
void board_touch(touch_state_t *out, int64_t t_frame_us)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_touch;
    float rx = s_touch.x, ry = s_touch.y;
    if (s_touch.down && s_hn >= 2) {
        const int64_t t = t_frame_us - 5000;
        if (t >= s_hist[0].t) {
            const int64_t span = s_hist[0].t - s_hist[1].t;
            if (span > 2000 && span < 30000) {
                int64_t ext = t - s_hist[0].t;
                ext = ext > 8000 ? 8000 : ext;
                ext = ext > span / 2 ? span / 2 : ext;
                const float k = (float) ext / span;
                rx = s_hist[0].x + (s_hist[0].x - s_hist[1].x) * k;
                ry = s_hist[0].y + (s_hist[0].y - s_hist[1].y) * k;
            }
        } else {
            int i = 0;
            while (i + 1 < s_hn && s_hist[i + 1].t > t) {
                i++;
            }
            if (i + 1 < s_hn) {
                const float k = (float) (t - s_hist[i + 1].t) / (s_hist[i].t - s_hist[i + 1].t);
                rx = s_hist[i + 1].x + (s_hist[i].x - s_hist[i + 1].x) * k;
                ry = s_hist[i + 1].y + (s_hist[i].y - s_hist[i + 1].y) * k;
            } else {
                rx = s_hist[s_hn - 1].x;
                ry = s_hist[s_hn - 1].y;
            }
        }
    }
    out->rx = rx;
    out->ry = ry;
    portEXIT_CRITICAL(&s_lock);
}

#if !NUCLEO_BOARD_ILI9341
static void sensors_task(void *arg)
{
    for (;;) {
        int raw = 0, mv = 0;
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_1, &raw) == ESP_OK) {
            if (s_cali && adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
                s_batt_v = mv * 3.0f / 1000.0f;
            }
        }
        float c;
        if (temperature_sensor_get_celsius(s_tsens, &c) == ESP_OK) {
            s_temp_c = c;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

float board_battery_v(void)
{
    return s_batt_v;
}

float board_temp_c(void)
{
    return s_temp_c;
}

#endif

/* Pulsante BOOT (GPIO0, a massa quando premuto, pull-up): fa da tasto di blocco */
bool board_boot_pressed(void)
{
    return gpio_get_level(GPIO_NUM_0) == 0;
}

#if NUCLEO_BOARD_ILI9341
/*
 * XPT2046: comando di 8 bit, poi 12 bit di risultato nei 16 clock seguenti. Una transazione legge
 * pressione (Z1, Z2) e tre campioni per asse, l'ultimo comando spegne il convertitore (PD = 00)
 * e lascia attivo PENIRQ. Pressione come in TFT_eSPI: Z1 + 4095 - Z2.
 */
#define TP_PRESS_MIN    350
#define TP_HZ           2500000

static spi_device_handle_t s_xpt;
/* grezzi agli angoli del vetro: x sinistra, x destra, y alto, y basso (NVS "tp_cal", poi Kconfig) */
static int16_t s_cal[4] = { 300, 3800, 250, 3750 };

static int med3(int a, int b, int c)
{
    return a > b ? (b > c ? b : (a > c ? c : a)) : (a > c ? a : (b > c ? c : b));
}

/* T_IRQ dell'XPT2046 (PENIRQ, basso col dito sul vetro): solo per svegliare dallo standby */
#define PIN_TP_IRQ      GPIO_NUM_32
static volatile bool s_tp_pause;
static volatile uint32_t s_tp_gap;

uint32_t board_touch_gap_us(bool reset)
{
    const uint32_t g = s_tp_gap;
    if (reset) {
        s_tp_gap = 0;
    }
    return g;
}

void board_touch_pause(bool on)
{
    s_tp_pause = on;
    if (on) {
        vTaskDelay(pdMS_TO_TICKS(12));      /* la lettura in corso finisce; l'ultimo comando lascia PENIRQ attivo */
    }
}

void board_standby_arm(bool on)
{
    if (on) {
        gpio_wakeup_enable(GPIO_NUM_0, GPIO_INTR_LOW_LEVEL);
        gpio_wakeup_enable(PIN_TP_IRQ, GPIO_INTR_LOW_LEVEL);
        esp_sleep_enable_gpio_wakeup();
    } else {
        gpio_wakeup_disable(GPIO_NUM_0);
        gpio_wakeup_disable(PIN_TP_IRQ);
    }
}

static void touch_task(void *arg)
{
    static const uint8_t cmd[8] = { 0xB1, 0xC1, 0x91, 0x91, 0x91, 0xD1, 0xD1, 0xD0 };
    uint8_t tx[24] = { 0 }, rx[24];
    for (int i = 0; i < 8; i++) {
        tx[i * 3] = cmd[i];
    }
    int pressed = 0;
    float fx = 0, fy = 0;
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(5));
        if (s_tp_pause) {
            pressed = 0;
            last = xTaskGetTickCount();
            continue;
        }
        spi_transaction_t t = { .length = sizeof(tx) * 8, .tx_buffer = tx, .rx_buffer = rx };
        if (spi_device_polling_transmit(s_xpt, &t) != ESP_OK) {
            continue;
        }
        {
            /* il buco piu' lungo fra due letture: con la microSD sullo stesso bus il touch aspetta */
            static int64_t t_prev;
            const int64_t now = esp_timer_get_time();
            if (t_prev && now - t_prev > (int64_t) s_tp_gap) {
                s_tp_gap = (uint32_t) (now - t_prev);
            }
            t_prev = now;
        }
        int v[8];
        for (int i = 0; i < 8; i++) {
            v[i] = ((rx[i * 3 + 1] << 8) | rx[i * 3 + 2]) >> 3;
        }
        const int z = v[0] + 4095 - v[1];
        const int ry = med3(v[2], v[3], v[4]), rx_ = med3(v[5], v[6], v[7]);
        /* due campioni premuti per cominciare, due rilasciati per finire: niente tocchi fantasma */
        const bool now_down = v[0] > 40 && z > TP_PRESS_MIN && rx_ > 50 && rx_ < 4050 && ry > 50 && ry < 4050;
        pressed = now_down ? (pressed < 0 ? 1 : pressed + 1) : (pressed > 0 ? -1 : pressed - 1);
#if CONFIG_NUCLEO_TP_LOG
        static int64_t t_log;
        if (now_down && esp_timer_get_time() - t_log > 100000) {
            t_log = esp_timer_get_time();
            ESP_LOGI(TAG, "touch grezzo: x %d  y %d  pressione %d", rx_, ry, z);
        }
#endif
        if (pressed >= 2) {
            int ax = rx_, ay = ry;
#if CONFIG_NUCLEO_TP_SWAP_XY
            const int tmp = ax;
            ax = ay;
            ay = tmp;
#endif
            float x = (float) (ax - s_cal[0]) * LCD_W / (s_cal[1] - s_cal[0]);
            float y = (float) (ay - s_cal[2]) * LCD_H / (s_cal[3] - s_cal[2]);
#if CONFIG_NUCLEO_TP_INVERT_X
            x = LCD_W - 1 - x;
#endif
#if CONFIG_NUCLEO_TP_INVERT_Y
            y = LCD_H - 1 - y;
#endif
#if CONFIG_NUCLEO_LCD_ROTATE_180
            /* immagine capovolta: il touch con lei (le inversioni sopra valgono per il verso normale) */
            x = LCD_W - 1 - x;
            y = LCD_H - 1 - y;
#endif
            x = x < 0 ? 0 : (x > LCD_W - 1 ? LCD_W - 1 : x);
            y = y < 0 ? 0 : (y > LCD_H - 1 ? LCD_H - 1 : y);
            /* il resistivo trema di un paio di pixel: media mobile leggera, che non ritarda il dito */
            if (pressed == 2) {
                fx = x;
                fy = y;
            } else {
                fx += (x - fx) * 0.6f;
                fy += (y - fy) * 0.6f;
            }
            touch_publish(true, fx, fy);
        } else if (pressed <= -2 && s_touch.down) {
            touch_publish(false, 0, 0);
        }
    }
}

float board_battery_v(void)
{
    return -1;              /* alimentata dalla USB */
}

float board_temp_c(void)
{
    return NAN;             /* l'ESP32 non ha un sensore di temperatura utilizzabile */
}

int board_sd_spi_host(void)
{
    return SPI2_HOST;
}

void board_init(void)
{
    gpio_config_t boot = { .pin_bit_mask = BIT64(GPIO_NUM_0), .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&boot);
    /* SPI2: touch e microSD del modulo; la DMA serve alla microSD */
    spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_NUCLEO_PIN_TP_DIN,
        .miso_io_num = CONFIG_NUCLEO_PIN_TP_DO,
        .sclk_io_num = CONFIG_NUCLEO_PIN_TP_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
        /*
         * L'interrupt sul core 1, quello di chi legge la microSD (media, File, montaggio). Il
         * blocco del bus di ESP-IDF rilegge il dispositivo che lo tiene mentre l'ISR esce: se il
         * task che lo rilascia gira sull'altro core puo' azzerarlo fra le due letture, e l'ISR
         * va in panico (LoadProhibited in spi_bus_lock_bg_exit). Sullo stesso core non succede.
         */
        .isr_cpu_id = ESP_INTR_CPU_AFFINITY_1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    /*
     * La microSD del modulo non ha pull-up sul suo DO (schema MSP3218): quando la scheda non
     * parla la linea resterebbe sospesa e l'avvio in SPI legge spazzatura. Il pull-up interno
     * basta; i pin 34-39 non ce l'hanno.
     */
    if (CONFIG_NUCLEO_PIN_TP_DO < 34) {
        gpio_pullup_en(CONFIG_NUCLEO_PIN_TP_DO);
    }
    spi_device_interface_config_t dev = {
        .clock_speed_hz = TP_HZ,
        .mode = 0,
        .spics_io_num = CONFIG_NUCLEO_PIN_TP_CS,
        .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &s_xpt));
    nvs_handle_t h;
    if (nvs_flash_init() != ESP_OK) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    if (nvs_open("nucleo", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_cal);
        int16_t c[4];
        if (nvs_get_blob(h, "tp_cal", c, &n) == ESP_OK && n == sizeof(c) && c[0] != c[1] && c[2] != c[3]) {
            memcpy(s_cal, c, sizeof(c));
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "touch XPT2046 su SPI2 (CLK %d, DIN %d, DO %d, CS %d), calibrazione %d..%d x %d..%d",
             CONFIG_NUCLEO_PIN_TP_CLK, CONFIG_NUCLEO_PIN_TP_DIN, CONFIG_NUCLEO_PIN_TP_DO, CONFIG_NUCLEO_PIN_TP_CS,
             s_cal[0], s_cal[1], s_cal[2], s_cal[3]);
    gpio_config_t irq = { .pin_bit_mask = BIT64(PIN_TP_IRQ), .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&irq);
    ESP_LOGI(TAG, "T_IRQ (GPIO32) a riposo: %s", gpio_get_level(PIN_TP_IRQ) ? "alto" : "basso");
    xTaskCreatePinnedToCore(touch_task, "touch", 3072, NULL, RL_PRIO_INPUT, &s_tp_task, 0);
}
#else
void board_init(void)
{
    gpio_config_t boot = { .pin_bit_mask = BIT64(GPIO_NUM_0), .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&boot);
    /* Touch: reset, bus I2C a 400 kHz, interrupt sul fronte di discesa di INT */
    gpio_config_t rst = { .pin_bit_mask = BIT64(PIN_TP_RST), .mode = GPIO_MODE_OUTPUT };
    gpio_config(&rst);
    gpio_set_level(PIN_TP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_TP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_SDA,
        .scl_io_num = PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bh;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus, &bh));
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TP_ADDR,
        .scl_speed_hz = 400000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bh, &dev, &s_tp));

    xTaskCreatePinnedToCore(touch_task, "touch", 3072, NULL, RL_PRIO_INPUT, &s_tp_task, 0);
    gpio_config_t irq = {
        .pin_bit_mask = BIT64(PIN_TP_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&irq);
    gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    gpio_isr_handler_add(PIN_TP_INT, tp_isr, NULL);

    /* Batteria: ADC2_CH1 con calibrazione da eFuse */
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = ADC_UNIT_2 };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&ucfg, &s_adc));
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, ADC_CHANNEL_1, &ccfg));
    adc_cali_curve_fitting_config_t cal = {
        .unit_id = ADC_UNIT_2, .chan = ADC_CHANNEL_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cal, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "ADC senza calibrazione");
        s_cali = NULL;
    }

    /* Temperatura del chip */
    temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    ESP_ERROR_CHECK(temperature_sensor_install(&tcfg, &s_tsens));
    ESP_ERROR_CHECK(temperature_sensor_enable(s_tsens));

    xTaskCreatePinnedToCore(sensors_task, "sensors", 3072, NULL, RL_PRIO_UTILITY, NULL, 0);
}
#endif

#if !NUCLEO_BOARD_ILI9341
uint32_t board_touch_gap_us(bool reset)
{
    (void) reset;
    return 0;
}
#endif
