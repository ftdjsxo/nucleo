/*
 * Nucleo - tastiera sullo schermo (vedi kbd.h)
 */
#include <string.h>
#include "font.h"
#include "gfx.h"
#include "apps.h"
#include "kbd.h"
#include "lcd.h"

#define W LCD_W
#define KEY_H   34
#define ROW_P   40                  /* passo fra le righe: 34 di tasto e 6 di aria */
#define TOP     6
#define U       (W / 10.0f)         /* un tasto di lettera */

enum { A_CHAR, A_SHIFT, A_BACK, A_MODE, A_SYM, A_SPACE, A_ENTER };

typedef struct {
    float x, y, w, h;
    char ch;
    uint8_t act;
} key_t;

/* righe di lettere e simboli; la terza ha 7 tasti fra due tasti speciali */
static const char *const ROWS[4][3] = {
    { "qwertyuiop", "asdfghjkl", "zxcvbnm" },
    { "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" },
    { "1234567890", "-/:;()$&@", ".,?!'\"_" },
    { "[]{}#%^*+=", "_\\|~<>`$@", ".,?!'\"/" },
};

static int build(const kbd_t *k, float y0, key_t *out)
{
    int n = 0;
    const char *const *r = ROWS[k->mode];
    /* riga 1: 10 tasti */
    for (int i = 0; r[0][i]; i++) {
        out[n++] = (key_t) { i * U, y0 + TOP, U, KEY_H, r[0][i], A_CHAR };
    }
    /* riga 2: 9 tasti centrati */
    for (int i = 0; r[1][i]; i++) {
        out[n++] = (key_t) { U / 2 + i * U, y0 + TOP + ROW_P, U, KEY_H, r[1][i], A_CHAR };
    }
    /* riga 3: maiuscole (o pagina dei simboli), 7 tasti, cancella */
    const float y2 = y0 + TOP + 2 * ROW_P, side = (W - 7 * U) / 2;
    out[n++] = (key_t) { 0, y2, side, KEY_H, 0, k->mode < 2 ? A_SHIFT : A_SYM };
    for (int i = 0; r[2][i]; i++) {
        out[n++] = (key_t) { side + i * U, y2, U, KEY_H, r[2][i], A_CHAR };
    }
    out[n++] = (key_t) { W - side, y2, side, KEY_H, 0, A_BACK };
    /* riga 4: lettere/numeri, spazio, invio */
    const float y3 = y0 + TOP + 3 * ROW_P;
    out[n++] = (key_t) { 0, y3, 2 * U, KEY_H, 0, A_MODE };
    out[n++] = (key_t) { 2 * U, y3, 6 * U, KEY_H, ' ', A_SPACE };
    out[n++] = (key_t) { 8 * U, y3, 2 * U, KEY_H, 0, A_ENTER };
    return n;
}

void kbd_open(kbd_t *k, const char *initial, int max)
{
    memset(k, 0, sizeof(*k));
    k->max = max > KBD_MAX ? KBD_MAX : max;
    snprintf(k->text, sizeof(k->text), "%s", initial ? initial : "");
    k->len = (int) strlen(k->text);
    k->pressed = -1;
    k->flash = -1;
}

#define REPEAT_DELAY    0.45f           /* come iOS: mezzo secondo, poi una lettera ogni 70 ms */
#define REPEAT_EVERY    0.07f

static void erase(kbd_t *k)
{
    k->key = 0x7F;
    if (k->len > 0) {
        k->text[--k->len] = 0;
    }
    k->flash = k->pressed;
    k->flash_t = k->now;
}

int kbd_frame(kbd_t *k, float now, float dt)
{
    (void) dt;
    k->now = now;
    if (k->pressed < 0 || k->pressed_act != A_BACK) {
        return 0;
    }
    int n = 0;
    if (!k->repeating && now - k->press_t >= REPEAT_DELAY) {
        k->repeating = true;
        k->rep_t = now;
        erase(k);
        n++;
    }
    while (k->repeating && now - k->rep_t >= REPEAT_EVERY && n < 8) {
        k->rep_t += REPEAT_EVERY;
        erase(k);
        n++;
    }
    return n;
}

