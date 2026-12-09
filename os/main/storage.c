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

#if defined(NUCLEO_SD_PROBE) && NUCLEO_BOARD_ILI9341
#include "driver/spi_master.h"
#include "driver/gpio.h"
/* prova: la linea MISO a riposo e il comando di reset della SD (CMD0) mandato a mano, a 400 kHz */
static void sd_probe(void)
{
    const int cs = CONFIG_NUCLEO_PIN_SD_CS;
    gpio_reset_pin(cs);
    gpio_set_direction(cs, GPIO_MODE_OUTPUT);
    gpio_set_level(cs, 1);
    spi_device_handle_t d;
    const spi_device_interface_config_t dc = { .clock_speed_hz = 400000, .mode = 0, .spics_io_num = -1, .queue_size = 1 };
    if (spi_bus_add_device(board_sd_spi_host(), &dc, &d) != ESP_OK) {
        ESP_LOGW("sd", "prova: dispositivo SPI non aggiunto");
        return;
    }
    ESP_LOGI("sd", "prova: MISO (GPIO%d) a riposo %s", CONFIG_NUCLEO_PIN_TP_DO,
             gpio_get_level(CONFIG_NUCLEO_PIN_TP_DO) ? "alta" : "BASSA");
    uint8_t tx[16], rx[16];
    memset(tx, 0xFF, sizeof(tx));
    spi_transaction_t t = { .length = 10 * 8, .tx_buffer = tx, .rx_buffer = rx };
    spi_device_polling_transmit(d, &t);         /* 80 clock con CS alto: la SD si sveglia */
    ESP_LOGI("sd", "prova: con CS alto MISO legge %02x %02x %02x %02x", rx[0], rx[1], rx[2], rx[3]);
    for (int k = 0; k < 3; k++) {
        gpio_set_level(cs, 0);
        const uint8_t cmd0[6] = { 0x40, 0, 0, 0, 0, 0x95 };
        memcpy(tx, cmd0, 6);
        memset(tx + 6, 0xFF, 10);
        spi_transaction_t q = { .length = 16 * 8, .tx_buffer = tx, .rx_buffer = rx };
        spi_device_polling_transmit(d, &q);
        gpio_set_level(cs, 1);
        memset(tx, 0xFF, 6);
        spi_transaction_t z = { .length = 8, .tx_buffer = tx, .rx_buffer = rx + 0 };
        uint8_t keep[10];
        memcpy(keep, rx + 6, 10);
        spi_device_polling_transmit(d, &z);
        ESP_LOGI("sd", "prova: CMD0 risposta %02x %02x %02x %02x %02x %02x %02x %02x (0x01 = SD presente)", keep[0],
                 keep[1], keep[2], keep[3], keep[4], keep[5], keep[6], keep[7]);
    }
    spi_bus_remove_device(d);
}
#endif

#if defined(NUCLEO_SD_BENCH)
#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"

/* il file piu' grande della scheda, fino a due livelli di cartelle */
static void biggest(const char *dir, int depth, char *best, size_t n, long *best_size)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *e;
    char path[160];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "%.60s/%.90s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth < 2) {
                biggest(path, depth + 1, best, n, best_size);
            }
        } else if (st.st_size > *best_size) {
            *best_size = st.st_size;
            snprintf(best, n, "%s", path);
        }
    }
    closedir(d);
}

