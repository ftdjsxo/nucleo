/*
 * Nucleo - pagina Sync delle impostazioni
 *
 * Accende la rete e il server, mostra dove collegarsi e cosa sta arrivando. L'animazione e'
 * fatta come l'app Glyph: un campo di punti, e due archi con la punta che girano dentro il
 * campo (il simbolo della sincronizzazione), illuminando i punti che attraversano. Gira piano
 * in attesa, piu' veloce e nel colore d'accento quando arrivano file.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "sdkconfig.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "gfx.h"
#include "net.h"
#include "sync.h"
#include "apps.h"
#include "syncui.h"
#include "lcd.h"

#define W LCD_W
#define M 8
#define COLS 13
#define ROWS 11
#define PITCH 12.0f
#define FIELD_Y 68.0f
#define RING_R 40.0f

static struct {
    float now, theta, speed, energy;
    spring_t back_s;
    float back_w;
    bool pressing;
    net_info_t ni;
    sync_activity_t act;
} Y;

void syncui_enter(void)
{
    net_start();
    spring_init(&Y.back_s, 1, 0.3f, 0.7f);
    Y.back_w = 100;
    Y.speed = 0.3f;
    Y.energy = 0;
}

void syncui_leave(void)
{
    net_stop();
}

bool syncui_running(char *ip, int n)
{
    net_info_t ni;
    net_info(&ni);
    if (ip) {
        snprintf(ip, n, "%s", ni.ip);
    }
    return ni.mode == NET_AP || ni.mode == NET_STA || ni.mode == NET_ETH || ni.mode == NET_STARTING;
}

void syncui_frame(float now, float dt)
{
    Y.now = now;
    net_info(&Y.ni);
    sync_activity(&Y.act);
    const bool ready = Y.ni.mode == NET_AP || Y.ni.mode == NET_STA || Y.ni.mode == NET_ETH;
    const bool recv = Y.act.busy;
    /* velocita' (giri al secondo) ed energia dei punti inseguono lo stato, senza scatti */
    const float want_speed = recv ? 1.1f : (ready ? 0.35f : (Y.ni.mode == NET_FAILED ? 0.0f : 0.6f));
    const float want_energy = recv ? 1.0f : (ready ? 0.75f : (Y.ni.mode == NET_FAILED ? 0.25f : 0.55f));
    const float k = 1 - expf(-dt * 4);
    Y.speed += (want_speed - Y.speed) * k;
    Y.energy += (want_energy - Y.energy) * k;
    Y.theta += Y.speed * dt * 6.2831853f;
    if (Y.theta > 6.2831853f) {
        Y.theta -= 6.2831853f;
    }
    spring_step(&Y.back_s, dt);
}

static void draw_glyph(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    const bool recv = Y.act.busy;
    const float cx = ox + W / 2.0f, cy = oy + FIELD_Y + (ROWS - 1) * PITCH / 2;
    const float span = 2.2f;                        /* lunghezza di ogni arco (radianti) */
    const float breathe = Y.ni.mode == NET_STARTING ? 0.6f + 0.4f * fsin(Y.now * 3.0f) : 1.0f;
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            const float x = cx + (c - (COLS - 1) / 2.0f) * PITCH, y = cy + (r - (ROWS - 1) / 2.0f) * PITCH;
            const float dx = x - cx, dy = y - cy;
            const float rad = sqrtf(dx * dx + dy * dy);
            float e = 0.08f + 0.05f * fsin(Y.now * 1.7f + c * 0.55f + r * 0.35f);
            const float ring = expf(-((rad - RING_R) * (rad - RING_R)) * (1.0f / 70.0f));
            if (ring > 0.02f) {
                float phi = atan2f(dy, dx) - Y.theta;
                phi -= floorf(phi / 6.2831853f) * 6.2831853f;
                /* due archi opposti: la coda sfuma, la testa e' piena */
                for (int a = 0; a < 2; a++) {
                    float u = phi - a * 3.14159265f;
                    u -= floorf(u / 6.2831853f) * 6.2831853f;
                    if (u < span) {
                        const float t = u / span;
                        e += ring * (0.25f + 0.95f * t * sqrtf(t)) * Y.energy * breathe;
                    }
                }
            }
            /* punte delle frecce: un triangolo di punti davanti alla testa di ogni arco */
            for (int a = 0; a < 2; a++) {
                const float ha = Y.theta + a * 3.14159265f + span + 0.12f;
                const float hx = cx + cosf(ha) * RING_R, hy = cy + sinf(ha) * RING_R;
                const float tx = -sinf(ha), ty = cosf(ha);          /* verso di rotazione */
                const float ddx = x - hx, ddy = y - hy;
                const float along = ddx * tx + ddy * ty, across = fabsf(ddx * cosf(ha) + ddy * sinf(ha));
                /* la punta sporge verso l'esterno dell'anello: una freccia che gira */
                if (along > -6 && along < 14 && across < (14 - along) * 0.7f) {
                    e += (0.6f + 0.4f * (1 - fabsf(along - 4) / 10)) * Y.energy * breathe;
                }
            }
            e = clampf(e, 0, 1);
            const uint16_t hot = recv || Y.ni.mode == NET_STARTING ? acc : C_TEXT;
            gfx_dot(x, y, 2.6f + 7.0f * e, gfx_mix(C_TEXT3, e > 0.55f ? hot : C_TEXT, e), 1);
        }
    }
}

static void fmt_size(char *b, size_t n, uint64_t s)
{
    if (s < 1024 * 1024) {
        snprintf(b, n, "%.0f KB", s / 1024.0);
    } else {
        snprintf(b, n, "%.1f MB", s / (1024.0 * 1024.0));
    }
}

