/*
 * Nucleo - servizio audio (vedi audio.h)
 */
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/i2s_pdm.h"
#include "audio.h"
#include "kernel.h"
#include "runloop.h"

#include "nucleo_cfg.h"
#if NUCLEO_BOARD_ILI9341
#define BUZZER_GPIO     CONFIG_NUCLEO_PIN_AUDIO
#else
#define BUZZER_GPIO     2
#endif
#define BLOCK           256             /* campioni per giro del mixer (5.8 ms) */
#define DMA_DESC        6
#define DMA_FRAMES      240             /* latenza della DMA: 6 x 240 campioni = 33 ms */
#if NUCLEO_FULL
#define RING            (48000 * 2)     /* 2 s di flusso alla frequenza massima */
#else
#define RING            (4096)          /* senza PSRAM: 93 ms a 44,1 kHz, 8 KB di RAM interna (16 KB non lasciavano
                                           posto al decoder MP3 con Music aperta, misurato sulla scheda) */
#endif
#define SINE_N          1024

static const char *TAG = "audio";

static struct {
    i2s_chan_handle_t tx;
    bool ok, mute;
    float volume;

    /* flusso */
    int16_t *ring;
    volatile uint32_t head, tail;       /* scrive il decoder in tail, legge il mixer da head */
    volatile uint32_t gen;              /* cambia a ogni apertura o svuotamento */
    int rate;
    bool open, paused;
    double pos;                         /* frazione di campione per il ricampionamento */
    volatile int64_t consumed;          /* campioni della sorgente gia' passati al mixer */
    uint64_t written_out;               /* campioni d'uscita consegnati alla DMA */
    float gain;                         /* rampa del flusso: niente click su pausa, ripresa e salti */
    float level;
    SemaphoreHandle_t space;            /* segnalato quando il mixer libera spazio */
    portMUX_TYPE lock;

    /* voce del piano */
    float freq, ph[3], env;
    bool held;
} A = { .volume = 0.8f, .lock = portMUX_INITIALIZER_UNLOCKED };

static int16_t s_sine[SINE_N];

/* Il servizio (vedi kernel.h): I2S, DMA, anello e mixer esistono solo mentre qualcuno suona */
static TaskHandle_t s_task;
static volatile bool s_quit;
static SemaphoreHandle_t s_done;
static bool audio_start(void);
static void audio_stop(void);
static kservice_t s_svc = {
    .name = "audio",
    .ram = RING * sizeof(int16_t) + DMA_DESC * DMA_FRAMES * sizeof(int16_t) + 4096 + 1024,
    .linger_ms = 3000,                  /* un brano dopo l'altro, un tasto dopo l'altro: resta acceso */
    .start = audio_start,
    .stop = audio_stop,
};

static inline uint32_t ring_count(void)
{
    return (A.tail - A.head + RING) % RING;
}

/* ---------------------------------------------------------------- mixer */

