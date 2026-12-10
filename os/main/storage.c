/*
 * Nucleo - scheda microSD (vedi storage.h)
 */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "diskio_sdmmc.h"
#include "lcd.h"
#if NUCLEO_BOARD_ILI9341
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "board.h"
#else
#include "driver/sdmmc_host.h"
#endif
#include "runloop.h"
#include "storage.h"
#include "swap.h"

static const char *TAG = "sd";

static volatile sd_state_t s_state = SD_PENDING;
static sdmmc_card_t *s_card;
static void (*s_cb[4])(sd_event_t);
static int s_ncb;
static bool s_started;
static SemaphoreHandle_t s_io;          /* standby: niente comandi alla scheda mentre si dorme */
static SemaphoreHandle_t s_left;        /* la UI ha chiuso i file della scheda che se ne va */
static volatile int s_req;
#if NUCLEO_BOARD_ILI9341
static int s_khz;                       /* la velocita' a cui la scheda si e' montata l'ultima volta */
#endif
static volatile int64_t s_refused_us;   /* l'ultima espulsione annullata (swap in uso) */
enum { REQ_NONE, REQ_EJECT, REQ_MOUNT };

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

/* ---------------------------------------------------------------- montaggio */

static void dispatch(void *data)
{
    const sd_event_t ev = *(const sd_event_t *) data;
    for (int i = 0; i < s_ncb; i++) {
        s_cb[i](ev);
    }
    if (ev == SD_EV_LEAVING) {
        xSemaphoreGive(s_left);
    }
}

static void post(sd_event_t ev)
{
    rl_main_async(dispatch, &ev, sizeof(ev));
}

static char s_drv[3] = "0:";            /* il volume per le funzioni di FatFs (storage_drive) */

#if defined(NUCLEO_SD_BARE) && NUCLEO_BOARD_ILI9341
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "ff.h"
/*
 * Profilo Rete: la FAT senza lo strato POSIX (la VFS tiene ~4 KB di buffer per i percorsi, e qui
 * Music e File non ci sono). La scheda la usa solo lo swap, con le funzioni di FatFs: ~1,5 KB.
 */
static FATFS *s_fs;

static esp_err_t mount_bare(const sdmmc_host_t *host_in, const sdspi_device_config_t *slot, sdmmc_card_t **out)
{
    sdmmc_host_t host = *host_in;
    BYTE pdrv = 0xFF;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }
    sdmmc_card_t *card = calloc(1, sizeof(*card));
    FATFS *fs = calloc(1, sizeof(FATFS));
    if (!card || !fs) {
        free(card);
        free(fs);
        return ESP_ERR_NO_MEM;
    }
    int handle = -1;
    esp_err_t err = host.init();
    if (err == ESP_OK) {
        err = sdspi_host_init_device(slot, &handle);
    }
    if (err == ESP_OK) {
        host.slot = handle;
        err = sdmmc_card_init(&host, card);
    }
    if (err == ESP_OK) {
        ff_diskio_register_sdmmc(pdrv, card);
        const char drv[3] = { (char) ('0' + pdrv), ':', 0 };
        if (f_mount(fs, drv, 1) != FR_OK) {
            ff_diskio_unregister(pdrv);
            err = ESP_FAIL;
        }
    }
    if (err != ESP_OK) {
        if (handle >= 0) {
            sdspi_host_remove_device(handle);
        }
        free(card);
        free(fs);
        return err;
    }
    s_fs = fs;
    *out = card;
    return ESP_OK;
}

static void unmount_bare(void)
{
    const BYTE pdrv = ff_diskio_get_pdrv_card(s_card);
    const char drv[3] = { (char) ('0' + pdrv), ':', 0 };
    f_mount(NULL, drv, 0);
    ff_diskio_unregister(pdrv);
    sdspi_host_remove_device(s_card->host.slot);
    free(s_card);
    free(s_fs);
    s_fs = NULL;
}
#endif

/* i messaggi del driver quando si riprova senza scheda (sulla scheda S3: un montaggio ogni 3 s) */
static void quiet(bool on)
{
    static const char *const TAGS[] = { "sdmmc_common", "sdmmc_sd", "sdmmc_init", "sdmmc_req", "vfs_fat_sdmmc",
                                        "sdspi_transaction", "sdspi_host" };
    for (size_t i = 0; i < sizeof(TAGS) / sizeof(TAGS[0]); i++) {
        esp_log_level_set(TAGS[i], on ? ESP_LOG_NONE : (esp_log_level_t) CONFIG_LOG_DEFAULT_LEVEL);
    }
}

