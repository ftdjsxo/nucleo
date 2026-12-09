/*
 * Nucleo - sincronizzazione con la scansione del pannello senza il pin TE
 *
 * Il pin TE del JD9853 non arriva all'ESP32-S3, ma il controller dice a che
 * linea e' arrivato (45h, lcd_read_scanline). All'avvio si misurano linee per
 * refresh e periodo; poi la posizione si ricava dall'orologio e a ogni frame
 * una lettura corregge la fase.
 *
 * Regola contro lo strappo: in ogni refresh la zona aggiornata deve apparire
 * tutta nuova o tutta vecchia. Scrivendo le righe [y0, y1) dall'alto, con w us
 * per riga e L us prima della prima riga, mentre la scansione e' alla riga s
 * (v us per linea, N linee per refresh), va bene se:
 *  - si arriva prima della scansione su ogni riga (davanti al fascio):
 *      s <= A = min(y0 - (L + w) / v,  y1 - 1 - (L + (y1 - y0) w) / v)
 *  - oppure si scrive ogni riga dopo il passaggio della scansione e prima del
 *    successivo (dietro al fascio):  B <= s <= A + N, con
 *      B = max(y0 - L / v,  y1 - 1 - (L + (y1 - 1 - y0) w) / v)
 *    dove qui w e L sono i valori piu' bassi possibili (la scrittura non deve
 *    raggiungere la scansione), mentre in A sono quelli piu' alti.
 * Fuori da questi casi, cioe' con s nella finestra (A, B) modulo N, si aspetta.
 */
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "driver/gptimer.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "lcd.h"
#include "vsync.h"

static const char *TAG = "vsync";

static struct {
    bool ok;
    int total;              /* linee per refresh (VSYNC + VBP + righe + VFP) */
    int act0;               /* prima linea attiva (stimata: il blanking diviso a meta') */
    double line_us;         /* durata di una linea */
    double t0;              /* istante (us) in cui la scansione era alla linea 0 */
    float w_row;            /* scrittura: us per riga a tutta larghezza (rendering + bus) */
    float lat_us;           /* dall'inizio della scrittura al primo pixel sul bus (media) */
    float lat_hi;           /* la stessa latenza, massimo recente che cala piano: la coda conta */
    int64_t t_write;        /* inizio dell'ultima scrittura */
    double last_target;     /* istante dell'ultimo inizio di scrittura previsto */
    double line_cal;        /* durata della linea misurata dalla calibrazione */
    double guard;           /* linee di margine sui due lati della finestra vietata */
    int bad_run;
    vsync_diag_t diag;
    double err_sum;
    int err_n, waits;
    double wait_us;
} V;

void vsync_stats(float *err_lines, int *waits, float *wait_ms, float *period_us)
{
    *err_lines = V.err_n ? (float) (V.err_sum / V.err_n) : 0;
    *waits = V.waits;
    *wait_ms = (float) (V.wait_us / 1000.0);
    *period_us = (float) (V.line_us * V.total);
    V.err_sum = V.wait_us = 0;
    V.err_n = V.waits = 0;
}

const vsync_diag_t *vsync_diag(void)
{
    return &V.diag;
}

bool vsync_ok(void)
{
    return V.ok;
}

float vsync_period_us(void)
{
    return V.ok ? (float) (V.line_us * V.total) : 16667.0f;
}

/* Linea (con frazione) all'istante t, nel giro corrente: 0..total */
static double line_at(int64_t t)
{
    double l = fmod((t - V.t0) / V.line_us, V.total);
    return l < 0 ? l + V.total : l;
}

/*
 * Attesa fino a `until`: un timer sveglia il task, gli ultimi 200 us in ciclo per la precisione.
 * Il core resta libero per gli altri task (e nell'emulatore per l'altro core).
 * Il timer e' un GPTimer con l'interrupt sul core 1, quello della UI: non esp_timer, il cui task
 * sta sul core 0 sotto il Wi-Fi (priorita' 23), che accendendosi lo tiene fermo 50-80 ms e la UI
 * saltava qualche frame.
 */
static gptimer_handle_t s_gt;
static SemaphoreHandle_t s_wake_sem;

static bool gt_alarm(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *ctx)
{
    BaseType_t hp = pdFALSE;
    xSemaphoreGiveFromISR(s_wake_sem, &hp);
    return hp == pdTRUE;
}

