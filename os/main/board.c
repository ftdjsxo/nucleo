/*
 * Nucleo - periferiche della scheda
 *
 * Touch AXS5106L su I2C (SDA 42, SCL 41, INT 47, RST 48): un task sul core 0
 * legge il controller a ogni impulso di INT e pubblica l'ultimo campione.
 * Batteria su ADC2_CH1 (GPIO12) dietro un partitore 1/3.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/temperature_sensor.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "board.h"
#include "runloop.h"

#define PIN_SDA     42
#define PIN_SCL     41
#define PIN_TP_INT  47
#define PIN_TP_RST  48
#define TP_ADDR     0x63
#define TP_X_MAX    172

static const char *TAG = "board";

static i2c_master_dev_handle_t s_tp;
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
        touch_state_t t = s_touch;
        if (points > 0) {
            int x = ((d[2] & 0x0F) << 8) | d[3];
            int y = ((d[4] & 0x0F) << 8) | d[5];
            x = TP_X_MAX - x;           /* asse X speculare rispetto al vetro */
            t.x = x < 0 ? 0 : (x > 171 ? 171 : x);
            t.y = y < 0 ? 0 : (y > 319 ? 319 : y);
            t.down = true;
        } else {
            t.down = false;
        }
        const bool began = t.down && !down;
        down = t.down;
        t.t_us = esp_timer_get_time();
        t.seq++;
        portENTER_CRITICAL(&s_lock);
        s_touch = t;
        if (t.down) {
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
}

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

/* Pulsante BOOT (GPIO0, a massa quando premuto, pull-up): fa da tasto di blocco */
bool board_boot_pressed(void)
{
    return gpio_get_level(GPIO_NUM_0) == 0;
}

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
