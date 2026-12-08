/*
 * Nucleo - scheda microSD (vedi storage.h)
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "lcd.h"
#if NUCLEO_BOARD_ILI9341
#include "driver/sdspi_host.h"
#include "board.h"
#else
#include "driver/sdmmc_host.h"
#endif
#include "runloop.h"
#include "storage.h"

static const char *TAG = "sd";

static volatile sd_state_t s_state = SD_PENDING;
static sdmmc_card_t *s_card;
static void (*s_cb[4])(void);
static int s_ncb;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void notify(void *data)
{
    (void) data;
    for (int i = 0; i < s_ncb; i++) {
        s_cb[i]();
    }
}

static void mount_task(void *arg)
{
    (void) arg;
    const esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = false,
        .max_files = 6,
        .allocation_unit_size = 16 * 1024,
    };
#if NUCLEO_BOARD_ILI9341
    /* microSD del modulo in modo SPI, sul bus del touch (board.c); a 20 MHz: ~1,5 MB/s, la musica ne usa 16 KB/s */
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (CONFIG_NUCLEO_PIN_SD_CS >= 0) {
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = board_sd_spi_host();
        host.max_freq_khz = 20000;
        sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot.gpio_cs = CONFIG_NUCLEO_PIN_SD_CS;
        slot.host_id = host.slot;
        err = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mc, &s_card);
    }
#else
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;       /* 40 MHz x 4 bit: ~15 MB/s, il video ne usa 0,2 */
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = 16;
    slot.cmd = 15;
    slot.d0 = 17;
    slot.d1 = 18;
    slot.d2 = 13;
    slot.d3 = 14;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_ROOT, &host, &slot, &mc, &s_card);
#endif
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%s, %llu MB, %u kHz", s_card->cid.name,
                 (unsigned long long) s_card->csd.capacity * s_card->csd.sector_size >> 20,
                 (unsigned) s_card->real_freq_khz);
        s_state = SD_READY;
    } else {
        ESP_LOGW(TAG, "nessuna scheda (%s)", esp_err_to_name(err));
        s_state = SD_ABSENT;
    }
    portENTER_CRITICAL(&s_lock);
    const bool any = s_ncb > 0;
    portEXIT_CRITICAL(&s_lock);
    if (any) {
        rl_main_async(notify, NULL, 0);
    }
    vTaskDelete(NULL);
}

void storage_init(void)
{
    /* il montaggio interroga la scheda (centinaia di ms): mai sul task della UI */
    xTaskCreatePinnedToCore(mount_task, "sd-mount", 4096, NULL, RL_PRIO_UTILITY, NULL, 1);
}

sd_state_t storage_state(void)
{
    return s_state;
}

uint64_t storage_capacity(void)
{
    return s_state == SD_READY && s_card ? (uint64_t) s_card->csd.capacity * s_card->csd.sector_size : 0;
}

void storage_on_ready(void (*cb)(void))
{
    portENTER_CRITICAL(&s_lock);
    if (s_ncb < 4) {
        s_cb[s_ncb++] = cb;
    }
    portEXIT_CRITICAL(&s_lock);
}
