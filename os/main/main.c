/*
 * Nucleo - avvio e ciclo dei frame
 *
 * Il ritmo lo da' la scansione del pannello (vsync.c): ogni frame comincia in
 * modo che la scrittura parta davanti al fascio, e prima di scrivere si
 * controlla che la scansione non strappi la zona cambiata. Se il pannello non
 * risponde alla lettura della linea, un timer a 60 Hz fa da ritmo.
 * Il task della UI (core 1) a ogni frame
 * legge il touch, aggiorna la fisica, costruisce la scena e la presenta.
 * Il driver video consuma le strisce in DMA mentre la CPU disegna le
 * successive; touch, sensori e l'interrupt del display vivono sul core 0.
 */
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "board.h"
#include "gfx.h"
#include "lcd.h"
#include "ui.h"
#include "autopilot.h"
#include "vsync.h"
#include "runloop.h"
#include "clock.h"
#include "storage.h"
#include "swap.h"
#include "nk.h"
#include "kernel.h"
#include "esp_sleep.h"
#include "esp_rom_uart.h"
#include "apps.h"
#if NUCLEO_NET
#include "wifi.h"
#endif
#include "audio.h"
#include "media.h"

/* Log dal task della UI: formattato qui, scritto sulla console dalla coda background */
#define UI_LOG(fmt, ...) rl_log("I (%lu) %s: " fmt, (unsigned long) (esp_timer_get_time() / 1000), TAG, ##__VA_ARGS__)

#define FRAME_US    16667

static const char *TAG = "nucleo";
static SemaphoreHandle_t s_tick;
static int64_t s_t_hook;

static void finish_pending(void);
#if NUCLEO_BOARD_ILI9341
static void standby_run(void);
static bool s_wake_show;                    /* dopo lo standby: display e luce al primo fotogramma intero */
static int64_t s_wake_t;
#endif

/*
 * Prima di toccare il bus: il frame precedente puo' essere ancora in DMA (il
 * successivo si prepara mentre quello esce, come su iOS). Qui si aspetta che il
 * bus si liberi, si chiude il conto del frame precedente, si rilegge la linea
 * della scansione e si aspetta il momento sicuro.
 */
#ifdef NUCLEO_DIRTY_LOG
static struct {
    int64_t t_safe;
    int x0, y0, x1, y1;
    vsync_diag_t d;
    bool on;
} s_wlog;
#endif

static void write_hook(int phase, int x0, int y0, int x1, int y1)
{
    if (phase == 0) {
        s_t_hook = esp_timer_get_time();
        lcd_wait_idle();
        finish_pending();
        vsync_correct();
        return;
    }
    vsync_wait_safe(x0, y0, x1, y1);
#ifdef NUCLEO_DIRTY_LOG
    s_wlog.t_safe = esp_timer_get_time();
    s_wlog.x0 = x0;
    s_wlog.y0 = y0;
    s_wlog.x1 = x1;
    s_wlog.y1 = y1;
    s_wlog.d = *vsync_diag();
    s_wlog.on = true;
#endif
}

#ifdef NUCLEO_AUTOPILOT
/* Risultati per scena del copione */
static struct {
    int frames, presented, late, dropped;
    double sum_ms, max_ms, render_ms;
} s_scene[AUTOPILOT_MAX_SCENES];

/* pile dei nostri task: il minimo di spazio mai rimasto libero, per dimensionarle (campione al secondo) */
static const char *const STK_NAME[] = { "ui", "gfx0", "media", "audio", "net", "q-interactive", "q-utility",
                                        "q-background", "tiT", "sys_evt", "esp_timer" };