static esp_err_t mount(void)
{
    const esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = false,
        /* ogni file aperto insieme costa ~560 byte fissi: in Grafica il brano, la lettura della libreria,
           lo swap e un'app .par; in Rete lo swap e un'app */
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
#if NUCLEO_BOARD_ILI9341
    /* microSD del modulo in modo SPI, sul bus del touch (board.c); a 20 MHz: ~1,5 MB/s, la musica ne usa 16 KB/s */
    esp_err_t err = ESP_ERR_NOT_FOUND;
    /*
     * Con i cavetti e il bus diviso col touch i 20 MHz possono rovinare i dati (sul modulo vero: la
     * scheda risponde al reset, poi il registro SCR riletto a 20 MHz arriva con il CRC sbagliato). Si
     * scende di velocita' finche' i dati arrivano giusti: la musica ne vuole 16 KB/s, anche 1 MHz basta.
     * Le volte dopo si riparte dalla velocita' buona.
     */
    static const int FREQ_KHZ[] = { 20000, 10000, 5000, 1000 };
    for (size_t i = 0; CONFIG_NUCLEO_PIN_SD_CS >= 0 && i < sizeof(FREQ_KHZ) / sizeof(FREQ_KHZ[0]); i++) {
        if (s_khz && FREQ_KHZ[i] > s_khz) {
            continue;
        }
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = board_sd_spi_host();
        host.max_freq_khz = FREQ_KHZ[i];
        sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot.gpio_cs = CONFIG_NUCLEO_PIN_SD_CS;
        slot.host_id = host.slot;
#if defined(NUCLEO_SD_BARE)
        (void) mc;
        err = mount_bare(&host, &slot, &s_card);
#else
        err = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mc, &s_card);
#endif
        if (err == ESP_OK) {
            s_khz = FREQ_KHZ[i];
        }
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
    return err;
}

#if NUCLEO_BOARD_ILI9341
#define CAN_PROBE 1
/*
 * C'e' una scheda nello slot? Il modulo non ha la linea "scheda presente": si manda il reset della SD
 * (CMD0) a 400 kHz, meno di 1 ms di bus. Risponde 0x01 (in attesa) una scheda qualsiasi, montata
 * o no; senza scheda la linea MISO resta alta e non risponde nessuno.
 */
static bool card_answers(void)
{
    const int cs = CONFIG_NUCLEO_PIN_SD_CS;
    if (cs < 0) {
        return false;
    }
    spi_device_handle_t d;
    const spi_device_interface_config_t dc = { .clock_speed_hz = 400000, .mode = 0, .spics_io_num = -1, .queue_size = 1 };
    if (spi_bus_add_device(board_sd_spi_host(), &dc, &d) != ESP_OK) {
        return false;
    }
    gpio_set_level(cs, 1);
    gpio_set_direction(cs, GPIO_MODE_OUTPUT);
    bool here = false;
    spi_device_acquire_bus(d, portMAX_DELAY);
    /* fino a tre reset: una scheda appena smontata puo' essere ancora a meta' di un comando */
    for (int k = 0; k < 3 && !here; k++) {
        uint8_t tx[16], rx[16];
        memset(tx, 0xFF, sizeof(tx));
        memset(rx, 0xFF, sizeof(rx));
        spi_transaction_t t = { .length = 10 * 8, .tx_buffer = tx };
        spi_device_polling_transmit(d, &t);     /* 80 clock con CS alto: la scheda si sveglia */
        gpio_set_level(cs, 0);
        static const uint8_t CMD0[6] = { 0x40, 0, 0, 0, 0, 0x95 };
        memcpy(tx, CMD0, sizeof(CMD0));
        spi_transaction_t q = { .length = 16 * 8, .tx_buffer = tx, .rx_buffer = rx };
        spi_device_polling_transmit(d, &q);
        gpio_set_level(cs, 1);
        memset(tx, 0xFF, sizeof(tx));
        spi_transaction_t z = { .length = 8, .tx_buffer = tx };
        spi_device_polling_transmit(d, &z);     /* un byte con CS alto: la scheda lascia MISO */
        for (int i = 6; i < 16; i++) {
            if (!(rx[i] & 0x80)) {
                here = rx[i] == 0x01;           /* la prima risposta R1 */
                break;
            }
        }
    }
    spi_device_release_bus(d);
    spi_bus_remove_device(d);
    return here;
}
#else
#define CAN_PROBE 0
static bool card_answers(void)
{
    return true;                                /* SDMMC: si prova a montare, ogni 3 s */
}
#endif