void syncui_draw(float ox, float oy)
{
    Y.back_w = ui_draw_back(ox + M, oy + 30, "SETTINGS", Y.back_s.x, 1);
    gfx_dottext(ox + W - M - 4, oy + 37, 2.0f, 1.6f, "SYNC", C_TEXT2, 1, 0, ALIGN_RIGHT, 1);
    draw_glyph(ox, oy);

    const float y0 = oy + FIELD_Y + (ROWS - 1) * PITCH + 24;
    char line[48];
    switch (Y.ni.mode) {
    case NET_STARTING:
    case NET_OFF:
    case NET_STOPPING:
        gfx_text(ox + W / 2, y0 + 6, &font_label, "STARTING", C_TEXT2, 1, ALIGN_CENTER, 1.2f);
        gfx_dottext(ox + W / 2, y0 + 14, 2.4f, 1.9f, "...", C_TEXT, 1, 0, ALIGN_CENTER, 1);
        return;
    case NET_FAILED:
        gfx_text(ox + W / 2, y0 + 6, &font_label, "NO NETWORK", C_TEXT2, 1, ALIGN_CENTER, 1.2f);
        gfx_text(ox + W / 2, y0 + 30, &font_label, Y.ni.error, C_TEXT, 1, ALIGN_CENTER, 0.6f);
        return;
    default:
        break;
    }
    gfx_text(ox + W / 2, y0 + 6, &font_label, "OPEN IN A BROWSER", C_TEXT2, 1, ALIGN_CENTER, 1.2f);
    gfx_dottext(ox + W / 2, y0 + 14, 2.3f, 1.8f, Y.ni.ip, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
    float y = y0 + 48;
    if (Y.ni.mode == NET_AP) {
        snprintf(line, sizeof(line), "WI-FI  %s", Y.ni.ssid);
        gfx_text(ox + W / 2, y, &font_label, line, C_TEXT, 1, ALIGN_CENTER, 0.6f);
        snprintf(line, sizeof(line), "PASSWORD  %s", Y.ni.pass);
        gfx_text(ox + W / 2, y + 15, &font_label, line, C_TEXT, 1, ALIGN_CENTER, 0.6f);
        y += 15;
    } else if (Y.ni.mode == NET_STA) {
        snprintf(line, sizeof(line), "ON  %.24s", Y.ni.ssid);
        gfx_text(ox + W / 2, y, &font_label, line, C_TEXT, 1, ALIGN_CENTER, 0.6f);
    } else {
#ifdef CONFIG_NUCLEO_EMU_HTTP_PORT
        snprintf(line, sizeof(line), "MAC  127.0.0.1:%d", CONFIG_NUCLEO_EMU_HTTP_PORT);
#else
        snprintf(line, sizeof(line), "EMULATOR NETWORK");
#endif
        gfx_text(ox + W / 2, y, &font_label, line, C_TEXT, 1, ALIGN_CENTER, 0.4f);
    }
    y += 22;
    /* cosa sta succedendo */
    if (Y.act.busy) {
        const float f = Y.act.total ? (float) ((double) Y.act.done / Y.act.total) : 0;
        char nm[22];
        snprintf(nm, sizeof(nm), "%.21s", Y.act.name);
        gfx_text(ox + M + 6, y, &font_label, nm, C_TEXT, 1, ALIGN_LEFT, 0.4f);
        snprintf(line, sizeof(line), "%d%%", (int) (f * 100));
        gfx_text(ox + W - M - 6, y, &font_label, line, ui_accent(), 1, ALIGN_RIGHT, 0.6f);
        gfx_rect(ox + M + 6, y + 6, W - 2 * M - 12, 4, 2, C_TILE2, 1);
        gfx_rect(ox + M + 6, y + 6, fmaxf((W - 2 * M - 12) * f, 4), 4, 2, ui_accent(), 1);
    } else if (Y.act.files || Y.act.deleted) {
        char sz[16];
        fmt_size(sz, sizeof(sz), Y.act.total);
        if (Y.act.files) {
            snprintf(line, sizeof(line), "%lu %s RECEIVED", (unsigned long) Y.act.files, Y.act.files == 1 ? "FILE" : "FILES");
        } else {
            snprintf(line, sizeof(line), "%lu DELETED", (unsigned long) Y.act.deleted);
        }
        gfx_text(ox + W / 2, y, &font_label, line, C_TEXT2, 1, ALIGN_CENTER, 0.4f);
        (void) sz;
    } else {
        const bool connected = Y.act.last_request > 0 && esp_timer_get_time() / 1e6f - Y.act.last_request < 10;
        gfx_text(ox + W / 2, y, &font_label, connected ? "BROWSER CONNECTED" : "WAITING FOR A BROWSER",
                 connected ? ui_accent() : C_TEXT2, 1, ALIGN_CENTER, 0.6f);
    }
}

bool syncui_keyboard(void)
{
    return false;
}

int syncui_touch(int phase, float x, float y)
{
    const bool on_back = y > 24 && y < 30 + 28 + 8 && x < M + Y.back_w + 10;
    if (phase == 0) {
        Y.pressing = on_back;
        if (on_back) {
            spring_params(&Y.back_s, 0.2f, 1.0f);
            spring_to(&Y.back_s, 0.92f);
        }
        return 0;
    }
    if (phase == 1) {
        if (Y.pressing && !on_back) {
            Y.pressing = false;
            spring_params(&Y.back_s, 0.38f, 0.58f);
            spring_to(&Y.back_s, 1);
        }
        return 0;
    }
    const bool back = Y.pressing && phase == 2;
    if (Y.pressing) {
        spring_params(&Y.back_s, 0.38f, 0.58f);
        spring_to(&Y.back_s, 1);
    }
    Y.pressing = false;
    return back ? 1 : 0;
}