#define STK_N (sizeof(STK_NAME) / sizeof(STK_NAME[0]))
static uint32_t s_stk_min[STK_N];
static void stack_sample(void)
{
    for (size_t i = 0; i < STK_N; i++) {
        TaskHandle_t h = xTaskGetHandle(STK_NAME[i]);
        if (h) {
            const uint32_t w = uxTaskGetStackHighWaterMark(h);
            if (!s_stk_min[i] || w < s_stk_min[i]) {
                s_stk_min[i] = w;
            }
        }
    }
}
/* la tabella si stampa subito e in ordine: chi legge la console si ferma su "pilota: fine" */
#define REPORT_LOG(fmt, ...) printf("I (%lu) %s: " fmt "\n", (unsigned long) (esp_timer_get_time() / 1000), TAG, ##__VA_ARGS__)
static void autopilot_report(void)
{
    REPORT_LOG("pilota: risultati per scena");
    REPORT_LOG("pilota: %-26s %6s %6s %8s %8s %8s %6s %6s", "scena", "frame", "ridis.", "medio", "max",
             "render", ">16.7", "persi");
    for (int k = 0; k < autopilot_scene_count(); k++) {
        const int n = s_scene[k].presented;
        REPORT_LOG("pilota: %-26s %6d %6d %5.2f ms %5.2f ms %5.2f ms %6d %6d", autopilot_scene_name(k),
                 s_scene[k].frames, n, n ? s_scene[k].sum_ms / n : 0, s_scene[k].max_ms,
                 n ? s_scene[k].render_ms / n : 0, s_scene[k].late, s_scene[k].dropped);
    }
    for (size_t i = 0; i < STK_N; i++) {
        if (s_stk_min[i]) {
            REPORT_LOG("pilota: pila %-14s mai usati %5lu byte", STK_NAME[i], (unsigned long) s_stk_min[i]);
        }
    }
    REPORT_LOG("pilota: fine");
}
#endif

static void tick_cb(void *arg)
{
    xSemaphoreGive(s_tick);
}

/* Frame scritto ma con la DMA forse ancora in corso: i conti si chiudono dopo */
static struct {
    bool pending;
    gfx_stats_t st;
    int64_t t0, tp, tq;
    float scene_us;
    int sc;
} P;

/* Contatori del secondo corrente (letti e azzerati dalla stampa al secondo) */
static struct {
    int presented, late;
    double frame_sum, frame_max, render_sum;
    int64_t ph_scene, ph_present, ph_tail, ph_wait;
    float scene_hist[32];
    int scene_i;
    float scene_est;
} F = { .scene_est = 2000 };

static void finish_pending(void)
{
    if (!P.pending) {
        return;
    }
    P.pending = false;
    const int64_t t_done = lcd_idle_time();
    const gfx_stats_t *st = &P.st;
#ifdef NUCLEO_DIRTY_LOG
    {
        static int nlog;
        const int64_t now = esp_timer_get_time();
        if (s_wlog.on && now > 3000000 && now < 40000000 && nlog < 3000) {
            nlog++;
            /* istante sicuro, primo pixel, fine; linea stimata, finestra (A, B), lettura */
            UI_LOG("scrittura: %lld safe, +%lld primo, +%lld fine | righe %d-%d x %d-%d | s %.1f A %.1f B %.1f | "
                   "lettura %d err %.1f",
                   (long long) s_wlog.t_safe, (long long) (st->t_first_push - s_wlog.t_safe),
                   (long long) (t_done - s_wlog.t_safe), s_wlog.y0, s_wlog.y1, s_wlog.x0, s_wlog.x1, s_wlog.d.s,
                   s_wlog.d.a, s_wlog.d.b, s_wlog.d.rd_line, s_wlog.d.rd_err);
        }
        s_wlog.on = false;
    }
#endif
    if (vsync_ok()) {
        vsync_write_done(st->dirty.x0, st->dirty.y0, st->dirty.x1, st->dirty.y1, st->t_first_push, t_done);
        /* stima della scena = massimo degli ultimi 32 frame */
        F.scene_hist[F.scene_i++ & 31] = P.scene_us;
        F.scene_est = 0;
        for (int k = 0; k < 32; k++) {
            F.scene_est = fmaxf(F.scene_est, F.scene_hist[k]);
        }
    }
    F.ph_scene += P.tp - P.t0;
    F.ph_present += P.tq - P.tp;
    F.ph_tail += t_done - P.tq;
    F.ph_wait += st->wait_us;
    const double ms = (t_done - P.t0) / 1000.0;
    F.presented++;
    F.frame_sum += ms;
    F.render_sum += st->render_us / 1000.0;
    F.frame_max = ms > F.frame_max ? ms : F.frame_max;
    F.late += ms > 16.67;
#ifdef NUCLEO_AUTOPILOT
    const int sc = P.sc;
    if (sc >= 0) {
        s_scene[sc].presented++;
        s_scene[sc].sum_ms += ms;
        s_scene[sc].render_ms += st->render_us / 1000.0;
        s_scene[sc].max_ms = ms > s_scene[sc].max_ms ? ms : s_scene[sc].max_ms;
        s_scene[sc].late += ms > 16.67;
        if (ms > 16.67 && s_scene[sc].late <= 6) {
            const vsync_diag_t *vd = vsync_diag();
            UI_LOG("pilota: lento  %-24s frame %3d  %5.2f ms = scena %5.2f + disegno %5.2f + coda %5.2f  cmd %d"
                   " | righe %d-%d linea %.0f A %.0f B %.0f attesa %.2f ms | striscia %lu us",
                   autopilot_scene_name(sc), s_scene[sc].frames, ms, (P.tp - P.t0) / 1000.0, (P.tq - P.tp) / 1000.0,
                   (t_done - P.tq) / 1000.0, (int) st->cmds, st->dirty.y0, st->dirty.y1, vd->s, vd->a, vd->b,
                   vd->wait_us / 1000.0, (unsigned long) st->lat_render_us);
        }
    }
#endif
}