/* montaggio e accensione dello swap; false se non si monta */
static bool try_mount(bool boot)
{
    s_state = SD_PENDING;
    if (!boot) {
        quiet(true);
    }
    const size_t ram0 = heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    const esp_err_t err = mount();
    quiet(false);
    if (err == ESP_OK) {
        s_drv[0] = (char) ('0' + ff_diskio_get_pdrv_card(s_card));
        ESP_LOGI(TAG, "%s, %llu MB, %u kHz, %d byte di RAM", s_card->cid.name,
                 (unsigned long long) s_card->csd.capacity * s_card->csd.sector_size >> 20,
                 (unsigned) s_card->real_freq_khz,
                 (int) (ram0 - heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL)));
#if defined(NUCLEO_SD_BENCH)
        sd_bench();
#endif
        swap_attach();
        s_state = SD_READY;
        post(SD_EV_READY);
        return true;
    }
    if (boot) {
        ESP_LOGW(TAG, "nessuna scheda (%s)", esp_err_to_name(err));
    } else if (CAN_PROBE) {
        ESP_LOGW(TAG, "la scheda risponde ma non si monta (%s): formattarla FAT32", esp_err_to_name(err));
    }
    s_card = NULL;
    s_state = SD_ABSENT;
    return false;
}

static void unmount(void)
{
    if (s_card) {
#if defined(NUCLEO_SD_BARE) && NUCLEO_BOARD_ILI9341
        unmount_bare();
#else
        esp_vfs_fat_sdcard_unmount(SD_ROOT, s_card);
#endif
        s_card = NULL;
    }
}

/*
 * Il controllo della scheda gira sul lavoratore "utility" del runloop (quello che legge le cartelle
 * di File), chiamato da un timer ogni secondo e subito quando la UI chiede di espellere o montare:
 * nessun task fisso (4 KB di pila in meno, che servono al decoder MP3).
 */
static bool s_bad;                      /* una scheda risponde ma non si monta: si aspetta che la tolgano */
static int s_misses, s_tick;
static volatile bool s_queued;          /* un controllo gia' in coda */

static void poll_job(void *data)
{
    (void) data;
    s_queued = false;
    bool bad = s_bad;
    int misses = s_misses, tick = s_tick;
    xSemaphoreTake(s_io, portMAX_DELAY);
    const int req = s_req;
    s_req = REQ_NONE;
    tick++;
    if (req == REQ_EJECT && s_state == SD_EJECTING) {
        /* i blocchi parcheggiati per poco (un lavoro in corso) hanno 2 s per rientrare */
        bool idle = swap_detach();
        for (int i = 0; i < 20 && !idle; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            idle = swap_detach();
        }
        if (idle) {
            vTaskDelay(pdMS_TO_TICKS(150));         /* chi stava leggendo finisce il suo pezzo */
            unmount();
            misses = 0;
            s_state = SD_EJECTED;
            ESP_LOGI(TAG, "espulsa: si puo' togliere");
        } else {
            /* dati parcheggiati da chi e' ancora aperto: resta montata */
            ESP_LOGW(TAG, "espulsione annullata: %u KB parcheggiati nello swap", (unsigned) (swap_used_bytes() / 1024));
            swap_reopen();
            s_refused_us = esp_timer_get_time();
            s_state = SD_READY;
            post(SD_EV_READY);
        }
    } else if (req == REQ_MOUNT && s_state == SD_EJECTED) {
        bad = !try_mount(false);
    } else if (s_state == SD_READY) {
        /* comando di stato (CMD13): una scheda tolta non risponde. Senza RAM (il comando non parte) non dice
           niente sulla scheda: un momento di memoria esaurita non deve buttare lo swap */
        const esp_err_t st = sdmmc_get_status(s_card);
        if (st == ESP_OK) {
            misses = 0;
        } else if (st != ESP_ERR_NO_MEM && heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) >= 1024) {
            if (!misses++) {
                ESP_LOGW(TAG, "la scheda non risponde (%s): si riprova", esp_err_to_name(st));
            }
        }
        if (misses >= 3) {
            ESP_LOGW(TAG, "scheda tolta senza espellerla");
            s_state = SD_ABSENT;
            swap_lost();
            xSemaphoreTake(s_left, 0);
            post(SD_EV_LEAVING);
            xSemaphoreGive(s_io);
            xSemaphoreTake(s_left, pdMS_TO_TICKS(2000));    /* le app hanno chiuso i file */
            vTaskDelay(pdMS_TO_TICKS(150));
            xSemaphoreTake(s_io, portMAX_DELAY);
            unmount();
            misses = 0;
            bad = false;
        }
    } else if (s_state == SD_EJECTED) {
        /* tolta: due controlli di fila senza risposta */
        misses = CAN_PROBE && !card_answers() ? misses + 1 : 0;
        if (misses >= 2) {
            s_state = SD_ABSENT;
            misses = 0;
            ESP_LOGI(TAG, "scheda tolta");
        }
    } else if (s_state == SD_ABSENT && (CAN_PROBE || tick % 3 == 0)) {
        /* una scheda che risponde ma non si e' montata si riprova ogni 10 s: un errore di passaggio (all'avvio,
           un contatto) non deve chiedere di toglierla e rimetterla */
        static int bad_tick;
        if (!card_answers()) {
            bad = false;
        } else if (!bad || !CAN_PROBE || tick - bad_tick >= 10) {
            if (CAN_PROBE && !bad) {
                ESP_LOGI(TAG, "scheda inserita");
            }
            bad = !try_mount(false);
            bad_tick = tick;
        }
    }
    xSemaphoreGive(s_io);
    s_bad = bad;
    s_misses = misses;
    s_tick = tick;
}