/* dal core 1: l'interrupt del timer si alloca sul core che lo abilita */
static void wake_init(void)
{
    s_wake_sem = xSemaphoreCreateBinary();
    const gptimer_config_t c = { .clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP,
                                 .resolution_hz = 1000000 };
    const gptimer_event_callbacks_t cb = { .on_alarm = gt_alarm };
    if (gptimer_new_timer(&c, &s_gt) != ESP_OK || gptimer_register_event_callbacks(s_gt, &cb, NULL) != ESP_OK ||
        gptimer_enable(s_gt) != ESP_OK || gptimer_start(s_gt) != ESP_OK) {
        ESP_LOGW(TAG, "GPTimer non disponibile: attese in ciclo");
        s_gt = NULL;
    }
}

void vsync_sleep_us(int64_t d)
{
    if (d <= 0) {
        return;
    }
    if (d > 300 && s_gt) {
        uint64_t now = 0;
        gptimer_get_raw_count(s_gt, &now);
        const gptimer_alarm_config_t a = { .alarm_count = now + (uint64_t) d };
        xSemaphoreTake(s_wake_sem, 0);          /* una sveglia vecchia non vale */
        gptimer_set_alarm_action(s_gt, &a);
        xSemaphoreTake(s_wake_sem, pdMS_TO_TICKS(d / 1000 + 5));
        return;
    }
    const int64_t until = esp_timer_get_time() + d;
    while (esp_timer_get_time() < until) {
    }
}

static void sleep_until(int64_t until)
{
    const int64_t d = until - esp_timer_get_time() - 200;
    if (d > 100) {
        vsync_sleep_us(d);
    }
    while (esp_timer_get_time() < until) {
    }
}

/* Lettura della linea con l'istante a meta' tra prima e dopo; false se troppo lenta (interrotta) */
static bool read_line(int64_t *t, int *line)
{
    int64_t a, b;
    const int l = lcd_read_scanline(&a, &b);
    *t = (a + b) / 2;
    *line = l;
    /* l'istante e' noto a meta' della forbice: oltre una linea di incertezza si scarta */
    return l >= 0 && l < 2000 && b - a < 60;
}

/*
 * Calibrazione in due passate, senza buffer e senza attese tra le letture:
 *  1. ~25 ms (piu' di un refresh): la linea massima letta da' le linee per refresh;
 *  2. ~120 ms (sette refresh): ogni lettura "srotolata" (un giro in piu' a ogni
 *     ritorno a capo) entra nelle somme dei minimi quadrati della retta linea(t);
 *     la pendenza e' la velocita' della scansione, l'intercetta la fase.
 */
static bool calibrate(void)
{
    int n = 0, bad = 0, maxl = -1;
    int64_t t;
    int l;
    int64_t t_end = esp_timer_get_time() + 25000;
    while (esp_timer_get_time() < t_end) {
        if (!read_line(&t, &l)) {
            bad++;
            continue;
        }
        maxl = l > maxl ? l : maxl;
        n++;
    }
    if (n < 16 || bad > n || maxl < LCD_H) {
        ESP_LOGW(TAG, "il pannello non risponde a 45h (%d letture buone, %d scartate): ritmo dal timer", n, bad);
        return false;
    }
    int total = maxl + 1;
    double st, sl, stt, stl;
    int laps, prev;
    int64_t t_first = 0;
    /*
     * La prima passata puo' perdere le ultime linee (il blanking in fondo dura mezzo
     * millisecondo: basta una lettura rallentata in quel momento). La seconda tiene
     * anch'essa il massimo e, se vede una linea piu' alta, si rifa' con il conto giusto:
     * un refresh di 329 linee invece di 338 farebbe scivolare la fase a ogni giro.
     */
    for (int pass = 0; pass < 2; pass++) {
        st = sl = stt = stl = 0;
        laps = 0;
        prev = -1;
        n = 0;
        int seen = -1;
        t_end = esp_timer_get_time() + 120000;
        while (esp_timer_get_time() < t_end) {
            if (!read_line(&t, &l)) {
                continue;
            }
            seen = l > seen ? l : seen;
            if (l >= total) {
                continue;
            }
            if (n == 0) {
                t_first = t;
            } else if (l + total / 2 < prev) {
                laps++;
            }
            prev = l;
            const double x = (double) (t - t_first), y = l + (double) laps * total;
            st += x;
            sl += y;
            stt += x * x;
            stl += x * y;
            n++;
        }
        if (seen < total || seen >= 2000) {
            break;
        }
        ESP_LOGI(TAG, "linee per refresh: %d dalla prima passata, %d dalla seconda", total, seen + 1);
        total = seen + 1;
    }
    const double slope = (n * stl - st * sl) / (n * stt - st * st);     /* linee per us */
    const double icpt = (sl - slope * st) / n;
    if (n < 64 || laps < 3 || slope <= 0) {
        ESP_LOGW(TAG, "scansione non regolare (%d letture, %d giri): ritmo dal timer", n, laps);
        return false;
    }
    V.total = total;
    V.line_us = V.line_cal = 1.0 / slope;
    V.t0 = (double) t_first - icpt * V.line_us;       /* istante in cui la linea srotolata vale 0 */
    V.act0 = (V.total - LCD_H) / 2;
    V.guard = (V.total - LCD_H) / 4.0 + 2;     /* mezzo blanking di incertezza, piu' due linee */
    ESP_LOGI(TAG, "scansione: %d linee, refresh %.3f Hz (%.2f us per linea), %d letture su %d giri", V.total,
             1e6 / (V.line_us * V.total), V.line_us, n, laps);
    return true;
}

