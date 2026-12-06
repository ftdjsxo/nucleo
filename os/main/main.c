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
#include "audio.h"
#include "media.h"

/* Log dal task della UI: formattato qui, scritto sulla console dalla coda background */
#define UI_LOG(fmt, ...) rl_log("I (%lu) %s: " fmt, (unsigned long) (esp_timer_get_time() / 1000), TAG, ##__VA_ARGS__)

#define FRAME_US    16667

static const char *TAG = "nucleo";
static SemaphoreHandle_t s_tick;
static esp_timer_handle_t s_once;
static int64_t s_t_hook;

static void finish_pending(void);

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

static void autopilot_report(void)
{
    UI_LOG("pilota: risultati per scena");
    UI_LOG("pilota: %-26s %6s %6s %8s %8s %8s %6s %6s", "scena", "frame", "ridis.", "medio", "max",
             "render", ">16.7", "persi");
    for (int k = 0; k < autopilot_scene_count(); k++) {
        const int n = s_scene[k].presented;
        UI_LOG("pilota: %-26s %6d %6d %5.2f ms %5.2f ms %5.2f ms %6d %6d", autopilot_scene_name(k),
                 s_scene[k].frames, n, n ? s_scene[k].sum_ms / n : 0, s_scene[k].max_ms,
                 n ? s_scene[k].render_ms / n : 0, s_scene[k].late, s_scene[k].dropped);
    }
    UI_LOG("pilota: fine");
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
    uint8_t *in_a = heap_caps_malloc(small, MALLOC_CAP_INTERNAL), *in_b = heap_caps_malloc(small, MALLOC_CAP_INTERNAL);
    if (!ps_a || !ps_b || !in_a || !in_b) {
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
        for (size_t o = 0; o + small <= 172 * 320 * 2; o += small) {
            memcpy(in_b, (const uint8_t *) photo_px + o, small);
        }
        const double f2i = (double) (172 * 320 * 2 / small * small) / (esp_timer_get_time() - t2);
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

static void ui_task(void *arg)
{
    gfx_init();
#ifdef NUCLEO_AUTOPILOT
    memory_benchmark();
#endif
    ui_init();

    int64_t t_prev = esp_timer_get_time(), t_stats = t_prev;
    int frames = 0, dropped = 0;
    uint64_t bytes0 = lcd_bytes_sent();
    uint64_t ui_cycles = 0, diff_cycles = 0;
    perf_t perf = { 0 };
    int64_t ts_prev = 0;
    if (vsync_ok()) {
        gfx_set_write_hook(write_hook);
    }

    for (;;) {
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
                esp_timer_start_once(s_once, wait);
                xSemaphoreTake(s_tick, portMAX_DELAY);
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
        ui_frame(t_anim / 1e6f, dt, &touch);
        ui_cycles += esp_cpu_get_cycle_count() - cu;

        gfx_stats_t st;
        const int64_t tp = esp_timer_get_time();
        gfx_present(false, &st);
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
            if (!vsync_ok()) {
                /* senza sincronizzazione nessun frame successivo chiude il conto: si chiude qui */
                lcd_wait_idle();
                finish_pending();
            }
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
            UI_LOG("fps %.1f | ridisegnati %d | frame %.2f ms (max %.2f) | render %.2f ms | spi %.0f%% | persi %d | oltre 16.7ms %d | cmd %d",
                     perf.fps, F.presented, perf.frame_ms, F.frame_max, perf.render_ms, perf.spi_pct, dropped, F.late,
                     (int) st.cmds);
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
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Nucleo 0.1");
    rl_init();
    /* Driver video e touch dal core 0: i loro interrupt restano qui */
    lcd_init();
    board_init();
    audio_init();

    s_tick = xSemaphoreCreateCounting(16, 0);
    const esp_timer_create_args_t targs = {
        .callback = tick_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "frame",
    };
#ifdef NUCLEO_NO_VSYNC
    if (false) {
#else
    if (vsync_init()) {
#endif
        ESP_ERROR_CHECK(esp_timer_create(&targs, &s_once));
    } else {
        esp_timer_handle_t timer;
        ESP_ERROR_CHECK(esp_timer_create(&targs, &timer));
        ESP_ERROR_CHECK(esp_timer_start_periodic(timer, FRAME_US));
    }

    /* il task della UI e' il "main thread": core 1 tutto per lui, priorita' massima */
    xTaskCreatePinnedToCore(ui_task, "ui", 8192, NULL, RL_PRIO_MAIN, NULL, 1);
    /* scheda, libreria e decoder in background, dopo la misura della scansione: la
     * calibrazione legge il pannello a raffica e non deve dividere il tempo con altro */
    media_init();
}