static void mix_block(int16_t *out, int n)
{
    float acc[BLOCK];
    memset(acc, 0, sizeof(float) * n);

    /*
     * Flusso, ricampionato con interpolazione lineare. Lo stato si copia all'inizio
     * del blocco e si riscrive alla fine solo se nel frattempo nessuno ha riaperto o
     * svuotato il flusso (gen): niente blocchi lunghi a interrupt spenti.
     * La pausa non e' un taglio: il guadagno scende a zero in un blocco (5 ms) e
     * solo allora il flusso si ferma; alla ripresa risale. Sul buzzer un gradino
     * di tensione e' un "toc" ben udibile.
     */
    portENTER_CRITICAL(&A.lock);
    const uint32_t gen = A.gen;
    uint32_t head = A.head;
    double pos = A.pos;
    const int rate = A.rate;
    const bool want = A.open && !A.paused && rate > 0;
    portEXIT_CRITICAL(&A.lock);
    if (A.open && rate > 0 && (want || A.gain > 0.0001f)) {
        const double step = (double) rate / AUDIO_RATE;
        const float target = want ? 1.0f : 0.0f;
        const float dg = (target - A.gain) / n;
        float g = A.gain, peak = 0;
        int64_t adv_total = 0;
        for (int i = 0; i < n; i++) {
            const uint32_t avail = (A.tail - head + RING) % RING;
            if (avail < 2) {
                break;                  /* il decoder e' in ritardo: silenzio, niente click */
            }
            const int16_t a = A.ring[head], b = A.ring[(head + 1) % RING];
            const float f = (float) pos;
            const float x = (a + (b - a) * f) * (1.0f / 32768.0f) * g;
            g += dg;
            acc[i] += x;
            peak = fmaxf(peak, fabsf(x));
            pos += step;
            const uint32_t adv = (uint32_t) pos;
            if (adv) {
                pos -= adv;
                head = (head + adv) % RING;
                adv_total += adv;
            }
        }
        A.gain = target;
        portENTER_CRITICAL(&A.lock);
        if (A.gen == gen) {
            A.head = head;
            A.pos = pos;
            A.consumed += adv_total;
        }
        portEXIT_CRITICAL(&A.lock);
        A.level = A.level * 0.9f + peak * 0.1f;
        xSemaphoreGive(A.space);
    } else {
        A.level *= 0.9f;
    }

    /* voce del piano: fondamentale e due armoniche, le piu' alte si spengono prima */
    if (A.env > 0.0005f || A.held) {
        const float inc = A.freq * SINE_N / AUDIO_RATE;
        for (int i = 0; i < n; i++) {
            /* attacco istantaneo, decadimento verso il sostegno, rilascio rapido */
            const float target = A.held ? 0.3f : 0.0f;
            A.env += (target - A.env) * (A.held ? 0.00012f : 0.0012f);
            const float s1 = s_sine[(uint32_t) A.ph[0] & (SINE_N - 1)];
            const float s2 = s_sine[(uint32_t) A.ph[1] & (SINE_N - 1)];
            const float s3 = s_sine[(uint32_t) A.ph[2] & (SINE_N - 1)];
            acc[i] += A.env * (s1 * 0.6f + s2 * 0.25f * A.env + s3 * 0.12f * A.env * A.env) * (1.0f / 32768.0f);
            A.ph[0] += inc;
            A.ph[1] += inc * 2;
            A.ph[2] += inc * 3;
            if (A.ph[0] >= SINE_N * 64.0f) {
                A.ph[0] -= SINE_N * 64.0f;
                A.ph[1] -= SINE_N * 128.0f;
                A.ph[2] -= SINE_N * 192.0f;
            }
        }
    }

    const float g = A.mute ? 0 : A.volume * 32767.0f;
    for (int i = 0; i < n; i++) {
        float v = acc[i] * g;
        out[i] = (int16_t) (v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    }
#ifdef AUDIO_TEST_RAMP
    /* verifica del percorso DMA: un contatore che sale di 1 a ogni campione */
    static uint16_t ramp;
    for (int i = 0; i < n; i++) {
        out[i] = (int16_t) ramp++;
    }
#endif
}

static void audio_task(void *arg)
{
    int16_t block[BLOCK];
    while (!s_quit) {
        mix_block(block, BLOCK);
        size_t done = 0;
        /* la DMA detta il ritmo: si blocca finche' un buffer non si libera (5 ms, mai 100) */
        i2s_channel_write(A.tx, block, sizeof(block), &done, pdMS_TO_TICKS(100));
        A.written_out += done / sizeof(int16_t);
    }
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

void audio_init(void)
{
    for (int i = 0; i < SINE_N; i++) {
        s_sine[i] = (int16_t) (sinf(i * 6.2831853f / SINE_N) * 32767);
    }
    A.space = xSemaphoreCreateBinary();
    s_done = xSemaphoreCreateBinary();
#if NUCLEO_FULL
    /* con la PSRAM l'audio non costa RAM interna: sempre acceso, come prima del kernel */
    k_acquire(&s_svc);
#endif
}

bool audio_acquire(void)
{
    return k_acquire(&s_svc);
}

void audio_release(void)
{
    k_release(&s_svc);
}

void audio_acquire_async(void)
{
    k_acquire_async(&s_svc);
}

void audio_release_async(void)
{
    k_release_async(&s_svc);
}

static bool audio_start(void)
{
    A.ring = big_malloc(RING * sizeof(int16_t));
    if (!A.ring) {
        return false;
    }
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = DMA_DESC;
    cc.dma_frame_num = DMA_FRAMES;
    cc.auto_clear = true;
    if (i2s_new_channel(&cc, &A.tx, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "I2S0 non disponibile");
        heap_caps_free(A.ring);
        A.ring = NULL;
        return false;
    }
    i2s_pdm_tx_config_t pc = {
        .clk_cfg = I2S_PDM_TX_CLK_DEFAULT_CONFIG(AUDIO_RATE_HZ),
        .slot_cfg = I2S_PDM_TX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = -1,                  /* il buzzer non ha bisogno del clock PDM */
            .dout = BUZZER_GPIO,
        },
    };
    if (i2s_channel_init_pdm_tx_mode(A.tx, &pc) != ESP_OK || i2s_channel_enable(A.tx) != ESP_OK) {
        ESP_LOGE(TAG, "PDM sul GPIO%d non configurabile", BUZZER_GPIO);
        i2s_del_channel(A.tx);
        A.tx = NULL;
        heap_caps_free(A.ring);
        A.ring = NULL;
        return false;
    }
    s_quit = false;
    /* sul core 0, sopra al disegno: un buco nell'audio si sente piu' di un frame */
    if (xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL, RL_PRIO_AUDIO, &s_task, 0) != pdPASS) {
        i2s_channel_disable(A.tx);
        i2s_del_channel(A.tx);
        A.tx = NULL;
        heap_caps_free(A.ring);
        A.ring = NULL;
        return false;
    }
    A.ok = true;
    return true;
}