bool vsync_init(void)
{
    if (!calibrate()) {
        return false;
    }
#if NUCLEO_BOARD_ILI9341
    /* l'oscillatore del pannello varia da modulo a modulo: si regola verso 60 Hz e si rimisura */
    if (lcd_tune_refresh(1e6 / (V.line_us * V.total))) {
        vTaskDelay(pdMS_TO_TICKS(40));
        if (!calibrate()) {
            return false;
        }
    }
#endif
    V.w_row = 40;           /* prima stima: 34 us di bus a 80 MHz e un po' di rendering */
    V.lat_us = 800;
    V.lat_hi = 800;
    wake_init();
    V.ok = true;
    return true;
}

/* Corregge fase e periodo con la linea letta adesso (bus libero) */
void vsync_correct(void)
{
    if (!V.ok) {
        return;
    }
    int64_t t;
    int l;
    if (!read_line(&t, &l) || l >= V.total) {
        return;
    }
    /* riancora il riferimento all'ultima linea 0 prevista: cosi' un ritocco del periodo
     * cambia solo il giro corrente, non le migliaia di linee passate dall'avvio */
    const double pred = line_at(t);
    V.t0 = (double) t - pred * V.line_us;
    double e = l - pred;
    if (e > V.total / 2) {
        e -= V.total;
    } else if (e < -V.total / 2) {
        e += V.total;
    }
    V.err_sum += fabs(e);
    V.err_n++;
    V.diag.rd_err = (float) e;
    V.diag.rd_line = l;
    /* anello a due termini: fase (proporzionale) e periodo (integrale); i salti grandi
     * sono quasi sempre una lettura disturbata: pesano poco */
    const double w = fabs(e) > 20 ? 0.1 : 1.0;
    V.t0 -= 0.4 * w * e * V.line_us;
    V.line_us *= 1.0 - 0.02 * w * e / V.total;
    /* l'oscillatore del pannello non si sposta di piu': letture disturbate non lo trascinano via */
    V.line_us = fmin(fmax(V.line_us, V.line_cal * 0.98), V.line_cal * 1.02);
    /* errore grande per mezzo secondo: si ricalibra da capo */
    V.bad_run = fabs(e) > 15 ? V.bad_run + 1 : 0;
    if (V.bad_run > 30) {
        V.bad_run = 0;
        calibrate();
    }
}

int64_t vsync_next_line_time(double line, int64_t after)
{
    const double period = V.line_us * V.total;
    double t = V.t0 + line * V.line_us;
    t += ceil((after - t) / period) * period;
    return (int64_t) t;
}

void vsync_resync(void)
{
    if (!V.ok) {
        return;
    }
    calibrate();
    V.last_target = 0;
    V.bad_run = 0;
}

int64_t vsync_frame_time(void)
{
    return (int64_t) V.last_target;
}