void kbd_draw(const kbd_t *k, float ox, float oy)
{
    key_t keys[44];
    const int n = build(k, oy + LCD_H - KBD_H, keys);
    const uint16_t acc = ui_accent();
    gfx_rect(ox, oy + LCD_H - KBD_H, W, KBD_H, 0, C_DARK, 1);
    for (int i = 0; i < n; i++) {
        const key_t *t = &keys[i];
        const bool down = i == k->pressed;
        const float glow = i == k->flash ? 1 - (k->now - k->flash_t) / 0.25f : 0;
        const bool special = t->act != A_CHAR && t->act != A_SPACE;
        uint16_t bg = special ? C_TILE : C_TILE2;
        if (t->act == A_ENTER) {
            bg = acc;
        }
        if (down) {
            bg = acc;
        } else if (glow > 0) {
            bg = gfx_mix(bg, acc, glow);
        }
        const float x = ox + t->x + 1.5f, y = t->y + 2, w = t->w - 3, h = t->h - 4;
        gfx_rect(x, y, w, h, 6, bg, 1);
        const float cx = x + w / 2, by = y + h / 2 + 5;
        char s[2] = { t->ch, 0 };
        switch (t->act) {
        case A_CHAR:
            gfx_text(cx, by, &font_body, s, C_TEXT, 1, ALIGN_CENTER, 0);
            break;
        case A_SHIFT: {
            /* freccia in su; piena con le maiuscole, con una barra se bloccate */
            const bool on = k->mode == 1;
            const uint16_t c = on ? C_TEXT : C_TEXT2;
            gfx_tri(cx, y + 9, cx - 7, y + 19, cx + 7, y + 19, c, 1, 0);
            gfx_rect(cx - 3, y + 19, 6, 5, 0, c, 1);
            if (k->caps_lock) {
                gfx_rect(cx - 6, y + 26, 12, 2, 1, c, 1);
            }
            break;
        }
        case A_BACK:
            gfx_text(cx, by - 1, &font_label, "DEL", C_TEXT2, 1, ALIGN_CENTER, 0.6f);
            break;
        case A_SYM:
            gfx_text(cx, by - 1, &font_label, k->mode == 2 ? "#+=" : "123", C_TEXT2, 1, ALIGN_CENTER, 0.6f);
            break;
        case A_MODE:
            gfx_text(cx, by - 1, &font_label, k->mode < 2 ? "123" : "ABC", C_TEXT2, 1, ALIGN_CENTER, 0.8f);
            break;
        case A_SPACE:
            gfx_text(cx, by - 1, &font_label, "SPACE", C_TEXT3, 1, ALIGN_CENTER, 1.2f);
            break;
        case A_ENTER:
            gfx_text(cx, by - 1, &font_label, "OK", C_BG, 1, ALIGN_CENTER, 0.8f);
            break;
        }
    }
}

static int key_at(const kbd_t *k, float x, float y, key_t *keys, int n)
{
    (void) k;
    for (int i = 0; i < n; i++) {
        /* i tasti si toccano: il dito vale per tutto il passo, aria compresa */
        if (x >= keys[i].x && x < keys[i].x + keys[i].w && y >= keys[i].y - 3 && y < keys[i].y + ROW_P - 3) {
            return i;
        }
    }
    return -1;
}

int kbd_touch(kbd_t *k, int phase, float x, float y)
{
    key_t keys[44];
    const int n = build(k, LCD_H - KBD_H, keys);
    const int at = y >= LCD_H - KBD_H ? key_at(k, x, y, keys, n) : -1;
    if (phase == 0 || phase == 1) {
        if (at != k->pressed || phase == 0) {
            k->press_t = k->now;        /* tasto nuovo sotto il dito: la ripetizione riparte da zero */
            k->repeating = false;
            k->pressed_act = at >= 0 ? keys[at].act : 0;
        }
        k->pressed = at;
        return KBD_NONE;
    }
    const int i = k->pressed;
    k->pressed = -1;
    if (k->repeating) {
        k->repeating = false;           /* ha gia' cancellato tenendolo premuto */
        return KBD_NONE;
    }
    if (i < 0 || i != at) {
        return KBD_NONE;
    }
    k->flash = i;
    k->flash_t = k->now;
    const key_t *t = &keys[i];
    switch (t->act) {
    case A_CHAR:
    case A_SPACE:
        k->key = t->ch;
        if (k->len < k->max) {
            k->text[k->len++] = t->ch;
            k->text[k->len] = 0;
        }
        if (k->mode == 1 && !k->caps_lock) {
            k->mode = 0;            /* maiuscola per una lettera sola */
        }
        return KBD_TYPED;
    case A_BACK:
        k->key = 0x7F;
        if (k->len > 0) {
            k->text[--k->len] = 0;
        }
        return KBD_TYPED;
    case A_SHIFT:
        if (k->mode == 1 && !k->caps_lock) {
            k->caps_lock = true;    /* due tocchi: blocca le maiuscole */
        } else if (k->mode == 1) {
            k->caps_lock = false;
            k->mode = 0;
        } else {
            k->mode = 1;
        }
        return KBD_NONE;
    case A_SYM:
        k->mode = k->mode == 2 ? 3 : 2;
        return KBD_NONE;
    case A_MODE:
        k->mode = k->mode < 2 ? 2 : 0;
        k->caps_lock = false;
        return KBD_NONE;
    case A_ENTER:
        k->key = '\r';
        return KBD_DONE;
    }
    return KBD_NONE;
}