/* Solo senza utenti (kernel): nessun flusso aperto, nessun tasto del piano */
static void audio_stop(void)
{
    s_quit = true;
    xSemaphoreTake(s_done, pdMS_TO_TICKS(500));
    s_task = NULL;
    A.ok = false;
    i2s_channel_disable(A.tx);
    i2s_del_channel(A.tx);
    A.tx = NULL;
    portENTER_CRITICAL(&A.lock);
    A.open = false;
    int16_t *r = A.ring;
    A.ring = NULL;
    portEXIT_CRITICAL(&A.lock);
    heap_caps_free(r);
}

void audio_set_mute(bool mute)
{
    A.mute = mute;
}

void audio_set_volume(float v)
{
    A.volume = v < 0 ? 0 : (v > 1 ? 1 : v);
}

/* ---------------------------------------------------------------- flusso */

void audio_stream_open(int rate)
{
    portENTER_CRITICAL(&A.lock);
    A.gen++;
    A.head = A.tail = 0;
    A.pos = 0;
    A.consumed = 0;
    A.rate = rate;
    A.paused = false;
    A.open = A.ring != NULL;
    portEXIT_CRITICAL(&A.lock);
    A.gain = 0;                         /* si parte dal silenzio e si sale in un blocco */
    /* niente segnali qui: chi scrive e' chi apre, e si puo' chiamare in una sezione critica */
}

int audio_stream_write(const int16_t *pcm, int n, int timeout_ms)
{
    int done = 0;
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (done < n && A.open) {
        const uint32_t space = RING - 1 - ring_count();
        if (space == 0) {
            const TickType_t now = xTaskGetTickCount();
            if (now >= until || xSemaphoreTake(A.space, until - now) != pdTRUE) {
                break;
            }
            continue;
        }
        const uint32_t k = (uint32_t) (n - done) < space ? (uint32_t) (n - done) : space;
        const uint32_t t = A.tail;
        for (uint32_t i = 0; i < k; i++) {
            A.ring[(t + i) % RING] = pcm[done + i];
        }
        A.tail = (t + k) % RING;
        done += k;
    }
    return done;
}

void audio_stream_pause(bool pause)
{
    A.paused = pause;
}

bool audio_stream_paused(void)
{
    return A.paused;
}

void audio_stream_flush(void)
{
    portENTER_CRITICAL(&A.lock);
    A.gen++;
    A.head = A.tail;
    A.pos = 0;
    portEXIT_CRITICAL(&A.lock);
    A.gain = 0;
    xSemaphoreGive(A.space);
}

void audio_stream_close(void)
{
    A.open = false;
    xSemaphoreGive(A.space);
}

uint32_t audio_stream_queued(void)
{
    return A.open ? ring_count() : 0;
}

/* Campioni della sorgente gia' usciti dal buzzer: passati al mixer meno quelli ancora in DMA */
double audio_stream_played(void)
{
    if (!A.rate) {
        return 0;
    }
    const double lag = (double) (DMA_DESC * DMA_FRAMES) * A.rate / AUDIO_RATE;
    portENTER_CRITICAL_SAFE(&A.lock);       /* 64 bit: niente letture a meta' */
    const int64_t c = A.consumed;
    portEXIT_CRITICAL_SAFE(&A.lock);
    const double s = (double) c - lag;
    return s > 0 ? s : 0;
}

double audio_stream_clock(void)
{
    return A.rate ? audio_stream_played() / A.rate : 0;
}

float audio_stream_level(void)
{
    return A.level;
}

/* ---------------------------------------------------------------- piano */

void audio_tone_on(float freq)
{
    A.freq = freq;
    A.ph[0] = A.ph[1] = A.ph[2] = 0;
    A.env = 1.0f;
    A.held = true;
}

void audio_tone_off(void)
{
    A.held = false;
}

bool audio_running(void)
{
    return k_running(&s_svc);
}