#ifdef NUCLEO_AUTOPILOT
/*
 * Velocita' della memoria, misurata sul chip: QEMU non modella cache, PSRAM e flash (li' una lettura
 * costa come un'istruzione), quindi questi numeri contano solo sulla scheda vera e servono a
 * confrontare il benchmark dell'emulatore con quello reale.
 */
extern const uint16_t photo_px[];
static double copy_mbs(void *dst, const void *src, size_t n, int reps)
{
    const int64_t t0 = esp_timer_get_time();
    for (int r = 0; r < reps; r++) {
        memcpy(dst, src, n);
    }
    const int64_t us = esp_timer_get_time() - t0;
    return us > 0 ? (double) n * reps / us : 0;     /* byte/us = MB/s */
}

static void memory_benchmark(void)
{
    const size_t big = 256 * 1024, small = 32 * 1024;
    uint8_t *ps_a = heap_caps_malloc(big, MALLOC_CAP_SPIRAM), *ps_b = heap_caps_malloc(big, MALLOC_CAP_SPIRAM);
    /* 8BIT: sull'ESP32 il solo INTERNAL puo' dare IRAM, che si legge solo a parole da 32 bit */
    uint8_t *in_a = heap_caps_malloc(small, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            *in_b = heap_caps_malloc(small, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (in_a && in_b && (!ps_a || !ps_b)) {
        /* senza PSRAM: solo RAM interna e flash */
        memset(in_a, 3, small);
        const double i2i = copy_mbs(in_b, in_a, small, 16);
        const int64_t t2 = esp_timer_get_time();
        for (size_t o = 0; o + small <= LCD_W * LCD_H * 2; o += small) {
            memcpy(in_b, (const uint8_t *) photo_px + o, small);
        }
        const double f2i = (double) (LCD_W * LCD_H * 2 / small * small) / (esp_timer_get_time() - t2);
        UI_LOG("memoria: interna->interna %.0f MB/s | flash->interna %.0f (MB/s) | niente PSRAM | heap interno libero %u KB",
               i2i, f2i, (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    } else if (!ps_a || !ps_b || !in_a || !in_b) {
        UI_LOG("memoria: niente buffer per la prova");
    } else {
        memset(ps_a, 1, big);
        memset(ps_b, 2, big);
        memset(in_a, 3, small);
        /* blocchi da 32 KB presi da 256 KB: piu' grandi della cache dati, come i fotogrammi */
        double p2i = 0, i2p = 0;
        const int64_t t0 = esp_timer_get_time();
        for (size_t o = 0; o < big; o += small) {
            memcpy(in_b, ps_a + o, small);
        }
        p2i = (double) big / (esp_timer_get_time() - t0);
        const int64_t t1 = esp_timer_get_time();
        for (size_t o = 0; o < big; o += small) {
            memcpy(ps_b + o, in_a, small);
        }
        i2p = (double) big / (esp_timer_get_time() - t1);
        const double p2p = copy_mbs(ps_b, ps_a, big, 2);
        const double i2i = copy_mbs(in_b, in_a, small, 16);
        /* flash: la foto di Water (110 KB in rodata), la prima volta fuori dalla cache */
        const int64_t t2 = esp_timer_get_time();
        for (size_t o = 0; o + small <= LCD_W * LCD_H * 2; o += small) {
            memcpy(in_b, (const uint8_t *) photo_px + o, small);
        }
        const double f2i = (double) (LCD_W * LCD_H * 2 / small * small) / (esp_timer_get_time() - t2);
        UI_LOG("memoria: interna->interna %.0f MB/s | PSRAM->interna %.0f | interna->PSRAM %.0f | PSRAM->PSRAM %.0f | "
               "flash->interna %.0f (MB/s, veri solo sulla scheda)",
               i2i, p2i, i2p, p2p, f2i);
    }
    heap_caps_free(ps_a);
    heap_caps_free(ps_b);
    heap_caps_free(in_a);
    heap_caps_free(in_b);
}
#endif

#ifdef NUCLEO_AUTOPILOT
/* sorvegliante del benchmark: se la UI non chiude frame per 2 s, i backtrace di tutti i task (una volta) */
#include "esp_debug_helpers.h"
static volatile uint32_t s_ui_beat;
static void hang_watch(void *arg)
{
    (void) arg;
    stack_sample();
    static uint32_t last, still;
    static bool told;
    const uint32_t b = s_ui_beat;
    still = (b == last) ? still + 1 : 0;
    last = b;
    if (still >= 2 && !told) {
        told = true;
        ESP_LOGE(TAG, "UI ferma da 2 s: backtrace di tutti i task");
        esp_backtrace_print_all_tasks(20);
    }
}
#endif

static void ui_task(void *arg)
{
#ifdef NUCLEO_AUTOPILOT
    {
        const esp_timer_create_args_t a = { .callback = hang_watch, .dispatch_method = ESP_TIMER_TASK, .name = "hang" };
        esp_timer_handle_t t;
        if (esp_timer_create(&a, &t) == ESP_OK) {
            esp_timer_start_periodic(t, 1000000);
        }
    }
#endif
    gfx_init();
#ifdef NUCLEO_AUTOPILOT
    memory_benchmark();
#endif
    ui_init();

    int64_t t_prev = esp_timer_get_time(), t_stats = t_prev;
    bool full_next = false;
    int frames = 0, dropped = 0;
    uint64_t bytes0 = lcd_bytes_sent();
    uint64_t ui_cycles = 0, diff_cycles = 0;
    perf_t perf = { 0 };
    int64_t ts_prev = 0;
    if (vsync_ok()) {
        gfx_set_write_hook(write_hook);
    }

    for (;;) {
#if defined(NUCLEO_LCD_SDTEST)
        extern volatile bool g_lcd_hold;
        if (g_lcd_hold) {
            vTaskDelay(pdMS_TO_TICKS(20));      /* la prova dei disturbi ha il pannello */
            continue;
        }
#endif
        int lost = 0;
        if (vsync_ok()) {
            /* Frame agganciato al refresh: si parte quando serve per scrivere davanti al fascio */
            /* sveglia con anticipo: un frame pronto prima aspetta il momento giusto senza danni,
             * uno pronto tardi salterebbe un refresh (salti improvvisi di costo, es. un'app che compare) */
            /* almeno 3 ms: quando compare qualcosa sopra un video la prima coppia di strisce costa di
             * colpo il doppio, e un frame a schermo intero partito tardi aspetta 5 ms la finestra sicura */
            const int64_t ts = vsync_frame_start(fmaxf(F.scene_est * 1.5f + 800, 3000));
            const int64_t wait = ts - esp_timer_get_time();
            if (wait > 30) {
                vsync_sleep_us(wait);
            }
            if (ts_prev) {
                lost = (int) lroundf((ts - ts_prev) / vsync_period_us()) - 1;
                lost = lost < 0 ? 0 : lost;
            }
            ts_prev = ts;
        } else {
            xSemaphoreTake(s_tick, portMAX_DELAY);
            /* Battiti accumulati = frame persi */
            while (xSemaphoreTake(s_tick, 0) == pdTRUE) {
                lost++;
            }
        }
        dropped += lost;
        const int64_t t0 = esp_timer_get_time();
#if defined(NUCLEO_WIFI_CYCLE)
        static int64_t t0_prev;
        if (t0_prev && t0 - t0_prev > 40000) {
            ESP_LOGW(TAG, "buco fra due frame: %lld ms (alle %lld ms)", (long long) (t0 - t0_prev) / 1000,
                     (long long) t0_prev / 1000);
        }
        t0_prev = t0;
#endif
        /* orologio delle animazioni: l'istante a fase fissa del refresh, passi tutti uguali */
        const int64_t t_anim = vsync_ok() ? vsync_frame_time() : t0;
        const float dt = fminf(fmaxf((t_anim - t_prev) / 1e6f, 1.0f / 240), 1.0f / 20);
        t_prev = t_anim;

        /* Coda main: lavoro mandato da altri task alla UI, solo nel tempo che avanza */
        rl_main_drain(t0 + 1500);

        touch_state_t touch;
#ifdef NUCLEO_AUTOPILOT
        static touch_state_t ap_touch;
        static int ap_scene = -1;
        static bool ap_reported;
        const bool ap = autopilot_touch(t_anim / 1e6f, &ap_touch);
        const int sc = autopilot_scene();
        if (sc != ap_scene && sc >= 0) {
            UI_LOG("pilota: scena %s", autopilot_scene_name(sc));
            ap_scene = sc;
        }
        if (ap) {
            touch = ap_touch;
        } else {
            board_touch(&touch, t_anim);
            if (!ap_reported) {
                ap_reported = true;
                autopilot_report();
            }
        }
        if (ap && sc >= 0) {
            s_scene[sc].frames++;
            s_scene[sc].dropped += lost;
        }
#else
        board_touch(&touch, t_anim);
#endif
        const uint32_t cu = esp_cpu_get_cycle_count();
#ifdef NUCLEO_AUTOPILOT
        s_ui_beat++;
#endif
        ui_frame(t_anim / 1e6f, dt, &touch);
        ui_cycles += esp_cpu_get_cycle_count() - cu;

        gfx_stats_t st;
        if (!vsync_ok() && P.pending) {
            /* senza sincronizzazione il conto del frame prima si chiude qui: la scena di questo
               si e' costruita mentre le sue ultime strisce erano ancora sul bus */
            lcd_wait_idle();
            finish_pending();
        }
        const int64_t tp = esp_timer_get_time();
        gfx_present(full_next, &st);
        full_next = false;
#if NUCLEO_BOARD_ILI9341
        if (s_wake_show && (st.presented || esp_timer_get_time() - s_wake_t > 300000)) {
            /* il fotogramma intero e' nel pannello: ora display acceso, poi la luce, poi la misura della
               scansione (la frequenza del pannello dipende dalla luce) */
            lcd_wait_idle();
            finish_pending();
            lcd_display_on();
            ui_standby_light();
            vTaskDelay(pdMS_TO_TICKS(40));
            vsync_resync();
            s_wake_show = false;
        }
#endif
        const int64_t tq = esp_timer_get_time();
        diff_cycles += st.diff_cycles;
        frames++;
#ifdef NUCLEO_DIRTY_LOG
        {
            static int nlog;
            if (st.presented && esp_timer_get_time() > 20000000 && nlog < 40) {
                nlog++;
                UI_LOG("sporco: %d,%d - %d,%d cmd %d", st.dirty.x0, st.dirty.y0, st.dirty.x1, st.dirty.y1, (int) st.cmds);
            }
        }
#endif
        if (st.presented) {
            /* il conto si chiude quando la sua DMA e' finita (al prossimo frame, o qui sotto) */
            P.pending = true;
            P.st = st;
            P.t0 = t0;
            P.tp = tp;
            P.tq = tq;
            P.scene_us = (float) (s_t_hook - t0);
#ifdef NUCLEO_AUTOPILOT
            P.sc = (ap && sc >= 0) ? sc : -1;
#endif
        } else if (!lcd_busy()) {
            finish_pending();
            /* frame senza scrittura e bus libero: la linea letta corregge la fase */
            vsync_correct();
        }

        const int64_t now = esp_timer_get_time();
        if (now - t_stats >= 1000000) {
            const double secs = (now - t_stats) / 1e6;
            const uint64_t bytes = lcd_bytes_sent();
            perf.fps = frames / secs;
            perf.frame_ms = F.presented ? F.frame_sum / F.presented : 0;
            perf.frame_max_ms = F.frame_max;
            perf.render_ms = F.presented ? F.render_sum / F.presented : 0;
            /* byte * 8 bit a 80 MHz sul tempo trascorso */
            perf.spi_pct = (bytes - bytes0) * 8.0 / LCD_SPI_HZ / secs * 100.0;
            perf.dropped = dropped;
            perf.cmds = st.cmds;
            ui_set_perf(&perf);
            UI_LOG("fps %.1f | ridisegnati %d | frame %.2f ms (max %.2f) | render %.2f ms | spi %.0f%% | persi %d | oltre 16.7ms %d | cmd %d"
                   " | RAM libera %u KB (blocco %u)",
                     perf.fps, F.presented, perf.frame_ms, F.frame_max, perf.render_ms, perf.spi_pct, dropped, F.late,
                     (int) st.cmds, (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
            /* Profilo in migliaia di cicli per frame */
            const double nf = frames ? frames : 1;
            UI_LOG("kcicli/frame: ui %.0f diff %.0f | rect %.0f dot %.0f text %.0f dottext %.0f icon %.0f",
                     ui_cycles / nf / 1000, diff_cycles / nf / 1000, g_prof_cycles[1] / nf / 1000,
                     g_prof_cycles[2] / nf / 1000, g_prof_cycles[3] / nf / 1000, g_prof_cycles[4] / nf / 1000,
                     g_prof_cycles[5] / nf / 1000);
            if (F.presented) {
                UI_LOG("fasi ms: scena %.2f | presentazione %.2f (di cui attesa bus %.2f) | coda DMA %.2f",
                         F.ph_scene / 1000.0 / F.presented, F.ph_present / 1000.0 / F.presented,
                         F.ph_wait / 1000.0 / F.presented, F.ph_tail / 1000.0 / F.presented);
            }
            if (vsync_ok()) {
                float ve, vw, vp;
                int vn;
                vsync_stats(&ve, &vn, &vw, &vp);
                UI_LOG("scansione: errore di fase %.1f linee | %d attese (%.1f ms) | periodo %.1f us", ve, vn, vw, vp);
            }
            uint32_t ntr;
            int64_t busy, gap;
            lcd_bus_stats(&ntr, &busy, &gap);
            if (ntr) {
                UI_LOG("bus: %lu strisce, %.3f ms ciascuna, buco medio %.3f ms", (unsigned long) ntr,
                         busy / 1000.0 / ntr, gap / 1000.0 / ntr);
            }
            F.ph_scene = F.ph_present = F.ph_tail = F.ph_wait = 0;
            memset(g_prof_cycles, 0, sizeof(g_prof_cycles));
            ui_cycles = diff_cycles = 0;
            frames = dropped = 0;
            F.presented = F.late = 0;
            F.frame_sum = F.frame_max = F.render_sum = 0;
            bytes0 = bytes;
            t_stats = now;
        }
#if NUCLEO_BOARD_ILI9341
        if (ui_standby_ready()) {
            standby_run();
            full_next = true;               /* il pannello si e' riacceso: tutto da capo */
            ts_prev = 0;
            t_stats = esp_timer_get_time();
            frames = dropped = 0;
            F.presented = F.late = 0;
        }
#endif
    }
}

#if NUCLEO_BOARD_ILI9341
/*
 * Standby: dopo qualche secondo sulla schermata di blocco (o con BOOT) la luce si e' gia' spenta
 * (ui.c). Qui il pannello va in sleep, il touch si ferma e l'ESP32 entra in light sleep: RAM e stato
 * restano, la CPU e i clock si fermano. Svegliano il tocco (PENIRQ dell'XPT2046 su GPIO32) e BOOT;
 * un timer ogni secondo guarda comunque il touch, nel caso T_IRQ non fosse collegato. Con la musica
 * che suona o una sessione SSH aperta la CPU resta sveglia: si spengono solo pannello e luce.
 */
static void standby_run(void)
{
    lcd_wait_idle();
    finish_pending();
    lcd_set_backlight(0);
    for (int i = 0; i < 100 && board_boot_pressed(); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));      /* BOOT ancora premuto: sveglierebbe subito */
    }
    lcd_sleep(true);
#if CONFIG_NUCLEO_LIGHT_SLEEP
    bool deep = !audio_running();
#else
    bool deep = false;                      /* emulatore: niente light sleep (vedi Kconfig) */
#endif
#if NUCLEO_NET
    deep = deep && !terminal_busy();
#endif
    if (deep) {
        k_freeze(true);                     /* la radio non parte e non si ferma mentre si dorme */
        storage_hold(true);                 /* e la microSD non lavora: niente controlli della scheda */
        swap_hold(true);                    /* ne' parcheggi (stesso ordine del task della scheda) */
    }
    ESP_LOGI(TAG, "standby: schermo spento%s", deep ? ", light sleep" : ", CPU sveglia");
    if (deep) {
        board_touch_pause(true);
    }
#if NUCLEO_NET
    if (deep) {
        wifi_standby(true);
    }
#endif
    const int64_t t_in = esp_timer_get_time();
    int64_t slept = 0;
    int wakes = 0;
    const char *why = "tocco";
    board_standby_arm(true);
    esp_sleep_enable_timer_wakeup(1000000);
    for (;;) {
        if (deep) {
            esp_rom_output_tx_wait_idle(CONFIG_ESP_CONSOLE_UART_NUM);
            const int64_t a = esp_timer_get_time();
            esp_light_sleep_start();
            slept += esp_timer_get_time() - a;
            wakes++;
            if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO) {
                why = board_boot_pressed() ? "BOOT" : "tocco (T_IRQ)";
                break;
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(40));      /* CPU sveglia: il task del touch continua a leggere */
        }
        /* riserva: il touch letto per un attimo (nel light sleep il suo task e' fermo) */
        if (deep) {
            board_touch_pause(false);
            vTaskDelay(pdMS_TO_TICKS(30));
        }
        touch_state_t ts;
        board_touch(&ts, esp_timer_get_time());
        if (deep) {
            board_touch_pause(true);
        }
        if (ts.down || board_boot_pressed()) {
            why = ts.down ? "tocco (lettura)" : "BOOT";
            break;
        }
#ifdef NUCLEO_STANDBY_TEST
        if (esp_timer_get_time() - t_in > 6000000) {
            why = "prova";
            break;
        }
#endif
    }
    board_standby_arm(false);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (deep) {
        board_touch_pause(false);
    }
#if NUCLEO_NET
    if (deep) {
        wifi_standby(false);
    }
#endif
    if (deep) {
        swap_hold(false);
        storage_hold(false);
        k_freeze(false);
    }
    lcd_sleep(false);                       /* fuori dallo sleep, display ancora spento */
    ui_standby_wake();
    /* il display e la luce si accendono dopo il primo fotogramma intero (wake_show, nel giro principale) */
    s_wake_show = true;
    s_wake_t = esp_timer_get_time();
    const double secs = (esp_timer_get_time() - t_in) / 1e6;
    ESP_LOGI(TAG, "standby: sveglia (%s) dopo %.1f s, %.0f%% in light sleep, %d risvegli", why, secs,
             secs > 0 ? slept / 1e4 / secs : 0, wakes);
}
#endif

/* RAM interna libera dopo ogni passo dell'avvio: senza PSRAM e' la risorsa che finisce prima */
static void heap_step(const char *what)
{
#if !NUCLEO_FULL
    ESP_LOGI(TAG, "RAM dopo %s: libera %u KB, blocco massimo %u KB", what,
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
             (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
#else
    (void) what;
#endif
}

#if NUCLEO_BOARD_ILI9341
/*
 * ESP32 (ILI9341 e microSD sul driver SPI di ESP-IDF): ogni bus ha l'interrupt sul core 1 e
 * va usato solo da li'. Il blocco del bus passa il turno fra l'ISR e un task che fa transazioni
 * sincrone; se il task gira sull'altro core puo' rilasciare il bus mentre l'ISR sta ancora
 * uscendo, e l'ISR legge un dispositivo azzerato (LoadProhibited in spi_bus_lock_bg_exit).
 * La UI imposta la finestra con transazioni sincrone a ogni striscia: anche l'avvio del
 * display e la calibrazione della scansione girano quindi sul core 1.
 */
typedef struct {
    void (*fn)(void);
    bool (*fn_b)(void);
    bool ret;
    SemaphoreHandle_t done;
} core1_job_t;

static void core1_task(void *arg)
{
    core1_job_t *j = arg;
    if (j->fn) {
        j->fn();
    } else {
        j->ret = j->fn_b();
    }
    xSemaphoreGive(j->done);
    vTaskDelete(NULL);
}

static bool on_core1(void (*fn)(void), bool (*fn_b)(void))
{
    core1_job_t j = { .fn = fn, .fn_b = fn_b, .done = xSemaphoreCreateBinary() };
    xTaskCreatePinnedToCore(core1_task, "init-c1", 6144, &j, uxTaskPriorityGet(NULL), NULL, 1);
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    return j.ret;
}
#endif

#if NUCLEO_WIFI_PROBE
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
/* Prova: quanta RAM interna chiede il Wi-Fi (stazione, una scansione), sopra Nucleo che gira */
static void wifi_probe(void)
{
    heap_step("prima del Wi-Fi");
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    heap_step("netif");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t e = esp_wifi_init(&cfg);
    ESP_LOGI(TAG, "esp_wifi_init: %s", esp_err_to_name(e));
    heap_step("esp_wifi_init");
    esp_wifi_set_mode(WIFI_MODE_STA);
    e = esp_wifi_start();
    ESP_LOGI(TAG, "esp_wifi_start: %s", esp_err_to_name(e));
    heap_step("esp_wifi_start");
    e = esp_wifi_scan_start(NULL, true);
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    wifi_ap_record_t rec[6];
    uint16_t m = 6;
    esp_wifi_scan_get_ap_records(&m, rec);
    ESP_LOGI(TAG, "scansione: %s, %u reti", esp_err_to_name(e), n);
    for (int i = 0; i < m; i++) {
        ESP_LOGI(TAG, "  rete %d: %d dBm, canale %d", i + 1, rec[i].rssi, rec[i].primary);   /* niente nomi */
    }
    heap_step("scansione");
    ESP_LOGI(TAG, "RAM minima dall'avvio: %u KB",
             (unsigned) (heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
}
#endif

void app_main(void)
{
    ESP_LOGI(TAG, "Nucleo 0.1");
    heap_step("l'avvio");
    rl_init();
    k_init();                       /* servizi a richiesta (kernel.h) */
#if NUCLEO_NET
    wifi_init();                    /* profilo Rete: il Wi-Fi si accende quando serve */
#if defined(NUCLEO_BENCH_WIFI) || defined(NUCLEO_STANDBY_TEST) || defined(NUCLEO_WIFI_SET)
    wifi_use(true);                 /* benchmark del profilo Rete: con la radio collegata */
#endif
#endif
    heap_step("runloop");
#if NUCLEO_BOARD_ILI9341
    on_core1(lcd_init, NULL);       /* il display e' del core 1, come la UI (vedi on_core1) */
#else
    /* Driver video e touch dal core 0: i loro interrupt restano qui */
    lcd_init();
#endif
    heap_step("display");
    board_init();
    clock_init();                   /* ora di sistema e fuso (clock.h), dopo l'NVS */
    heap_step("touch");
    audio_init();
    heap_step("audio");

    s_tick = xSemaphoreCreateCounting(16, 0);
    const esp_timer_create_args_t targs = {
        .callback = tick_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "frame",
    };
#ifdef NUCLEO_NO_VSYNC
    if (false) {
#elif NUCLEO_BOARD_ILI9341
    if (on_core1(NULL, vsync_init)) {
#else
    if (vsync_init()) {
#endif
        /* frame agganciati alla scansione: li sveglia vsync_sleep_us (GPTimer sul core 1) */
    } else {
        esp_timer_handle_t timer;
        ESP_ERROR_CHECK(esp_timer_create(&targs, &timer));
        ESP_ERROR_CHECK(esp_timer_start_periodic(timer, FRAME_US));
    }

    /* il task della UI e' il "main thread": core 1 tutto per lui, priorita' massima */
    xTaskCreatePinnedToCore(ui_task, "ui", 8192, NULL, RL_PRIO_MAIN, NULL, 1);
    /* scheda, libreria e decoder in background, dopo la misura della scansione: la
     * calibrazione legge il pannello a raffica e non deve dividere il tempo con altro */
    nk_init();                      /* Nucleo SDK: processi, app .par, notifiche della scheda */
    media_init();
    heap_step("media");
    vTaskDelay(pdMS_TO_TICKS(3000));
    heap_step("3 s");
#if defined(NUCLEO_LCD_SDTEST)
    extern void lcd_sd_test_start(void);
    lcd_sd_test_start();
#endif
#if defined(NUCLEO_SDK_TEST)
    extern void sdk_test_start(void);
    sdk_test_start();               /* prova dell'SDK: le app .par si aprono da sole (sdktest.c) */
#endif
#if defined(NUCLEO_SWAP_TEST)
    /* dopo il picco dell'avvio (le app preparano il lavoro pesante: per un attimo restano 6 KB liberi) */
#if NUCLEO_NET
    wifi_use(true);                 /* in Rete: lo swap con la radio accesa */
#endif
    swap_selftest_start();          /* prova dello swap sulla microSD (swap.h) */
#endif
#if NUCLEO_NET
    /* la copertina di Spotify vuole 32 KB contigui di IRAM (spotify_lite.c) */
    ESP_LOGI(TAG, "IRAM libera: blocco massimo %u byte",
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT));
#endif
#if NUCLEO_WARM_TEST
    /* prova: un riavvio caldo, una volta sola (dopo, lcd_warm() e' vero e non si ripete) */
    if (!lcd_warm()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        ESP_LOGI(TAG, "prova: riavvio caldo adesso (t = %lld ms)", (long long) (esp_timer_get_time() / 1000));
        lcd_warm_handover();
        esp_restart();
    }
#endif
#if NUCLEO_WIFI_PROBE
    wifi_probe();
#endif
#if defined(NUCLEO_WIFI_CYCLE) && NUCLEO_NET
    wifi_selftest();
    /* prova: la radio si accende e si spegne a cicli, i frame persi si leggono nel log */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(4000));
        ESP_LOGI(TAG, "prova: Wi-Fi acceso (t = %lld ms)", (long long) (esp_timer_get_time() / 1000));
        wifi_use(true);
        vTaskDelay(pdMS_TO_TICKS(6000));
        ESP_LOGI(TAG, "prova: Wi-Fi rilasciato");
        wifi_use(false);
    }
#endif
}