/* prova: alla velocita' montata, 1 MB di settori grezzi, 1 MB di file letto e 1 MB scritto */
static void sd_bench(void)
{
    char path[160] = "";
    long size = 0;
    biggest(SD_ROOT, 0, path, sizeof(path), &size);
    const size_t B = 16 * 1024;
    uint8_t *buf = heap_caps_malloc(B, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) {
        return;
    }
    /* alla velocita' a cui la scheda si e' montata (sul modulo vero 5 MHz: vedi mount_task) */
    const int FREQ[] = { s_card ? s_card->real_freq_khz : 0 };
    for (size_t fi = 0; fi < sizeof(FREQ) / sizeof(FREQ[0]) && s_card; fi++) {
        /* settori grezzi: 1 MB a blocchi da 32 settori, ogni blocco fino a 3 tentativi */
        const int per = B / 512, total = 1024 * 1024 / 512;
        int errors = 0, lost = 0;
        int64_t t0 = esp_timer_get_time();
        for (int sec = 0; sec < total; sec += per) {
            int k = 0;
            while (k < 3 && sdmmc_read_sectors(s_card, buf, 2048 + sec, per) != ESP_OK) {
                k++;
            }
            errors += k;
            lost += k == 3;
        }
        double s = (esp_timer_get_time() - t0) / 1e6;
        ESP_LOGI(TAG, "prova a %d kHz: settori 1024 KB in %.2f s = %.0f KB/s, %d errori, %d blocchi persi", FREQ[fi],
                 s, 1024 / s, errors, lost);
        /* file: 1 MB del file piu' grande */
        FILE *f = path[0] ? fopen(path, "rb") : NULL;
        if (f) {
            long got = 0;
            t0 = esp_timer_get_time();
            while (got < 1024 * 1024) {
                const size_t k = fread(buf, 1, B, f);
                if (!k) {
                    break;
                }
                got += (long) k;
            }
            s = (esp_timer_get_time() - t0) / 1e6;
            fclose(f);
            ESP_LOGI(TAG, "prova a %d kHz: file %ld KB in %.2f s = %.0f KB/s%s", FREQ[fi], got / 1024, s, got / 1024.0 / s,
                     got < 1024 * 1024 ? " (INTERROTTA)" : "");
        }
        /* scrittura: 1 MB in un file temporaneo, poi cancellato */
        static const char *TMP = SD_ROOT "/nucleo.tmp";
        FILE *w = fopen(TMP, "wb");
        if (w) {
            memset(buf, 0x5A, B);
            long put = 0;
            t0 = esp_timer_get_time();
            while (put < 1024 * 1024 && fwrite(buf, 1, B, w) == B) {
                put += (long) B;
            }
            fflush(w);
            fsync(fileno(w));
            fclose(w);
            s = (esp_timer_get_time() - t0) / 1e6;
            remove(TMP);
            ESP_LOGI(TAG, "prova a %d kHz: scrittura %ld KB in %.2f s = %.0f KB/s%s", FREQ[fi], put / 1024, s,
                     put / 1024.0 / s, put < 1024 * 1024 ? " (INTERROTTA)" : "");
        }
    }
    heap_caps_free(buf);
}
#endif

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
#if defined(NUCLEO_SD_PROBE)
    sd_probe();
#endif
    esp_err_t err = ESP_ERR_NOT_FOUND;
    /*
     * Con i cavetti e il bus diviso col touch i 20 MHz possono rovinare i dati (sul modulo vero: la
     * scheda risponde al reset, poi il registro SCR riletto a 20 MHz arriva con il CRC sbagliato). Si
     * scende di velocita' finche' i dati arrivano giusti: la musica ne vuole 16 KB/s, anche 1 MHz basta.
     */
    static const int FREQ_KHZ[] = { 20000, 10000, 5000, 1000 };
    for (size_t i = 0; CONFIG_NUCLEO_PIN_SD_CS >= 0 && i < sizeof(FREQ_KHZ) / sizeof(FREQ_KHZ[0]); i++) {
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = board_sd_spi_host();
        host.max_freq_khz = FREQ_KHZ[i];
        sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot.gpio_cs = CONFIG_NUCLEO_PIN_SD_CS;
        slot.host_id = host.slot;
        err = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mc, &s_card);
        if (err != ESP_ERR_INVALID_CRC && err != ESP_ERR_INVALID_RESPONSE && err != ESP_ERR_INVALID_SIZE) {
            break;                  /* montata, oppure nessuna scheda: inutile rallentare */
        }
        ESP_LOGW(TAG, "a %d kHz i dati arrivano rovinati (%s): si rallenta", FREQ_KHZ[i], esp_err_to_name(err));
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
#if defined(NUCLEO_SD_BENCH)
        sd_bench();
#endif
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
