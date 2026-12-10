/*
 * Nucleo - Terminale: SSH verso i propri server (profilo Rete)
 *
 * Elenco dei server salvati (NVS), scheda di un server, poi la sessione: chiave del server da
 * accettare la prima volta (impronta SHA256 come quella di ssh), accesso con la chiave del
 * dispositivo o con la password, e da quella volta in poi, se lo si sceglie, la chiave del
 * dispositivo installata sul server (authorized_keys): niente piu' password.
 *
 * La rete gira in un task suo sul core 0 (ssh.c, bloccante); il terminale (term.c) lo scrive quel
 * task e lo legge il disegno, con un mutex. La sessione resta aperta anche chiudendo l'app.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "motion.h"
#include "font.h"
#include "gfx.h"
#include "apps.h"
#include "nk.h"
#include "kbd.h"
#include "lcd.h"
#include "runloop.h"
#include "wifi.h"
#include "ssh.h"
#include "term.h"
#include "swap.h"
#include "esp_timer.h"

static const char *TAG = "terminal";

#define W LCD_W
#define H LCD_H
#define M 8
#define MAX_HOSTS   6
#define LIST_Y      84.0f
#define ROW_H       52.0f
#define TOP_Y       3                   /* prima riga del terminale */
#define XROW_H      30.0f               /* tasti in piu': ESC TAB CTRL frecce tastiera */
#define VIS_KB      10                  /* righe visibili con la tastiera aperta */
#define RED         HEX(0xFF4433)

typedef struct {
    char host[40];
    char user[24];
    uint16_t port;
    char fp[48];                        /* impronta della chiave del server, vuota finche' non la si accetta */
} host_t;

enum { V_LIST, V_FORM, V_SESSION };
enum { N_NONE, N_WIFI, N_CONNECTING, N_HOSTKEY, N_LOGIN, N_PASSWORD, N_SHELL, N_CLOSED };
/*
 * Ibernazione (kernel.h). Con l'app in background la sessione aperta non resta in RAM: il task la
 * parcheggia nello swap (buffer e schermi, ~12 KB) e finisce (la sua pila da 8 KB torna libera);
 * restano la connessione TCP, le chiavi e il Wi-Fi. Riaprendo l'app un task nuovo la risveglia.
 * Senza scheda i buffer restano in RAM, ma la pila si libera lo stesso.
 */
enum { H_NONE, H_REQ, H_PARKING, H_DONE, H_WAKING };

/* ---------------------------------------------------------------- sessione (task di rete) */

static struct {
    portMUX_TYPE lock;
    SemaphoreHandle_t mtx;              /* terminale e puntatore della connessione */
    term_t term;
    bool term_ok;
    ssh_t *ssh;
    volatile int st;
    bool alive, ui_gone, shell_seen;
    host_t host;
    int host_idx;
    char err[64];
    char hk_type[32], hk_fp[48];
    bool hk_changed;
    volatile int decision;              /* chiave del server: 1 fidati, 2 no */
    char pw[64];
    volatile int pw_ready;
    bool install, pw_wrong;
    uint8_t out[256];                   /* tasti da mandare */
    int out_n;
    volatile bool quit;
    volatile int hib;                   /* H_*: ibernazione */
    int64_t hib_at;                     /* non prima della fine dell'animazione di chiusura */
    bool hib_cancel;                    /* riaperta mentre si parcheggiava */
    uint32_t wake_gen;                  /* cambia a ogni risveglio: le righe si ridisegnano */
} S = { .lock = portMUX_INITIALIZER_UNLOCKED };

static void out_push(const void *d, int n)
{
    portENTER_CRITICAL(&S.lock);
    if (S.out_n + n <= (int) sizeof(S.out)) {
        memcpy(S.out + S.out_n, d, n);
        S.out_n += n;
    }
    portEXIT_CRITICAL(&S.lock);
}

static void on_reply(void *ctx, const char *s, int n)
{
    (void) ctx;
    out_push(s, n);                     /* risposte del terminale (posizione del cursore, identita') */
}

static void on_data(void *ctx, const uint8_t *d, int n)
{
    (void) ctx;
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    term_feed(&S.term, d, n);
    xSemaphoreGive(S.mtx);
}