static void kick(void)
{
    if (!s_queued) {
        s_queued = true;
        if (!rl_async(QOS_UTILITY, poll_job, NULL, 0)) {
            s_queued = false;
        }
    }
}

static void poll_timer(void *arg)
{
    (void) arg;
    kick();
}

static void boot_job(void *data)
{
    (void) data;
#if defined(NUCLEO_SD_PROBE) && NUCLEO_BOARD_ILI9341
    sd_probe();
#endif
    xSemaphoreTake(s_io, portMAX_DELAY);
    s_bad = !try_mount(true) && CAN_PROBE && card_answers();
    xSemaphoreGive(s_io);
    static const esp_timer_create_args_t ta = { .callback = poll_timer, .name = "sd" };
    esp_timer_handle_t t;
    if (esp_timer_create(&ta, &t) == ESP_OK) {
        esp_timer_start_periodic(t, 1000000);
    }
}

void storage_init(void)
{
    s_io = xSemaphoreCreateMutex();
    s_left = xSemaphoreCreateBinary();
    /* il montaggio interroga la scheda (centinaia di ms): mai sul task della UI */
    s_started = rl_async(QOS_UTILITY, boot_job, NULL, 0);
}

sd_state_t storage_state(void)
{
    return s_state;
}

const char *storage_drive(void)
{
    return s_drv;
}

bool storage_present(void)
{
    return s_state == SD_READY || s_state == SD_PENDING;
}

uint64_t storage_capacity(void)
{
    sdmmc_card_t *c = s_card;
    return s_state == SD_READY && c ? (uint64_t) c->csd.capacity * c->csd.sector_size : 0;
}

void storage_listen(void (*cb)(sd_event_t ev))
{
    if (s_ncb < 4) {
        s_cb[s_ncb++] = cb;
    }
}

bool storage_eject(void)
{
    if (s_state != SD_READY || !s_started) {
        return false;
    }
    s_state = SD_EJECTING;
    for (int i = 0; i < s_ncb; i++) {
        s_cb[i](SD_EV_LEAVING);         /* siamo gia' sul task della UI */
    }
    s_req = REQ_EJECT;
    kick();
    return true;
}

bool storage_eject_refused(void)
{
    return s_refused_us && esp_timer_get_time() - s_refused_us < 3000000;
}

void storage_mount(void)
{
    if (s_state == SD_EJECTED && s_started) {
        s_req = REQ_MOUNT;
        kick();
    }
}

void storage_hold(bool on)
{
    if (!s_io) {
        return;
    }
    if (on) {
        xSemaphoreTake(s_io, portMAX_DELAY);
    } else {
        xSemaphoreGive(s_io);
    }
}