int64_t vsync_frame_start(float scene_us)
{
    /* la scrittura a schermo intero parte appena in tempo per stare davanti al fascio */
    const double period = V.line_us * V.total;
    const float w = fmaxf(V.w_row, 35.0f) * 1.1f;
    const double lat = fmax(V.lat_us, V.lat_hi);
    const double a = fmin(-(lat + w) / V.line_us, LCD_H - 1 - (lat + LCD_H * w) / V.line_us);
    /* dieci linee (mezzo millisecondo) di margine: il primo paio di strisce non costa sempre uguale */
    const double target = V.act0 + a - 10 - V.guard;
    /* un frame per refresh: mai prima di mezzo periodo dopo il precedente */
    int64_t after = esp_timer_get_time() + (int64_t) scene_us;
    if (V.last_target > 0 && after < V.last_target + period / 2) {
        after = (int64_t) (V.last_target + period / 2);
    }
    const int64_t t = vsync_next_line_time(target, after);
    V.last_target = (double) t;
    return t - (int64_t) scene_us;
}

void vsync_wait_safe(int x0, int y0, int x1, int y1)
{
    if (!V.ok) {
        return;
    }
    /*
     * Davanti al fascio il rischio e' una scrittura piu' lenta del previsto: stime
     * alte (w, L). Dietro al fascio e' una scrittura piu' veloce, che raggiunge la
     * scansione: stime basse, cioe' il bus a 80 MHz (0.2 us per pixel) senza latenza.
     */
    const double v = V.line_us;
    const double w = fmaxf(V.w_row, 35.0f) * (0.3 + 0.7 * (x1 - x0) / LCD_W) * 1.1;
    const double L = fmax(V.lat_us * 1.2, V.lat_hi) + 2 * v;
    const double w_lo = 0.2 * (x1 - x0), L_lo = 0;
    /*
     * Margine per cio' che la lettura della linea non dice: dove cade la prima riga
     * visibile nel blanking (qui stimata a meta', ma il pannello puo' dividerlo in
     * qualunque modo), la riga intera che il fascio legge in un colpo, l'arrotondamento
     * della linea letta. Si allarga la finestra vietata da entrambi i lati.
     */
    const double g = V.guard;
    const double A = fmin(y0 - (L + w) / v, y1 - 1 - (L + (y1 - y0) * w) / v) - g;
    const double B = fmax(y0 - L_lo / v, y1 - 1 - (L_lo + (y1 - y0) * w_lo) / v) + g;
    const double gap = B - A;
    if (gap >= V.total) {
        /* zona troppo grande per la velocita' di scrittura: nessun istante sicuro */
        V.t_write = esp_timer_get_time();
        return;
    }
    const int64_t now = esp_timer_get_time();
    const double s = line_at(now) - V.act0;
    double u = fmod(s - A, V.total);
    u = u < 0 ? u + V.total : u;
    V.diag.s = (float) s;
    V.diag.a = (float) A;
    V.diag.b = (float) B;
    V.diag.w = (float) w;
    V.diag.l = (float) L;
    V.diag.wait_us = 0;
    if (u > 0 && u < gap) {
        V.diag.wait_us = (float) ((gap - u) * v);
        V.waits++;
        V.wait_us += V.diag.wait_us;
        /* dentro la finestra vietata: si aspetta che la scansione ne esca, sull'orologio */
        sleep_until(now + (int64_t) ((gap - u) * v) + 1);
    }
    V.t_write = esp_timer_get_time();
}

void vsync_write_done(int x0, int y0, int x1, int y1, int64_t t_first_push, int64_t t_done)
{
    if (!V.ok || V.t_write == 0) {
        return;
    }
    const int rows = y1 - y0;
    const float lat = (float) (t_first_push - V.t_write);
    V.lat_us = 0.8f * V.lat_us + 0.2f * lat;
    /* un avvio in ritardo raro (un interrupt, l'altro core che occupa il bus) basta a strappare:
     * il margine segue il caso peggiore recente, che si dimentica in qualche secondo */
    V.lat_hi = fmaxf(lat, V.lat_hi * 0.995f);
    /* solo zone di almeno una striscia: su quelle piccole domina il costo fisso */
    if (rows >= 32) {
        const float row = (float) (t_done - t_first_push) / rows / (0.3f + 0.7f * (x1 - x0) / LCD_W);
        V.w_row = 0.8f * V.w_row + 0.2f * row;
    }
    V.t_write = 0;
}