static bool device_key(uint8_t k[32])
{
    nvs_handle_t h;
    size_t n = 32;
    if (nvs_open("nucleo", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_get_blob(h, "ssh_key", k, &n) == ESP_OK && n == 32;
    if (!ok && ssh_key_generate(k)) {
        /* la chiave del dispositivo nasce al primo uso e non lascia mai la scheda */
        ok = nvs_set_blob(h, "ssh_key", k, 32) == ESP_OK && nvs_commit(h) == ESP_OK;
        char line[200];
        if (ok && ssh_key_line(k, line, sizeof(line))) {
            ESP_LOGI(TAG, "chiave pubblica del dispositivo: %s", line);     /* pubblica: si puo' mostrare */
        }
    }
    nvs_close(h);
    return ok;
}

static void wait_ui(volatile int *flag)
{
    while (!*flag && !S.quit) {
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

static void install_key(const uint8_t key[32])
{
    char line[200], cmd[600];
    if (!ssh_key_line(key, line, sizeof(line))) {
        return;
    }
    snprintf(cmd, sizeof(cmd),
             "sh -c \"umask 077; mkdir -p ~/.ssh && (grep -qxF '%s' ~/.ssh/authorized_keys 2>/dev/null || "
             "echo '%s' >> ~/.ssh/authorized_keys)\"", line, line);
    const int r = ssh_exec(S.ssh, cmd);
    ESP_LOGI(TAG, "chiave installata: stato %d", r);
}

/* parcheggia buffer e schermi; false: qualcosa e' rimasto in RAM (niente swap) */
static bool hibernate(ssh_t *s)
{
    const uint32_t before = swap_used_bytes();
    bool ok = ssh_hibernate(s);
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    ok = term_hibernate(&S.term) && ok;
    xSemaphoreGive(S.mtx);
    ESP_LOGI(TAG, "sessione ibernata: %u KB nello swap, RAM libera %u KB", (unsigned) ((swap_used_bytes() - before) / 1024),
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024));
    return ok;
}

static bool wake(ssh_t *s)
{
    bool ok = ssh_wake(s);
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    ok = term_wake(&S.term) && ok;
    S.wake_gen++;
    xSemaphoreGive(S.mtx);
    ESP_LOGI(TAG, "sessione risvegliata%s", ok ? "" : ": dati persi (scheda tolta?)");
    return ok;
}

static void net_task(void *arg)
{
    char why[64] = "";
    ssh_t *s = NULL;
    uint8_t key[32] = { 0 };
    bool have_key = false, ok = false, used_pw = false;
    if (arg) {
        /* risveglio: la sessione c'e', i suoi buffer sono nello swap */
        s = S.ssh;
        if (!wake(s)) {
            snprintf(why, sizeof(why), "SESSION LOST (SWAP)");
            goto done;
        }
        S.hib = H_NONE;
        goto shell;
    }
    wifi_use(true);
    S.st = N_WIFI;
    wifi_state_t ws = WIFI_OFF;
    for (int i = 0; i < 400 && !S.quit; i++) {
        int8_t r;
        wifi_brief(&ws, &r);
        if (ws == WIFI_CONNECTED) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (ws != WIFI_CONNECTED) {
        snprintf(why, sizeof(why), "NO WI-FI: SETTINGS > WI-FI");
        goto done;
    }
    /* la sessione (buffer e scambio delle chiavi, ~24 KB): quello che non lavora va nello swap prima */
    nk_make_room(24 * 1024);
    s = ssh_new();
    if (!s) {
        ESP_LOGW("term", "sessione: niente RAM (libera %u KB, blocco %u KB)",
                 (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
        snprintf(why, sizeof(why), "NOT ENOUGH MEMORY");
        goto done;
    }
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    S.ssh = s;
    xSemaphoreGive(S.mtx);
    S.st = N_CONNECTING;
    if (S.quit || ssh_connect(s, S.host.host, S.host.port) != 0) {
        goto done;
    }
    /* la chiave del server: la prima volta la si accetta, poi deve restare quella */
    ssh_hostkey(s, S.hk_type, S.hk_fp);
    if (strcmp(S.host.fp, S.hk_fp) != 0) {
        S.hk_changed = S.host.fp[0] != 0;
        S.decision = 0;
        S.st = N_HOSTKEY;
        wait_ui(&S.decision);
        if (S.decision != 1) {
            goto done;
        }
    }
    S.st = N_LOGIN;
    have_key = device_key(key);
    ok = have_key && ssh_auth_key(s, S.host.user, key) == 0;
    for (int tries = 0; !ok && tries < 3 && !S.quit; tries++) {
        S.pw_ready = 0;
        S.st = N_PASSWORD;
        wait_ui(&S.pw_ready);
        if (S.quit) {
            break;
        }
        S.st = N_LOGIN;
        ok = ssh_auth_password(s, S.host.user, S.pw) == 0;
        memset(S.pw, 0, sizeof(S.pw));
        used_pw = true;
        S.pw_wrong = !ok;
        if (!ok && strcmp(ssh_error(s), "WRONG USER OR PASSWORD") != 0) {
            break;                      /* la connessione e' caduta: inutile chiedere ancora */
        }
    }
    if (!ok) {
        goto done;
    }
    if (used_pw && S.install && have_key) {
        S.st = N_LOGIN;
        install_key(key);
    }
    memset(key, 0, sizeof(key));
#ifdef NUCLEO_SSH_TEST
    ESP_LOGI(TAG, "prova del canale exec: stato %d", ssh_exec(s, "echo ok"));
#endif
    if (S.quit || ssh_shell(s, TERM_COLS, TERM_ROWS) != 0) {
        goto done;
    }
    S.shell_seen = true;
    S.st = N_SHELL;
    ESP_LOGI(TAG, "shell aperta: RAM libera %u, blocco piu' grande %u", (unsigned) heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
shell:
    while (!S.quit) {
        bool park = false;
        portENTER_CRITICAL(&S.lock);
        if (S.hib == H_REQ && esp_timer_get_time() >= S.hib_at) {
            S.hib = H_PARKING;
            park = true;
        }
        portEXIT_CRITICAL(&S.lock);
        if (park) {
            hibernate(s);
            bool resume = false;
            portENTER_CRITICAL(&S.lock);
            if (S.hib_cancel || S.quit) {
                S.hib_cancel = false;
                resume = true;          /* riaperta (o chiusa) mentre si parcheggiava */
            } else {
                S.hib = H_DONE;
            }
            portEXIT_CRITICAL(&S.lock);
            if (!resume) {
                vTaskDelete(NULL);      /* la pila torna libera; Wi-Fi e connessione restano */
            }
            S.hib = H_NONE;
            if (!wake(s)) {
                snprintf(why, sizeof(why), "SESSION LOST (SWAP)");
                break;
            }
            continue;
        }
        if (ssh_poll(s, 15, on_data, NULL) < 0) {
            break;
        }
        uint8_t b[sizeof(S.out)];
        portENTER_CRITICAL(&S.lock);
        const int n = S.out_n;
        memcpy(b, S.out, n);
        S.out_n = 0;
        portEXIT_CRITICAL(&S.lock);
        if (n && ssh_write(s, b, n) < 0) {
            break;
        }
    }
done:
    memset(key, 0, sizeof(key));
    if (!why[0] && s && !S.quit) {
        snprintf(why, sizeof(why), "%s", ssh_error(s));
    }
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    S.ssh = NULL;
    xSemaphoreGive(S.mtx);
    if (s) {
        ssh_disconnect(s);
        ssh_free(s);
    }
    S.hib = H_NONE;
    wifi_use(false);
    portENTER_CRITICAL(&S.lock);
    memcpy(S.err, why, sizeof(S.err));
    S.st = N_CLOSED;
    S.alive = false;
    const bool gone = S.ui_gone;
    portEXIT_CRITICAL(&S.lock);
    if (gone && S.term_ok) {
        S.term_ok = false;
        term_free(&S.term);             /* nessuno guarda piu': il terminale si libera qui */
    }
    ESP_LOGI(TAG, "sessione finita: %s", why);
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------- interfaccia */

typedef struct {
    host_t hosts[MAX_HOSTS];
    int nhosts;
    bool loaded;
    int view;
    float now;
    char msg[48];
    /* elenco */
    scroller_t sc;
    int row;                            /* riga sotto il dito, -1 nessuna */
    bool row_edit, dragging;
    float y0;
    /* scheda */
    host_t edit;
    int edit_idx;                       /* -1: server nuovo */
    int field;                          /* campo che si scrive, -1 nessuno */
    spring_t back_s;
    float back_w;
    int pressing;
    kbd_t kbd;
    /* sessione */
    int last_st;
    bool show, install;
    bool kb_on, ctrl;
    spring_t kb, vtop;
    int xpress;                         /* tasto della riga in piu' sotto il dito */
    float xpress_t, xrep_t;
    bool xrepeating;
} termui_t;
/* l'interfaccia del Terminale (elenco, scheda, tastiera): allocata all'apertura, liberata dopo la chiusura */
static termui_t *TUI;
#define A (*TUI)
static bool TUI_open;

static void TUI_free(void *ctx)
{
    (void) ctx;
    if (!TUI_open && TUI) {
        heap_caps_free(TUI);
        TUI = NULL;
    }
}

static bool TUI_alloc(void)
{
    TUI_open = true;
    if (TUI) {
        return true;
    }
    TUI = heap_caps_calloc(1, sizeof(termui_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!TUI) {
        return false;
    }
    return true;
}

/* dopo l'animazione di chiusura (che disegna ancora): la RAM torna libera */
static void TUI_release_later(void)
{
    TUI_open = false;
    NFMainThread.dispatchAfter(900, TUI_free, NULL);
}

static void hosts_load(void)
{
    nvs_handle_t h;
    size_t n = sizeof(A.hosts);
    A.nhosts = 0;
    if (nvs_open("nucleo", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "ssh_hosts", A.hosts, &n) == ESP_OK) {
            A.nhosts = (int) (n / sizeof(host_t));
        }
        nvs_close(h);
    }
#ifdef NUCLEO_SSH_TEST
    if (!A.nhosts) {
        host_t *t = &A.hosts[A.nhosts++];
        unsigned port = 22;
        sscanf(NUCLEO_SSH_TEST, "%39[^:]:%u:%23s", t->host, &port, t->user);
        t->port = (uint16_t) port;
    }
#endif
}

static void hosts_save(void)
{
    nvs_handle_t h;
    if (nvs_open("nucleo", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (A.nhosts) {
        nvs_set_blob(h, "ssh_hosts", A.hosts, A.nhosts * sizeof(host_t));
    } else {
        nvs_erase_key(h, "ssh_hosts");
    }
    nvs_commit(h);
    nvs_close(h);
}

static void sess_start(int idx)
{
    if (S.alive) {
        snprintf(A.msg, sizeof(A.msg), "CLOSING THE LAST SESSION...");
        return;
    }
    if (!S.mtx) {
        S.mtx = xSemaphoreCreateMutex();
    }
    if (S.term_ok) {
        term_free(&S.term);
        S.term_ok = false;
    }
    if (!S.mtx || !term_init(&S.term, on_reply, NULL)) {
        snprintf(A.msg, sizeof(A.msg), "NOT ENOUGH MEMORY");
        return;
    }
    S.term_ok = true;
    S.host = A.hosts[idx];
    S.host_idx = idx;
    S.err[0] = 0;
    S.decision = 0;
    S.pw_ready = 0;
    S.pw_wrong = S.quit = S.shell_seen = S.ui_gone = false;
    S.out_n = 0;
    S.st = N_WIFI;
    S.alive = true;
    A.msg[0] = 0;
    A.last_st = -1;
    A.install = true;
    if (xTaskCreatePinnedToCore(net_task, "ssh", 8192, NULL, RL_PRIO_UTILITY, NULL, 0) != pdPASS) {
        S.alive = false;
        term_free(&S.term);
        S.term_ok = false;
        snprintf(A.msg, sizeof(A.msg), "NOT ENOUGH MEMORY");
        return;
    }
    A.view = V_SESSION;
}

/* app di nuovo davanti: la sessione ibernata torna in RAM con un task nuovo */
static void session_wake(void)
{
    bool start = false;
    portENTER_CRITICAL(&S.lock);
    if (S.hib == H_REQ) {
        S.hib = H_NONE;                 /* non aveva ancora cominciato */
    } else if (S.hib == H_PARKING) {
        S.hib_cancel = true;            /* finisce di parcheggiare e si risveglia da solo */
    } else if (S.hib == H_DONE) {
        S.hib = H_WAKING;
        start = true;
    }
    portEXIT_CRITICAL(&S.lock);
    if (start && xTaskCreatePinnedToCore(net_task, "ssh", 8192, (void *) 1, RL_PRIO_UTILITY, NULL, 0) != pdPASS) {
        S.hib = H_DONE;                 /* niente RAM per la pila: si riprova alla prossima apertura */
        snprintf(A.msg, sizeof(A.msg), "NOT ENOUGH MEMORY");
    }
}

/* chiude la sessione dalla parte dell'interfaccia: il task, se gira ancora, finisce da solo */
static void sess_leave(void)
{
    S.quit = true;
    if (S.hib == H_DONE) {
        session_wake();                 /* ibernata: un task la risveglia per chiuderla bene */
    }
    if (S.mtx) {
        xSemaphoreTake(S.mtx, portMAX_DELAY);
        if (S.ssh) {
            ssh_abort(S.ssh);
        }
        xSemaphoreGive(S.mtx);
    }
    portENTER_CRITICAL(&S.lock);
    S.ui_gone = true;
    const bool alive = S.alive;
    portEXIT_CRITICAL(&S.lock);
    if (!alive && S.term_ok) {
        S.term_ok = false;
        term_free(&S.term);
    }
    A.view = V_LIST;
    A.kb_on = false;
    A.ctrl = false;
}

static bool session_visible(void)
{
    return S.st == N_SHELL || (S.st == N_CLOSED && S.shell_seen);
}

/* ---------------------------------------------------------------- disegno: elenco */

static float list_max(void)
{
    const float content = LIST_Y + (A.nhosts + 1) * ROW_H + 30;
    return content > H ? content - H : 0;
}

static void draw_list(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    gfx_text(ox + M + 6, oy + 50, &font_head, "Terminal", C_TEXT, 1, ALIGN_LEFT, 0);
    wifi_state_t ws;
    int8_t rssi;
    char ssid[33], err[32], line[48];
    wifi_status(&ws, &rssi, ssid, err);
    if (A.msg[0]) {
        gfx_text(ox + M + 6, oy + 70, &font_label, A.msg, RED, 1, ALIGN_LEFT, 0.8f);
    } else if (ws == WIFI_CONNECTED) {
        snprintf(line, sizeof(line), "SSH  /  %.18s", ssid);
        ui_fit(line, sizeof(line), &font_label, 0.8f, W - 2 * M - 12);
        gfx_text(ox + M + 6, oy + 70, &font_label, line, C_TEXT2, 1, ALIGN_LEFT, 0.8f);
    } else {
        gfx_text(ox + M + 6, oy + 70, &font_label, ws == WIFI_CONNECTING ? "SSH  /  WI-FI CONNECTING"
                 : "NO WI-FI: SETTINGS > WI-FI", ws == WIFI_CONNECTING ? C_TEXT2 : RED, 1, ALIGN_LEFT, 0.8f);
    }
    gfx_clip(ox, oy + LIST_Y - 4, ox + W, oy + H);
    for (int i = 0; i <= A.nhosts; i++) {
        const float y = oy + LIST_Y + i * ROW_H - A.sc.pos;
        if (y + ROW_H < oy + LIST_Y - 4 || y > oy + H) {
            continue;
        }
        const bool down = i == A.row && !A.dragging;
        gfx_rect(ox + M, y, W - 2 * M, ROW_H - 6, 14, down && !A.row_edit ? C_TILE2 : C_TILE, 1);
        if (i == A.nhosts) {
            gfx_text(ox + M + 14, y + 28, &font_body, "+  New server", acc, 1, ALIGN_LEFT, 0);
            continue;
        }
        const host_t *h = &A.hosts[i];
        char name[72];
        snprintf(name, sizeof(name), "%s@%s", h->user, h->host);
        ui_fit(name, sizeof(name), &font_body, 0, W - 2 * M - 58);
        ui_row_text(ox + M + 14, y + 21, &font_body, name, C_TEXT, 1, W - 2 * M - 58);
        snprintf(line, sizeof(line), "PORT %u%s", h->port, h->fp[0] ? "" : "  /  NEW");
        gfx_text(ox + M + 14, y + 37, &font_label, line, C_TEXT2, 1, ALIGN_LEFT, 0.8f);
        /* tre punti: la scheda del server */
        const float ex = ox + W - M - 26, ey = y + (ROW_H - 6) / 2;
        if (down && A.row_edit) {
            gfx_dot(ex, ey, 30, C_TILE2, 1);
        }
        for (int k = -1; k <= 1; k++) {
            gfx_dot(ex + k * 6, ey, 3.6f, C_TEXT2, 1);
        }
    }
    gfx_noclip();
}

/* ---------------------------------------------------------------- disegno: scheda del server */

static const char *FIELD_NAMES[3] = { "HOST", "PORT", "USER" };

static void field_text(int i, char *b, size_t n)
{
    if (i == A.field) {
        snprintf(b, n, "%s", A.kbd.text);
    } else if (i == 0) {
        snprintf(b, n, "%s", A.edit.host);
    } else if (i == 1) {
        snprintf(b, n, "%u", A.edit.port);
    } else {
        snprintf(b, n, "%s", A.edit.user);
    }
}

static frect_t field_rect(int i)
{
    return (frect_t) { M, 48 + i * 34, W - 2 * M, 30 };
}

static void draw_form(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    A.back_w = ui_draw_back(ox + M, oy + 12, "SERVERS", A.back_s.x, 1);
    gfx_text(ox + W - M - 4, oy + 30, &font_label, A.edit_idx < 0 ? "NEW SERVER" : "SERVER", C_TEXT2, 1,
             ALIGN_RIGHT, 1.2f);
    for (int i = 0; i < 3; i++) {
        const frect_t r = field_rect(i);
        const bool on = i == A.field;
        gfx_rect(ox + r.x, oy + r.y, r.w, r.h, 10, on ? C_TILE2 : C_TILE, 1);
        gfx_text(ox + r.x + 12, oy + r.y + 19, &font_label, FIELD_NAMES[i], on ? acc : C_TEXT2, 1, ALIGN_LEFT,
                 1.0f);
        char b[KBD_MAX + 2];
        field_text(i, b, sizeof(b));
        const char *p = b;
        while (*p && gfx_text_width(&font_body, p, 0) > r.w - 76) {
            p++;                        /* se non ci sta si vede la fine, dove si scrive */
        }
        const float tw = gfx_text(ox + r.x + 60, oy + r.y + 20, &font_body, p, C_TEXT, 1, ALIGN_LEFT, 0);
        if (on && fmodf(A.now, 1.0f) < 0.6f) {
            gfx_rect(ox + r.x + 61 + tw, oy + r.y + 7, 2, 17, 1, acc, 1);
        }
    }
    if (A.field >= 0) {
        kbd_draw(&A.kbd, ox, oy);
        return;
    }
    gfx_rect(ox + M, oy + 164, W - 2 * M, 40, 20, A.pressing == 2 ? gfx_mix(acc, C_TEXT, 0.25f) : acc, 1);
    gfx_text(ox + W / 2, oy + 189, &font_label, "CONNECT", C_BG, 1, ALIGN_CENTER, 1.2f);
    if (A.edit_idx >= 0) {
        gfx_rect(ox + M, oy + 212, W - 2 * M, 36, 18, A.pressing == 3 ? C_TILE2 : C_TILE, 1);
        gfx_text(ox + W / 2, oy + 235, &font_label, "DELETE SERVER", RED, 1, ALIGN_CENTER, 1.0f);
    }
    if (A.msg[0]) {
        gfx_text(ox + W / 2, oy + 270, &font_label, A.msg, RED, 1, ALIGN_CENTER, 0.8f);
    }
}

/* ---------------------------------------------------------------- disegno: sessione */

static void pill(float x, float y, float w, float h, const char *label, bool accent, bool down)
{
    const uint16_t acc = ui_accent();
    uint16_t bg = accent ? acc : C_TILE2;
    if (down) {
        bg = gfx_mix(bg, C_TEXT, 0.25f);
    }
    gfx_rect(x, y, w, h, h / 2, bg, 1);
    gfx_text(x + w / 2, y + h / 2 + 4, &font_label, label, accent ? C_BG : C_TEXT, 1, ALIGN_CENTER, 1.0f);
}

/* testo lungo in righe da font_label (un comando di testo porta al massimo 27 caratteri) */
static void wrap_label(float x, float y, const char *s, uint16_t c, float max_w)
{
    char line[28];
    while (*s) {
        int n = 0, cut = 0;
        while (s[n] && n < (int) sizeof(line) - 1) {
            line[n] = s[n];
            line[n + 1] = 0;
            if (gfx_text_width(&font_label, line, 0.8f) > max_w) {
                break;
            }
            if (s[n] == ' ') {
                cut = n;
            }
            n++;
        }
        if (s[n] && cut > 0) {
            n = cut;
        }
        memcpy(line, s, n);
        line[n] = 0;
        gfx_text(x, y, &font_label, line, c, 1, ALIGN_CENTER, 0.8f);
        s += n;
        while (*s == ' ') {
            s++;
        }
        y += 14;
    }
}

static void host_name(char *b, size_t n)
{
    snprintf(b, n, "%s@%s", S.host.user, S.host.host);
    ui_fit(b, n, &font_title, 0, W - 2 * M - 8);
}

static void center_text(float cx, float y, const font_t *f, const char *s, uint16_t c)
{
    const float w = gfx_text_width(f, s, 0);
    ui_row_text(cx - w / 2, y, f, s, c, 1, W - 2 * M);
}

static void draw_progress(float ox, float oy)
{
    char b[80];
    host_name(b, sizeof(b));
    center_text(ox + W / 2, oy + 140, &font_title, b, C_TEXT);
    const char *what = S.st == N_WIFI ? "WAITING FOR WI-FI" : S.st == N_CONNECTING ? "CONNECTING"
                       : "LOGGING IN";
    gfx_text(ox + W / 2, oy + 164, &font_label, what, C_TEXT2, 1, ALIGN_CENTER, 1.2f);
    for (int k = 0; k < 3; k++) {
        const float a = 0.25f + 0.75f * fmaxf(0, sinf(A.now * 5 - k * 0.9f));
        gfx_dot(ox + W / 2 - 10 + k * 10, oy + 184, 5, ui_accent(), a);
    }
    pill(ox + W / 2 - 50, oy + 222, 100, 34, "CANCEL", false, A.pressing == 10);
}

static void draw_hostkey(float ox, float oy)
{
    char b[80];
    gfx_text(ox + M + 6, oy + 54, &font_head, S.hk_changed ? "Key changed" : "New server", S.hk_changed ? RED : C_TEXT,
             1, ALIGN_LEFT, 0);
    host_name(b, sizeof(b));
    ui_row_text(ox + M + 6, oy + 78, &font_body, b, C_TEXT2, 1, W - 2 * M - 8);
    gfx_rect(ox + M, oy + 92, W - 2 * M, 74, 14, C_TILE, 1);
    gfx_text(ox + M + 12, oy + 110, &font_label, "SHA256 FINGERPRINT", C_TEXT2, 1, ALIGN_LEFT, 1.0f);
    const int n = (int) strlen(S.hk_fp), half = (n + 1) / 2;
    snprintf(b, sizeof(b), "%.*s", half, S.hk_fp);
    gfx_text(ox + M + 12, oy + 132, &font_body, b, C_TEXT, 1, ALIGN_LEFT, 0);
    gfx_text(ox + M + 12, oy + 152, &font_body, S.hk_fp + half, C_TEXT, 1, ALIGN_LEFT, 0);
    char type[40];
    snprintf(type, sizeof(type), "%s", S.hk_type);
    for (char *p = type; *p; p++) {
        *p = (char) (*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
    }
    gfx_text(ox + M + 12, oy + 184, &font_label, type, C_TEXT2, 1, ALIGN_LEFT, 0.8f);
    if (S.hk_changed) {
        wrap_label(ox + W / 2, oy + 208, "NOT THE KEY YOU TRUSTED. IF YOU REINSTALLED THE SERVER, DELETE IT HERE AND ADD IT AGAIN.", RED, W - 2 * M - 10);
        pill(ox + W / 2 - 50, oy + 258, 100, 32, "CLOSE", false, A.pressing == 11);
        return;
    }
    wrap_label(ox + W / 2, oy + 208, "COMPARE IT WITH THE ONE ON THE SERVER", C_TEXT2, W - 2 * M - 10);
    pill(ox + M, oy + 236, (W - 3 * M) / 2, 36, "CANCEL", false, A.pressing == 11);
    pill(ox + M * 2 + (W - 3 * M) / 2, oy + 236, (W - 3 * M) / 2, 36, "TRUST", true, A.pressing == 12);
}

static void draw_switch(float x, float y, bool on)
{
    gfx_rect(x, y, 34, 20, 10, on ? ui_accent() : C_TILE2, 1);
    gfx_dot(x + (on ? 24 : 10), y + 10, 16, C_TEXT, 1);
}

static void draw_password(float ox, float oy)
{
    char b[80];
    pill(ox + W - M - 70, oy + 14, 70, 26, "CANCEL", false, A.pressing == 13);
    gfx_text(ox + M + 6, oy + 30, &font_label, "PASSWORD FOR", C_TEXT2, 1, ALIGN_LEFT, 1.2f);
    snprintf(b, sizeof(b), "%s@%s", S.host.user, S.host.host);
    ui_fit(b, sizeof(b), &font_body, 0, W - 2 * M - 12);
    ui_row_text(ox + M + 6, oy + 54, &font_body, b, C_TEXT, 1, W - 2 * M - 12);
    gfx_rect(ox + M, oy + 62, W - 2 * M, 30, 10, C_TILE, 1);
    char shown[KBD_MAX + 2];
    int k = 0;
    for (; k < A.kbd.len; k++) {
        shown[k] = A.show ? A.kbd.text[k] : '*';
    }
    shown[k] = 0;
    const char *p = shown;
    while (*p && gfx_text_width(&font_body, p, 0) > W - 2 * M - 70) {
        p++;
    }
    const float tw = gfx_text(ox + M + 10, oy + 83, &font_body, p, C_TEXT, 1, ALIGN_LEFT, 0);
    if (fmodf(A.now, 1.0f) < 0.6f) {
        gfx_rect(ox + M + 11 + tw, oy + 69, 2, 17, 1, ui_accent(), 1);
    }
    gfx_rect(ox + W - M - 50, oy + 66, 44, 22, 11, A.pressing == 14 || A.show ? C_TILE2 : C_DARK, 1);
    gfx_text(ox + W - M - 28, oy + 81, &font_label, A.show ? "HIDE" : "SHOW", C_TEXT2, 1, ALIGN_CENTER, 0.6f);
    /* la chiave del dispositivo sul server: dalla prossima volta senza password */
    gfx_text(ox + M + 6, oy + 114, &font_label, "SAVE KEY ON SERVER", C_TEXT, 1, ALIGN_LEFT, 0.8f);
    draw_switch(ox + W - M - 38, oy + 101, A.install);
    if (S.pw_wrong) {
        gfx_text(ox + M + 6, oy + 138, &font_label, "WRONG PASSWORD", RED, 1, ALIGN_LEFT, 0.8f);
    }
    kbd_draw(&A.kbd, ox, oy);
}

static void draw_error(float ox, float oy)
{
    char b[80];
    host_name(b, sizeof(b));
    center_text(ox + W / 2, oy + 118, &font_title, b, C_TEXT2);
    gfx_text(ox + W / 2, oy + 146, &font_head, "Not connected", C_TEXT, 1, ALIGN_CENTER, 0);
    wrap_label(ox + W / 2, oy + 172, S.err[0] ? S.err : "CANCELLED", RED, W - 2 * M - 10);
    pill(ox + W / 2 - 50, oy + 222, 100, 34, "OK", true, A.pressing == 15);
}

/* righe del terminale: ciascuna un comando libero, ridisegnato solo se cambia */
typedef struct {
    int row, ox, oy, cur_x;
} rowctx_t;

static rowctx_t s_rows[TERM_ROWS];
static uint16_t s_cur_bg;

static void row_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1)
{
    const rowctx_t *r = ctx;
    if (!S.term_ok) {
        return;
    }
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    if (!S.term.cells) {
        xSemaphoreGive(S.mtx);          /* nello swap: si risveglia fra un attimo */
        return;
    }
    term_raster_row(&S.term, r->row, r->ox, r->oy, r->cur_x, s_cur_bg, 0x0000, buf, stride, bx0, by0, x0, y0, x1,
                    y1);
    xSemaphoreGive(S.mtx);
}

static float xrow_y(void)
{
    const float kb = A.kb.x;
    return (H - 28 - XROW_H - 2) * (1 - kb) + (H - KBD_H - XROW_H - 2) * kb;
}

static const uint8_t ICON_KBD[7] = { 0x00, 0x55, 0x00, 0x2A, 0x00, 0x3E, 0x00 };

static void draw_xrow(float ox, float y)
{
    static const char *LABELS[3] = { "ESC", "TAB", "CTRL" };
    const uint16_t acc = ui_accent();
    for (int k = 0; k < 8; k++) {
        const float x = ox + k * 30 + 1.5f;
        const bool armed = k == 2 && A.ctrl;
        uint16_t bg = armed ? acc : C_TILE2;
        if (k == A.xpress) {
            bg = gfx_mix(bg, C_TEXT, 0.3f);
        }
        gfx_rect(x, y, 27, XROW_H - 2, 7, bg, 1);
        const float cx = x + 13.5f, cy = y + (XROW_H - 2) / 2;
        const uint16_t fg = armed ? C_BG : C_TEXT;
        if (k < 3) {
            gfx_text(cx, cy + 3.5f, &font_label, LABELS[k], fg, 1, ALIGN_CENTER, k == 2 ? 0 : 0.4f);
        } else if (k < 7) {
            /* frecce: sinistra, giu', su, destra */
            const float s = 4.5f;
            switch (k) {
            case 3: gfx_tri(cx - s, cy, cx + s * 0.7f, cy - s, cx + s * 0.7f, cy + s, fg, 1, 7); break;
            case 4: gfx_tri(cx, cy + s, cx - s, cy - s * 0.7f, cx + s, cy - s * 0.7f, fg, 1, 7); break;
            case 5: gfx_tri(cx, cy - s, cx - s, cy + s * 0.7f, cx + s, cy + s * 0.7f, fg, 1, 7); break;
            default: gfx_tri(cx + s, cy, cx - s * 0.7f, cy - s, cx - s * 0.7f, cy + s, fg, 1, 7); break;
            }
        } else {
            gfx_doticon(cx - 7.5f, cy - 7.5f, 2.5f, 1.9f, ICON_KBD, A.kb_on ? acc : fg, 1);
        }
    }
}

static void draw_terminal(float ox, float oy)
{
    const float xy = xrow_y();
    s_cur_bg = ui_accent();
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    const bool live = S.st == N_SHELL;
    const int cx = S.term.c.cx, cy = S.term.c.cy;
    const bool cur = live && S.term.cursor_on;
    gfx_clip(ox, oy, ox + W, oy + xy - 2);
    for (int r = 0; r < TERM_ROWS; r++) {
        const float y = oy + TOP_Y + r * TERM_CH - A.vtop.x;
        if (y + TERM_CH <= oy || y >= oy + xy - 2) {
            continue;
        }
        rowctx_t *c = &s_rows[r];
        c->row = r;
        c->ox = (int) lroundf(ox + (W - TERM_COLS * TERM_CW) / 2);
        c->oy = (int) lroundf(y);
        c->cur_x = cur && r == cy ? cx : -1;
        const uint32_t ver = ((uint32_t) S.term.rowver[r] << 8 ^ (uint32_t) (c->cur_x + 1) ^ (uint32_t) s_cur_bg << 13 ^
                              (uint32_t) (S.term.cells == S.term.alt) << 31) + S.wake_gen * 2654435761u +
                             (S.term.cells ? 0 : 0x5bd1e995u);
        gfx_custom(c->ox, c->oy, TERM_COLS * TERM_CW, TERM_CH, row_raster, c, ver);
    }
    gfx_noclip();
    const bool parked = !S.term.cells;
    xSemaphoreGive(S.mtx);
    if (parked) {
        gfx_text(ox + W / 2, oy + 140, &font_label, "RESUMING", C_TEXT2, 1, ALIGN_CENTER, 1.2f);
    }
    if (!live) {
        /* la sessione e' finita: il terminale resta visibile, con un avviso */
        gfx_rect(ox + M, oy + xy - 66, W - 2 * M, 56, 16, C_TILE2, 1);
        gfx_text(ox + W / 2, oy + xy - 42, &font_body, "Session ended", C_TEXT, 1, ALIGN_CENTER, 0);
        gfx_text(ox + W / 2, oy + xy - 24, &font_label, "TAP TO CLOSE", C_TEXT2, 1, ALIGN_CENTER, 1.0f);
        return;
    }
    draw_xrow(ox, oy + xy);
    if (A.kb.x > 0.01f) {
        kbd_draw(&A.kbd, ox, oy + (1 - A.kb.x) * (KBD_H + 40));
    }
}

static void term_draw(float ox, float oy)
{
    switch (A.view) {
    case V_LIST: draw_list(ox, oy); break;
    case V_FORM: draw_form(ox, oy); break;
    default:
        if (session_visible()) {
            draw_terminal(ox, oy);
        } else if (S.st == N_HOSTKEY) {
            draw_hostkey(ox, oy);
        } else if (S.st == N_PASSWORD) {
            draw_password(ox, oy);
        } else if (S.st == N_CLOSED) {
            draw_error(ox, oy);
        } else {
            draw_progress(ox, oy);
        }
        break;
    }
}

/* ---------------------------------------------------------------- ciclo */

static void set_kb(bool on)
{
    A.kb_on = on;
    spring_to(&A.kb, on ? 1 : 0);
    if (on) {
        kbd_open(&A.kbd, "", KBD_MAX);
    }
}

static void send_key(int ch)
{
    if (A.ctrl) {
        A.ctrl = false;
        if (ch >= 'a' && ch <= 'z') {
            ch -= 'a' - 1;
        } else if (ch >= '@' && ch <= '_') {
            ch -= '@';
        } else if (ch == ' ') {
            ch = 0;
        } else if (ch == '?') {
            ch = 0x7F;
        }
    }
    const char c = (char) ch;
    out_push(&c, 1);
}

static void send_arrow(int k)
{
    static const int ARROWS[4] = { TK_LEFT, TK_DOWN, TK_UP, TK_RIGHT };
    char seq[8];
    xSemaphoreTake(S.mtx, portMAX_DELAY);
    const int n = term_keyseq(&S.term, ARROWS[k - 3], seq);
    xSemaphoreGive(S.mtx);
    out_push(seq, n);
    A.ctrl = false;
}

static void term_frame(float now, float dt)
{
    A.now = now;
    spring_step(&A.back_s, dt);
    A.sc.max = list_max();
    scroller_step(&A.sc, dt);
    spring_step(&A.kb, dt);
    spring_step(&A.vtop, dt);
    if (A.view == V_FORM && A.field >= 0) {
        kbd_frame(&A.kbd, now, dt);
    }
    if (A.view != V_SESSION) {
        return;
    }
    const int st = S.st;
    if (st != A.last_st) {
        if (st == N_PASSWORD) {
            kbd_open(&A.kbd, "", 63);
            A.show = false;
        } else if (st == N_SHELL) {
            set_kb(true);
        } else if (st == N_CLOSED) {
            A.kb_on = false;
            spring_to(&A.kb, 0);
        }
        A.pressing = 0;
        A.last_st = st;
    }
    if (st == N_PASSWORD || A.kb_on) {
        const int rep = kbd_frame(&A.kbd, now, dt);
        if (st == N_SHELL && A.kb_on) {
            for (int i = 0; i < rep; i++) {
                send_key(0x7F);         /* cancella tenuto premuto */
            }
            A.kbd.len = 0;
            A.kbd.text[0] = 0;
        }
    }
    /* frecce (e ESC) tenute premute: si ripetono come i tasti di una tastiera vera */
    if (st == N_SHELL && A.xpress >= 3 && A.xpress <= 6) {
        if (!A.xrepeating && now - A.xpress_t >= 0.45f) {
            A.xrepeating = true;
            A.xrep_t = now;
            send_arrow(A.xpress);
        }
        while (A.xrepeating && now - A.xrep_t >= 0.07f) {
            A.xrep_t += 0.07f;
            send_arrow(A.xpress);
        }
    }
    if (session_visible() && S.term_ok) {
        /* con la tastiera aperta si vedono dieci righe: quelle intorno al cursore */
        xSemaphoreTake(S.mtx, portMAX_DELAY);
        const int cy = S.term.c.cy;
        xSemaphoreGive(S.mtx);
        int top = cy - (VIS_KB - 1);
        top = top < 0 ? 0 : top > TERM_ROWS - VIS_KB ? TERM_ROWS - VIS_KB : top;
        spring_to(&A.vtop, A.kb_on ? top * TERM_CH : 0);
    }
}

static void term_open(void)
{
    if (!TUI_alloc()) {
        return;
    }
    if (!A.loaded) {
        hosts_load();
        A.loaded = true;
        spring_init(&A.back_s, 1, 0.38f, 0.58f);
        spring_init(&A.kb, 0, 0.35f, 1.0f);
        spring_init(&A.vtop, 0, 0.3f, 1.0f);
        scroller_init(&A.sc, 0, 0);
    }
    wifi_use(true);                     /* la rete si accende mentre si sceglie il server */
    session_wake();
    A.row = -1;
    A.pressing = 0;
    A.xpress = -1;
    A.msg[0] = 0;
    /* una sessione aperta (anche finita, da leggere) ritorna come la si era lasciata */
    A.view = S.alive || (S.term_ok && !S.ui_gone) ? V_SESSION : V_LIST;
    A.last_st = -1;
}

static bool term_ready(void)
{
    return TUI != NULL;
}

static void term_close(void)
{
    if (!TUI) {
        TUI_open = false;               /* mai partito: niente da chiudere */
        return;
    }
    TUI_release_later();
    portENTER_CRITICAL(&S.lock);
    if (S.alive && S.st == N_SHELL && S.hib == H_NONE) {
        S.hib = H_REQ;                  /* il task parcheggia la sessione quando la finestra e' chiusa */
        S.hib_at = esp_timer_get_time() + 700000;
    }
    portEXIT_CRITICAL(&S.lock);
    wifi_use(false);
    if (A.view == V_SESSION && !S.alive) {
        sess_leave();
    }
    A.field = -1;
}

static bool term_keyboard(void)
{
    if (A.view == V_FORM) {
        return A.field >= 0;
    }
    return A.view == V_SESSION && (S.st == N_PASSWORD || (S.st == N_SHELL && A.kb_on));
}

/* ---------------------------------------------------------------- tocchi */

static void open_form(int idx)
{
    A.edit_idx = idx;
    if (idx >= 0) {
        A.edit = A.hosts[idx];
    } else {
        memset(&A.edit, 0, sizeof(A.edit));
        A.edit.port = 22;
    }
    A.field = -1;
    A.msg[0] = 0;
    A.view = V_FORM;
    if (idx < 0) {
        A.field = 0;
        kbd_open(&A.kbd, "", sizeof(A.edit.host) - 1);
    }
}

static void commit_field(void)
{
    if (A.field == 0) {
        snprintf(A.edit.host, sizeof(A.edit.host), "%.39s", A.kbd.text);
    } else if (A.field == 1) {
        const long p = strtol(A.kbd.text, NULL, 10);
        A.edit.port = p > 0 && p < 65536 ? (uint16_t) p : 22;
    } else if (A.field == 2) {
        snprintf(A.edit.user, sizeof(A.edit.user), "%.23s", A.kbd.text);
    }
    A.field = -1;
}

static void edit_field(int i)
{
    char b[KBD_MAX + 2];
    commit_field();
    field_text(i, b, sizeof(b));        /* prima di cambiare campo: il testo della tastiera e' del vecchio */
    A.field = i;
    kbd_open(&A.kbd, b, i == 0 ? (int) sizeof(A.edit.host) - 1 : i == 1 ? 5 : (int) sizeof(A.edit.user) - 1);
    if (i == 1) {
        A.kbd.mode = 2;                 /* la porta: numeri */
    }
}

static void form_connect(void)
{
    commit_field();
    if (!A.edit.host[0] || !A.edit.user[0]) {
        snprintf(A.msg, sizeof(A.msg), "HOST AND USER, PLEASE");
        return;
    }
    int idx = A.edit_idx;
    if (idx < 0) {
        if (A.nhosts >= MAX_HOSTS) {
            snprintf(A.msg, sizeof(A.msg), "LIST FULL: DELETE A SERVER");
            return;
        }
        idx = A.nhosts++;
    } else if (strcmp(A.hosts[idx].host, A.edit.host) || A.hosts[idx].port != A.edit.port) {
        A.edit.fp[0] = 0;               /* altro server: la sua chiave si accetta di nuovo */
    }
    A.hosts[idx] = A.edit;
    hosts_save();
    sess_start(idx);
    if (A.view != V_SESSION) {
        A.view = V_LIST;
    }
}

static void form_delete(void)
{
    const int i = A.edit_idx;
    if (i < 0 || i >= A.nhosts) {
        return;
    }
    memmove(&A.hosts[i], &A.hosts[i + 1], (A.nhosts - i - 1) * sizeof(host_t));
    A.nhosts--;
    hosts_save();
    A.view = V_LIST;
}

static void touch_list(int phase, float x, float y, float vy)
{
    if (phase == 0) {
        A.dragging = false;
        A.y0 = y;
        scroller_grab(&A.sc, y);
        const int i = y >= LIST_Y ? (int) floorf((y - LIST_Y + A.sc.pos) / ROW_H) : -1;
        A.row = i >= 0 && i <= A.nhosts ? i : -1;
        A.row_edit = A.row >= 0 && A.row < A.nhosts && x > W - M - 52;
        return;
    }
    if (phase == 1) {
        if (fabsf(y - A.y0) > 6) {
            A.dragging = true;
        }
        if (A.dragging) {
            scroller_drag(&A.sc, y);
        }
        return;
    }
    scroller_release(&A.sc, A.dragging ? vy : 0);
    const int i = A.row;
    A.row = -1;
    if (A.dragging || i < 0) {
        return;
    }
    A.msg[0] = 0;
    if (i == A.nhosts) {
        open_form(-1);
    } else if (A.row_edit) {
        open_form(i);
    } else {
        sess_start(i);
    }
}

static void touch_form(int phase, float x, float y)
{
    const bool on_back = y > 8 && y < 12 + 28 + 6 && x < M + A.back_w + 10;
    if (phase == 0) {
        A.pressing = 0;
        if (on_back) {
            A.pressing = 1;
            spring_params(&A.back_s, 0.2f, 1.0f);
            spring_to(&A.back_s, 0.92f);
        } else if (A.field >= 0 && y >= H - KBD_H) {
            kbd_touch(&A.kbd, 0, x, y);
        } else if (A.field < 0 && y > 160 && y < 206) {
            A.pressing = 2;
        } else if (A.field < 0 && A.edit_idx >= 0 && y > 208 && y < 250) {
            A.pressing = 3;
        }
        return;
    }
    if (phase == 1) {
        if (A.pressing == 1 && !on_back) {
            A.pressing = 0;
            spring_params(&A.back_s, 0.38f, 0.58f);
            spring_to(&A.back_s, 1);
        } else if (A.field >= 0 && !A.pressing) {
            kbd_touch(&A.kbd, 1, x, y);
        }
        return;
    }
    const int was = A.pressing;
    A.pressing = 0;
    if (was == 1) {
        spring_params(&A.back_s, 0.38f, 0.58f);
        spring_to(&A.back_s, 1);
        if (on_back) {
            A.field = -1;
            A.view = V_LIST;
        }
        return;
    }
    if (was == 2) {
        form_connect();
        return;
    }
    if (was == 3) {
        form_delete();
        return;
    }
    for (int i = 0; i < 3; i++) {
        const frect_t r = field_rect(i);
        if (y >= r.y - 2 && y < r.y + r.h + 2) {
            edit_field(i);
            return;
        }
    }
    if (A.field >= 0 && y >= H - KBD_H) {
        if (kbd_touch(&A.kbd, 2, x, y) == KBD_DONE) {
            const int next = A.field + 1;
            if (next < 3) {
                edit_field(next);
            } else {
                commit_field();
            }
        }
        return;
    }
    commit_field();                     /* un tocco altrove chiude la tastiera */
}


static void touch_terminal(int phase, float x, float y)
{
    if (!session_visible()) {
        return;
    }
    if (S.st == N_CLOSED) {
        if (phase >= 2) {
            sess_leave();
        }
        return;
    }
    const float xy = xrow_y();
    const bool on_x = y >= xy && y < xy + XROW_H;
    const int k = on_x ? (int) (x / 30) : -1;
    if (phase == 0) {
        A.xpress = on_x ? k : -1;
        A.xpress_t = A.now;
        A.xrepeating = false;
        if (!on_x && A.kb_on && y >= H - KBD_H) {
            kbd_touch(&A.kbd, 0, x, y);
        }
        return;
    }
    if (phase == 1) {
        if (A.xpress >= 0 && k != A.xpress) {
            A.xpress = -1;
        } else if (A.xpress < 0 && A.kb_on) {
            kbd_touch(&A.kbd, 1, x, y);
        }
        return;
    }
    const int was = A.xpress;
    A.xpress = -1;
    if (was >= 0) {
        if (was != k || A.xrepeating) {
            A.xrepeating = false;
            return;
        }
        switch (was) {
        case 0: send_key(0x1B); break;
        case 1: send_key('\t'); break;
        case 2: A.ctrl = !A.ctrl; break;
        case 7: set_kb(!A.kb_on); break;
        default:
            send_arrow(was);
            break;
        }
        return;
    }
    if (A.kb_on && y >= H - KBD_H) {
        const int r = kbd_touch(&A.kbd, 2, x, y);
        if (r == KBD_TYPED || r == KBD_DONE) {
            send_key(A.kbd.key);
            A.kbd.len = 0;              /* il testo va al server: la tastiera non lo accumula */
            A.kbd.text[0] = 0;
        }
        return;
    }
    if (!A.kb_on && y < xy) {
        set_kb(true);                   /* un tocco sul terminale riapre la tastiera */
    }
}

static void touch_session(int phase, float x, float y)
{
    if (session_visible()) {
        touch_terminal(phase, x, y);
        return;
    }
    /* pulsanti delle schermate prima della shell: si premono e valgono al rilascio */
    int b = 0;
    switch (S.st) {
    case N_HOSTKEY:
        if (y > 232 && y < 290) {
            b = S.hk_changed ? (fabsf(x - W / 2) < 60 ? 11 : 0) : x < W / 2 ? 11 : 12;
        }
        break;
    case N_PASSWORD:
        if (y > 8 && y < 44 && x > W - M - 76) {
            b = 13;
        } else if (y > 62 && y < 94 && x > W - M - 56) {
            b = 14;
        } else if (y > 96 && y < 128) {
            b = 16;
        }
        break;
    case N_CLOSED:
        if (y > 214 && y < 264) {
            b = 15;
        }
        break;
    default:
        if (y > 214 && y < 264 && fabsf(x - W / 2) < 60) {
            b = 10;
        }
        break;
    }
    if (phase == 0) {
        A.pressing = b;
        if (!b && S.st == N_PASSWORD) {
            kbd_touch(&A.kbd, 0, x, y);
        }
        return;
    }
    if (phase == 1) {
        if (A.pressing && b != A.pressing) {
            A.pressing = 0;
        } else if (!A.pressing && S.st == N_PASSWORD) {
            kbd_touch(&A.kbd, 1, x, y);
        }
        return;
    }
    const int was = A.pressing;
    A.pressing = 0;
    if (!was && S.st == N_PASSWORD) {
        if (kbd_touch(&A.kbd, 2, x, y) == KBD_DONE && A.kbd.len > 0) {
            snprintf(S.pw, sizeof(S.pw), "%.63s", A.kbd.text);
            memset(A.kbd.text, 0, sizeof(A.kbd.text));
            A.kbd.len = 0;
            S.install = A.install;
            S.pw_ready = 1;
        }
        return;
    }
    if (was != b) {
        return;
    }
    switch (was) {
    case 10: case 11: case 13: case 15:
        S.decision = 2;
        memset(A.kbd.text, 0, sizeof(A.kbd.text));
        sess_leave();
        break;
    case 12:
        /* fidati: la chiave del server resta con il suo nome */
        if (S.host_idx >= 0 && S.host_idx < A.nhosts) {
            snprintf(A.hosts[S.host_idx].fp, sizeof(A.hosts[0].fp), "%s", S.hk_fp);
            hosts_save();
        }
        S.decision = 1;
        break;
    case 14: A.show = !A.show; break;
    case 16: A.install = !A.install; break;
    default: break;
    }
}

static void term_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    switch (A.view) {
    case V_LIST: touch_list(phase, x, y, vy); break;
    case V_FORM: touch_form(phase, x, y); break;
    default: touch_session(phase, x, y); break;
    }
}

/* ">_": il prompt */
static const uint8_t ICON_TERMINAL[7] = { 0x00, 0x40, 0x20, 0x10, 0x20, 0x4F, 0x00 };

/* la tastiera e le righe arrivano in fondo: la chiusura dal bordo vuole due swipe (apps.h) */
static bool term_defers_home(void)
{
    return true;
}

const app_t app_terminal = {
    .name = "Terminal",
    .icon = ICON_TERMINAL,
    .fullscreen = true,
    .open = term_open,
    .close = term_close,
    .frame = term_frame,
    .draw = term_draw,
    .touch = term_touch,
    .keyboard = term_keyboard,    .ready = term_ready,
    .defers_home = term_defers_home,
    .appearance = APPEARANCE_DARK,          /* entitlement: resta scura anche nel tema chiaro */
};

bool terminal_busy(void)
{
    return S.alive;
}
