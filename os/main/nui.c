/*
 * NucleoUI (Nucleo/NucleoUI.h): viste, controller, navigazione, avvisi, menu e richieste di testo
 *
 * L'albero delle viste si disegna a ogni frame con i comandi di gfx (che ridisegnano solo quello che
 * cambia), con le stesse molle e gli stessi colori del resto del sistema. Gli eventi del tocco vanno
 * alla vista piu' in alto sotto il dito che li accetta; una vista che scorre si prende il gesto quando
 * il dito si muove in verticale. Avvisi, menu e richieste stanno in uno strato sopra l'app, gestito
 * dalla shell (ui.c): li possono usare anche le app di sistema.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "font.h"
#include "gfx.h"
#include "kbd.h"
#include "lcd.h"
#include "motion.h"
#include "nk.h"

#define W ((float) LCD_W)
#define H ((float) LCD_H)
#define M 8.0f
#define RED HEX(0xFF4433)
#define HOLD_S 0.45f

/* ---------------------------------------------------------------- colori, font, disegno */

NUIColor NUIColorAccent(void)
{
    return ui_accent();
}

static const font_t *fnt(NUIFont f)
{
    switch (f) {
    case NUIFontCaption: return &font_label;
    case NUIFontTitle: return &font_title;
    case NUIFontLargeTitle: return &font_head;
    default: return &font_body;
    }
}

static float trk(NUIFont f)
{
    return f == NUIFontCaption ? 0.8f : 0;
}

static float line_h(NUIFont f)
{
    return f == NUIFontDots ? 22 : fnt(f)->line_h + 2;
}

/* testo di qualsiasi lunghezza: gfx tiene al massimo 27 caratteri per comando, si va a pezzi */
static float text_long(float x, float y, const font_t *f, const char *s, uint16_t color, int align, float tr)
{
    const size_t n = strlen(s);
    if (n <= 23) {
        return gfx_text(x, y, f, s, color, 1, align, tr);
    }
    char part[24];
    if (align != ALIGN_LEFT) {
        float w = 0;
        for (size_t i = 0; i < n; i += sizeof(part) - 1) {
            snprintf(part, sizeof(part), "%s", s + i);
            w += gfx_text_width(f, part, tr) + (i + sizeof(part) - 1 < n ? tr : 0);
        }
        x -= align == ALIGN_CENTER ? w / 2 : w;
    }
    float adv = 0;
    for (size_t i = 0; i < n; i += sizeof(part) - 1) {
        snprintf(part, sizeof(part), "%s", s + i);
        adv += gfx_text(x + adv, y, f, part, color, 1, ALIGN_LEFT, tr) + tr;
    }
    return adv;
}

float NUITextWidth(NUIFont font, const char *text)
{
    return font == NUIFontDots ? gfx_dottext_width(text, 2.4f) : gfx_text_width(fnt(font), text, trk(font));
}

float NUIScreenWidth(void)
{
    return W;
}

float NUIScreenHeight(void)
{
    return H;
}

void NUIFillRect(NUIRect r, float radius, NUIColor color, float alpha)
{
    gfx_rect(r.x, r.y, r.w, r.h, radius, color, alpha);
}

void NUIFillCircle(float cx, float cy, float d, NUIColor color, float alpha)
{
    gfx_dot(cx, cy, d, color, alpha);
}

void NUIDrawText(const char *text, float x, float y, NUIFont font, NUIColor color, NUIAlign align, float max_w)
{
    if (!text || !*text) {
        return;
    }
    if (font == NUIFontDots) {
        gfx_dottext(x, y, 2.4f, 1.9f, text, color, 1, 0, (int) align, 1);
        return;
    }
    if (max_w > 0 && gfx_text_width(fnt(font), text, trk(font)) > max_w) {
        char b[96];
        snprintf(b, sizeof(b), "%s", text);
        ui_fit(b, sizeof(b), fnt(font), trk(font), max_w);
        text_long(x, y, fnt(font), b, color, (int) align, trk(font));
        return;
    }
    text_long(x, y, fnt(font), text, color, (int) align, trk(font));
}

void NUIDrawIcon(const uint8_t icon[7], float x, float y, float pitch, NUIColor color, float alpha)
{
    gfx_doticon(x, y, pitch, pitch * 0.85f, icon, color, alpha);
}

#define CLIPS 12
static int s_clips[CLIPS][4];
static int s_nclip;

void NUIPushClip(NUIRect r)
{
    int x0, y0, x1, y1;
    gfx_get_clip(&x0, &y0, &x1, &y1);
    if (s_nclip < CLIPS) {
        s_clips[s_nclip][0] = x0;
        s_clips[s_nclip][1] = y0;
        s_clips[s_nclip][2] = x1;
        s_clips[s_nclip][3] = y1;
    }
    s_nclip++;
    const float a = fmaxf(r.x, x0), b = fmaxf(r.y, y0), c = fminf(r.x + r.w, x1), d = fminf(r.y + r.h, y1);
    gfx_clip(a, b, c > a ? c : a, d > b ? d : b);
}

void NUIPopClip(void)
{
    if (s_nclip <= 0) {
        return;
    }
    s_nclip--;
    if (s_nclip < CLIPS) {
        gfx_clip(s_clips[s_nclip][0], s_clips[s_nclip][1], s_clips[s_nclip][2], s_clips[s_nclip][3]);
    }
}

void NUIDrawPixels(NUIRect r, NUIRasterFn fn, void *ctx, uint32_t version)
{
    gfx_custom(r.x, r.y, r.w, r.h, (gfx_custom_fn) fn, ctx, version);
}

/* molla semplice per i campi float delle strutture pubbliche */
static void spring1(float *x, float *v, float target, float response, float damping, float dt)
{
    const float k = (6.2831853f / response) * (6.2831853f / response), c = 12.566371f * damping / response;
    for (float t = dt; t > 0; t -= 1.0f / 240) {
        const float h = t < 1.0f / 240 ? t : 1.0f / 240;
        *v += (-k * (*x - target) - c * *v) * h;
        *x += *v * h;
    }
    if (fabsf(*x - target) < 0.0005f && fabsf(*v) < 0.005f) {
        *x = target;
        *v = 0;
    }
}

bool NUISpringStep(NUISpring *s, float dt)
{
    spring1(&s->value, &s->velocity, s->target, s->response > 0 ? s->response : 0.35f,
            s->damping > 0 ? s->damping : 1, dt);
    return s->value != s->target || s->velocity != 0;
}

/* ---------------------------------------------------------------- viste */

static const NUIViewClass *vclass(const NUIView *v)
{
    return (const NUIViewClass *) v->obj.isa;
}

/* il primo metodo definito risalendo le classi (fino a NUIView) */
#define METHOD(v, m)                                                                                          \
    ({                                                                                                         \
        const NUIViewClass *_c = vclass(v);                                                                    \
        while (_c && !_c->m && _c != &kNUIView) {                                                              \
            _c = (const NUIViewClass *) _c->base.super;                                                         \
        }                                                                                                      \
        _c ? _c->m : NULL;                                                                                     \
    })

static void view_init(void *self)
{
    NUIView *v = self;
    v->alpha = 1;
    v->backgroundColor = NUIColorClear;
    v->userInteractionEnabled = true;
}

static void view_dealloc(void *self)
{
    NUIView *v = self;
    for (int i = 0; i < v->subviewCount; i++) {
        v->subviews[i]->superview = NULL;
        NFRelease(v->subviews[i]);
    }
    nk_free(v->subviews);
}

void NUIViewDraw(NUIView *view, NUIRect r)
{
    if (view->backgroundColor != NUIColorClear) {
        gfx_rect(r.x, r.y, r.w, r.h, view->cornerRadius, view->backgroundColor, 1);
    }
}

bool NUIViewTouch(NUIView *view, const NUIEvent *e)
{
    (void) view;
    (void) e;
    return false;
}

const NUIViewClass kNUIView = {
    { "NUIView", &kNFObject, sizeof(NUIView), view_init, view_dealloc }, NUIViewDraw, NUIViewTouch, NULL, NULL,
};

void *NUIViewAlloc(const NUIViewClass *cls, NUIRect frame)
{
    NUIView *v = NFAlloc(&cls->base);
    if (v) {
        v->frame = frame;
        v->needsLayout = true;
    }
    return v;
}

NUIView *NUIViewCreate(NUIRect frame)
{
    return NUIViewAlloc(&kNUIView, frame);
}

void NUIViewAddSubview(NUIView *view, NUIView *sub)
{
    if (!view || !sub || sub->superview == view) {
        return;
    }
    NFRetain(sub);
    NUIViewRemoveFromSuperview(sub);
    if (view->subviewCount == view->subviewCap) {
        const int cap = view->subviewCap ? view->subviewCap * 2 : 4;
        NUIView **n = nk_realloc(view->subviews, cap * sizeof(NUIView *));
        if (!n) {
            NFRelease(sub);
            return;
        }
        view->subviews = n;
        view->subviewCap = cap;
    }
    view->subviews[view->subviewCount++] = sub;
    sub->superview = view;
}

void NUIViewRemoveFromSuperview(NUIView *view)
{
    NUIView *s = view->superview;
    if (!s) {
        return;
    }
    for (int i = 0; i < s->subviewCount; i++) {
        if (s->subviews[i] == view) {
            memmove(&s->subviews[i], &s->subviews[i + 1], (s->subviewCount - i - 1) * sizeof(NUIView *));
            s->subviewCount--;
            break;
        }
    }
    view->superview = NULL;
    NFRelease(view);
}

void NUIViewSetFrame(NUIView *view, NUIRect frame)
{
    if (memcmp(&view->frame, &frame, sizeof(frame))) {
        view->frame = frame;
        view->needsLayout = true;
    }
}

void NUIViewSetNeedsLayout(NUIView *view)
{
    view->needsLayout = true;
}

static float scroll_offset(const NUIView *v)
{
    return NFIsKindOf(v, &kNUIScrollView.base) ? ((const NUIScrollView *) v)->contentOffset : 0;
}

NUIRect NUIViewScreenRect(const NUIView *view)
{
    NUIRect r = view->frame;
    for (const NUIView *s = view->superview; s; s = s->superview) {
        r.x += s->frame.x;
        r.y += s->frame.y - scroll_offset(s);
    }
    return r;
}

static void draw_tree(NUIView *v, float px, float py)
{
    if (v->hidden || v->alpha <= 0.004f) {
        return;
    }
    if (v->needsLayout) {
        v->needsLayout = false;
        void (*lay)(NUIView *) = METHOD(v, layout);
        if (lay) {
            lay(v);
        }
    }
    const NUIRect r = { px + v->frame.x, py + v->frame.y, v->frame.w, v->frame.h };
    const float la = gfx_get_layer_alpha();
    gfx_layer_alpha(la * v->alpha);
    void (*dr)(NUIView *, NUIRect) = METHOD(v, draw);
    if (dr) {
        dr(v, r);
    }
    if (v->subviewCount) {
        if (v->clipsToBounds) {
            NUIPushClip(r);
        }
        const float oyy = r.y - scroll_offset(v);
        for (int i = 0; i < v->subviewCount; i++) {
            draw_tree(v->subviews[i], r.x, oyy);
        }
        if (v->clipsToBounds) {
            NUIPopClip();
        }
    }
    gfx_layer_alpha(la);
}

static void tick_tree(NUIView *v, float dt)
{
    void (*tk)(NUIView *, float) = METHOD(v, tick);
    if (tk) {
        tk(v, dt);
    }
    for (int i = 0; i < v->subviewCount; i++) {
        tick_tree(v->subviews[i], dt);
    }
}

static NUIView *hit_test(NUIView *v, float px, float py, float x, float y)
{
    if (v->hidden || !v->userInteractionEnabled || v->alpha <= 0.01f) {
        return NULL;
    }
    const NUIRect r = { px + v->frame.x, py + v->frame.y, v->frame.w, v->frame.h };
    if (!NUIRectContains(r, x, y)) {
        return NULL;
    }
    const float oyy = r.y - scroll_offset(v);
    for (int i = v->subviewCount - 1; i >= 0; i--) {
        NUIView *h = hit_test(v->subviews[i], r.x, oyy, x, y);
        if (h) {
            return h;
        }
    }
    return v;
}

static bool deliver(NUIView *v, const NUIEvent *e)
{
    bool (*t)(NUIView *, const NUIEvent *) = METHOD(v, touch);
    return t && t(v, e);
}

/* ---------------------------------------------------------------- etichetta */

static void label_dealloc(void *self)
{
    NUILabel *l = self;
    nk_free(l->text);
    view_dealloc(self);
}

static void label_init(void *self)
{
    view_init(self);
    NUILabel *l = self;
    l->font = NUIFontBody;
    l->color = NUIColorLabel;
    l->lines = 1;
    l->view.userInteractionEnabled = false;
}

/* a capo sulle parole: chiama fn per ogni riga */
static int wrap(const char *s, NUIFont font, float max_w, void (*fn)(const char *line, int n, int i, void *ctx), void *ctx)
{
    int lines = 0;
    char buf[96];
    while (*s) {
        int best = 0, n = 0;
        for (; s[n] && s[n] != '\n' && n < (int) sizeof(buf) - 1; n++) {
            memcpy(buf, s, n + 1);
            buf[n + 1] = 0;
            if (NUITextWidth(font, buf) > max_w && n > 0) {
                break;
            }
            if (s[n] == ' ' || !s[n + 1] || s[n + 1] == '\n') {
                best = n + 1;
            }
        }
        if (!best) {
            best = n ? n : 1;
        }
        if (fn) {
            fn(s, best, lines, ctx);
        }
        lines++;
        s += best;
        while (*s == ' ') {
            s++;
        }
        if (*s == '\n') {
            s++;
        }
    }
    return lines;
}

typedef struct {
    NUILabel *l;
    NUIRect r;
} wrapctx_t;

static void label_line(const char *line, int n, int i, void *ctx)
{
    wrapctx_t *w = ctx;
    char b[96];
    snprintf(b, sizeof(b), "%.*s", n, line);
    const float lh = line_h(w->l->font);
    const float x = w->l->align == NUIAlignCenter ? w->r.x + w->r.w / 2
                    : w->l->align == NUIAlignRight ? w->r.x + w->r.w : w->r.x;
    NUIDrawText(b, x, w->r.y + lh * (i + 1) - 4, w->l->font, w->l->color, w->l->align, 0);
}

static void label_draw(NUIView *self, NUIRect r)
{
    NUIViewDraw(self, r);
    NUILabel *l = (NUILabel *) self;
    if (!l->text) {
        return;
    }
    if (l->lines == 1) {
        const float x = l->align == NUIAlignCenter ? r.x + r.w / 2 : l->align == NUIAlignRight ? r.x + r.w : r.x;
        const float y = l->font == NUIFontDots ? r.y + r.h / 2 - 8 : r.y + r.h / 2 + line_h(l->font) * 0.32f;
        NUIDrawText(l->text, x, y, l->font, l->color, l->align, r.w);
        return;
    }
    wrapctx_t w = { l, r };
    wrap(l->text, l->font, r.w, label_line, &w);
}

const NUIViewClass kNUILabel = {
    { "NUILabel", &kNUIView.base, sizeof(NUILabel), label_init, label_dealloc }, label_draw, NULL, NULL, NULL,
};

static char *dupstr(const char *s)
{
    if (!s) {
        return NULL;
    }
    const size_t n = strlen(s) + 1;
    char *d = nk_malloc(n);
    if (d) {
        memcpy(d, s, n);
    }
    return d;
}

NUILabel *NUILabelCreate(NUIRect frame, const char *text)
{
    NUILabel *l = NUIViewAlloc(&kNUILabel, frame);
    if (l) {
        l->text = dupstr(text);
    }
    return l;
}

void NUILabelSetText(NUILabel *l, const char *text)
{
    if (l->text && text && !strcmp(l->text, text)) {
        return;
    }
    nk_free(l->text);
    l->text = dupstr(text);
}

/* ---------------------------------------------------------------- pulsante */

static void button_init(void *self)
{
    view_init(self);
    NUIButton *b = self;
    b->enabled = true;
    b->press = 1;
    b->style = NUIButtonFilled;
}

static void button_dealloc(void *self)
{
    nk_free(((NUIButton *) self)->title);
    view_dealloc(self);
}

static void button_draw(NUIView *self, NUIRect r)
{
    NUIButton *b = (NUIButton *) self;
    const float s = b->press;
    const float cx = r.x + r.w / 2, cy = r.y + r.h / 2, w = r.w * s, h = r.h * s;
    NUIColor fill = NUIColorClear, fg = b->destructive ? RED : ui_accent();
    if (b->style == NUIButtonFilled) {
        fill = b->destructive ? RED : ui_accent();
        fg = C_BG;
    } else if (b->style == NUIButtonTinted) {
        fill = C_TILE2;
        fg = b->destructive ? RED : C_TEXT;
    }
    const float la = gfx_get_layer_alpha();
    if (!b->enabled) {
        gfx_layer_alpha(la * 0.4f);
    }
    if (fill != NUIColorClear) {
        gfx_rect(cx - w / 2, cy - h / 2, w, h, fminf(h / 2, self->cornerRadius > 0 ? self->cornerRadius : h / 2), fill, 1);
    }
    float tx = cx;
    if (b->icon) {
        const float iw = 14, gap = b->title ? 6 : 0;
        const float tw = b->title ? gfx_text_width(&font_label, b->title, 1.0f) : 0;
        const float x0 = cx - (iw + gap + tw) / 2;
        gfx_doticon(x0, cy - 7, 2.0f, 1.7f, b->icon, fg, 1);
        tx = x0 + iw + gap + tw / 2;
    }
    if (b->title) {
        gfx_text(tx, cy + 4.5f, &font_label, b->title, fg, 1, ALIGN_CENTER, 1.0f);
    }
    gfx_layer_alpha(la);
}

static bool button_touch(NUIView *self, const NUIEvent *e)
{
    NUIButton *b = (NUIButton *) self;
    if (!b->enabled) {
        return false;
    }
    const NUIRect r = NUIViewScreenRect(self);
    const bool in = NUIRectContains((NUIRect) { r.x - 10, r.y - 10, r.w + 20, r.h + 20 }, e->x, e->y);
    if (e->phase == NUITouchBegan || e->phase == NUITouchMoved) {
        b->down = in;
        return true;
    }
    const bool fire = b->down && in && e->phase == NUITouchEnded;
    b->down = false;
    if (fire && b->action) {
        b->action(b, b->actionCtx);
    }
    return true;
}

static void button_tick(NUIView *self, float dt)
{
    NUIButton *b = (NUIButton *) self;
    spring1(&b->press, &b->pressV, b->down ? 0.93f : 1, b->down ? 0.2f : 0.38f, b->down ? 1.0f : 0.58f, dt);
}

const NUIViewClass kNUIButton = {
    { "NUIButton", &kNUIView.base, sizeof(NUIButton), button_init, button_dealloc }, button_draw, button_touch,
    button_tick, NULL,
};

NUIButton *NUIButtonCreate(NUIRect frame, const char *title, NUIButtonStyle style, NUIButtonAction action, void *ctx)
{
    NUIButton *b = NUIViewAlloc(&kNUIButton, frame);
    if (b) {
        b->title = dupstr(title);
        b->style = style;
        b->action = action;
        b->actionCtx = ctx;
    }
    return b;
}

void NUIButtonSetTitle(NUIButton *b, const char *title)
{
    nk_free(b->title);
    b->title = dupstr(title);
}

/* ---------------------------------------------------------------- immagine */

static void image_init(void *self)
{
    view_init(self);
    NUIImageView *i = self;
    i->tint = NUIColorLabel;
    i->pitch = 2.0f;
    i->view.userInteractionEnabled = false;
}

void nui_image_draw(const NUIImage *im, NUIRect r, int mode);

static void image_dealloc(void *self)
{
    NFRelease(((NUIImageView *) self)->image);
    view_dealloc(self);
}

void NUIImageViewSetImage(NUIImageView *view, NUIImage *image)
{
    if (image) {
        NFRetain(image);
    }
    NFRelease(view->image);
    view->image = image;
}

static void image_draw(NUIView *self, NUIRect r)
{
    NUIViewDraw(self, r);
    NUIImageView *i = (NUIImageView *) self;
    if (i->image) {
        nui_image_draw(i->image, r, i->mode);
    } else if (i->icon) {
        const float s = i->pitch * 6;
        gfx_doticon(r.x + r.w / 2 - s / 2, r.y + r.h / 2 - s / 2, i->pitch, i->pitch * 0.85f, i->icon, i->tint, 1);
    }
}

const NUIViewClass kNUIImageView = {
    { "NUIImageView", &kNUIView.base, sizeof(NUIImageView), image_init, image_dealloc }, image_draw, NULL, NULL, NULL,
};

NUIImageView *NUIImageViewCreate(NUIRect frame, const uint8_t icon[7])
{
    NUIImageView *i = NUIViewAlloc(&kNUIImageView, frame);
    if (i) {
        i->icon = icon;
    }
    return i;
}

/* ---------------------------------------------------------------- vista che scorre */

_Static_assert(sizeof(scroller_t) <= 64, "scroller");
#define PHYS(s) ((scroller_t *) (s)->physics)

static void scroll_init(void *self)
{
    view_init(self);
    NUIScrollView *s = self;
    s->view.clipsToBounds = true;
    scroller_init(PHYS(s), 0, 0);
}

static float scroll_max(const NUIScrollView *s)
{
    return s->contentHeight > s->view.frame.h ? s->contentHeight - s->view.frame.h : 0;
}

static void scroll_tick(NUIView *self, float dt)
{
    NUIScrollView *s = (NUIScrollView *) self;
    scroller_t *p = PHYS(s);
    p->max = scroll_max(s);
    const float before = p->pos;
    scroller_step(p, dt);
    s->contentOffset = p->pos;
    if (p->pos != before && s->scrollDelegate && s->scrollDelegate->didScroll) {
        s->scrollDelegate->didScroll(s, s->scrollCtx);
    }
}

static bool scroll_touch(NUIView *self, const NUIEvent *e)
{
    NUIScrollView *s = (NUIScrollView *) self;
    scroller_t *p = PHYS(s);
    if (e->phase == NUITouchBegan) {
        scroller_grab(p, e->y);
    } else if (e->phase == NUITouchMoved) {
        scroller_drag(p, e->y);
    } else {
        scroller_release(p, e->vy);
    }
    return true;
}

const NUIViewClass kNUIScrollView = {
    { "NUIScrollView", &kNUIView.base, sizeof(NUIScrollView), scroll_init, view_dealloc }, NUIViewDraw, scroll_touch,
    scroll_tick, NULL,
};

NUIScrollView *NUIScrollViewCreate(NUIRect frame)
{
    return NUIViewAlloc(&kNUIScrollView, frame);
}

void NUIScrollViewScrollTo(NUIScrollView *s, float offset, bool animated)
{
    scroller_t *p = PHYS(s);
    p->max = scroll_max(s);
    offset = clampf(offset, 0, p->max);
    if (animated) {
        p->bouncing = true;
        spring_init(&p->bounce, p->pos, 0.35f, 1.0f);
        spring_to(&p->bounce, offset);
        p->vel = 0;
    } else {
        p->pos = offset;
        p->vel = 0;
    }
    s->contentOffset = p->pos;
}

/* ---------------------------------------------------------------- tabella */

static float row_h(const NUITableView *t)
{
    return t->rowHeight > 0 ? t->rowHeight : 52;
}

static float row_gap(const NUITableView *t)
{
    return t->rowGap > 0 ? t->rowGap : 4;
}

static void table_init(void *self)
{
    scroll_init(self);
    NUITableView *t = self;
    t->pressed = -1;
    t->pressScale = 1;
    t->scroll.view.clipsToBounds = true;
}

/* copia delle righe visibili: cellForRow solo per le righe che entrano */
#define CELLS 10
typedef struct {
    int row;
    uint32_t used;
    NUITableCell cell;
    char title[48], sub[40], detail[16];
} cached_t;

static const NUITableCell *table_cell(NUITableView *t, int row)
{
    cached_t *c = t->cache;
    if (!c) {
        c = t->cache = nk_calloc(CELLS, sizeof(cached_t));
        if (!c) {
            return NULL;
        }
        for (int i = 0; i < CELLS; i++) {
            c[i].row = -1;
        }
    }
    int victim = 0;
    for (int i = 0; i < CELLS; i++) {
        if (c[i].row == row) {
            c[i].used = ++t->cacheTick;
            return &c[i].cell;
        }
        if (c[i].used < c[victim].used) {
            victim = i;
        }
    }
    cached_t *e = &c[victim];
    NUITableCell cell = { 0 };
    if (t->dataSource && t->dataSource->cellForRow) {
        t->dataSource->cellForRow(t, row, &cell, t->ctx);
    }
    e->row = row;
    e->used = ++t->cacheTick;
    e->cell = cell;
    snprintf(e->title, sizeof(e->title), "%s", cell.title ? cell.title : "");
    snprintf(e->sub, sizeof(e->sub), "%s", cell.subtitle ? cell.subtitle : "");
    snprintf(e->detail, sizeof(e->detail), "%s", cell.detail ? cell.detail : "");
    e->cell.title = cell.title ? e->title : NULL;
    e->cell.subtitle = cell.subtitle ? e->sub : NULL;
    e->cell.detail = cell.detail ? e->detail : NULL;
    return &e->cell;
}

static void table_dealloc(void *self)
{
    nk_free(((NUITableView *) self)->cache);
    view_dealloc(self);
}

void NUITableViewReloadData(NUITableView *t)
{
    cached_t *c = t->cache;
    for (int i = 0; c && i < CELLS; i++) {
        c[i].row = -1;
    }
    t->rows = t->dataSource && t->dataSource->numberOfRows ? t->dataSource->numberOfRows(t, t->ctx) : 0;
    t->scroll.contentHeight = 8 + t->rows * (row_h(t) + row_gap(t)) + 12;
    t->pressed = -1;
}

static int table_row_at(NUITableView *t, float y)
{
    const NUIRect r = NUIViewScreenRect(&t->scroll.view);
    const float ry = y - r.y + t->scroll.contentOffset - 8;
    if (ry < 0) {
        return -1;
    }
    const int i = (int) (ry / (row_h(t) + row_gap(t)));
    return i < t->rows && ry - i * (row_h(t) + row_gap(t)) < row_h(t) ? i : -1;
}

static void chevron(float x, float y, uint16_t color)
{
    for (int k = -2; k <= 2; k++) {
        gfx_dot(x + (2 - (k < 0 ? -k : k)) * 2.2f, y + k * 2.2f, 2.6f, color, 1);
    }
}

static void table_draw(NUIView *self, NUIRect r)
{
    NUIViewDraw(self, r);
    NUITableView *t = (NUITableView *) self;
    const float rh = row_h(t), gap = row_gap(t);
    NUIPushClip(r);
    const int first = (int) fmaxf(0, (t->scroll.contentOffset - 8) / (rh + gap));
    for (int i = first; i < t->rows; i++) {
        const float y = r.y + 8 + i * (rh + gap) - t->scroll.contentOffset;
        if (y > r.y + r.h) {
            break;
        }
        const NUITableCell *cp = table_cell(t, i);
        if (!cp) {
            break;
        }
        const NUITableCell c = *cp;
        const float sc = i == t->pressed ? t->pressScale : 1;
        const float rw = (r.w - 2 * M) * sc, rhs = rh * sc;
        const float rx = r.x + r.w / 2 - rw / 2;
        gfx_rect(rx, y + rh / 2 - rhs / 2, rw, rhs, 12 * sc, C_TILE, 1);
        float tx = r.x + M + 14;
        if (c.icon) {
            gfx_doticon(r.x + M + 10, y + rh / 2 - 7, 2.0f, 1.7f, c.icon, c.iconColor ? c.iconColor : C_TEXT2, 1);
            tx = r.x + M + 32;
        }
        float right = r.x + r.w - M - 10;
        if (c.accessory == NUICellAccessoryChevron) {
            chevron(r.x + r.w - M - 22, y + rh / 2, C_TEXT2);
            right -= 16;
        } else if (c.accessory == NUICellAccessoryCheck) {
            gfx_dot(r.x + r.w - M - 18, y + rh / 2, 8, ui_accent(), 1);
            right -= 16;
        }
        if (c.detail) {
            const float dw = gfx_text_width(&font_label, c.detail, 0.8f);
            gfx_text(right, y + rh / 2 + 4, &font_label, c.detail, C_TEXT2, 1, ALIGN_RIGHT, 0.8f);
            right -= dw + 8;
        }
        if (c.title) {
            ui_row_text(tx, c.subtitle ? y + rh / 2 - 3 : y + rh / 2 + 5, &font_body, c.title, C_TEXT, 1, right - tx);
        }
        if (c.subtitle) {
            NUIDrawText(c.subtitle, tx, y + rh / 2 + 13, NUIFontCaption, C_TEXT2, NUIAlignLeft, right - tx);
        }
    }
    NUIPopClip();
}

static bool table_touch(NUIView *self, const NUIEvent *e)
{
    NUITableView *t = (NUITableView *) self;
    if (e->phase == NUITouchBegan) {
        t->pressed = table_row_at(t, e->y);
        t->pressT = e->t;
        t->held = false;
        scroll_touch(self, e);
        return true;
    }
    if (e->phase == NUITouchMoved) {
        scroller_t *p = PHYS(&t->scroll);
        if (t->pressed >= 0 && fabsf(e->y - p->grab_finger) > 8) {
            t->pressed = -1;            /* il dito scorre: niente riga */
        }
        if (t->pressed < 0) {
            scroll_touch(self, e);
        }
        return true;
    }
    const int row = t->pressed;
    t->pressed = -1;
    scroll_touch(self, e);
    if (e->phase == NUITouchEnded && row >= 0 && !t->held && t->delegate && t->delegate->didSelectRow) {
        t->delegate->didSelectRow(t, row, t->ctx);
    }
    return true;
}

static float s_now_ui;

static void table_tick(NUIView *self, float dt)
{
    NUITableView *t = (NUITableView *) self;
    scroll_tick(self, dt);
    const bool down = t->pressed >= 0 && !t->held;
    spring1(&t->pressScale, &t->pressV, down ? 0.96f : 1, down ? 0.2f : 0.38f, down ? 1 : 0.58f, dt);
    if (down && s_now_ui - t->pressT >= HOLD_S) {
        t->held = true;
        const NUIRect r = NUIViewScreenRect(self);
        const float y = r.y + 8 + t->pressed * (row_h(t) + row_gap(t)) - t->scroll.contentOffset + row_h(t) / 2;
        const int row = t->pressed;
        t->pressed = -1;
        if (t->delegate && t->delegate->didLongPressRow) {
            t->delegate->didLongPressRow(t, row, y, t->ctx);
        }
    }
}

const NUIViewClass kNUITableView = {
    { "NUITableView", &kNUIScrollView.base, sizeof(NUITableView), table_init, table_dealloc }, table_draw, table_touch,
    table_tick, NULL,
};

NUITableView *NUITableViewCreate(NUIRect frame, const NUITableViewDataSource *ds, const NUITableViewDelegate *dl,
                                 void *ctx)
{
    NUITableView *t = NUIViewAlloc(&kNUITableView, frame);
    if (t) {
        t->dataSource = ds;
        t->delegate = dl;
        t->ctx = ctx;
        NUITableViewReloadData(t);
    }
    return t;
}

/* ---------------------------------------------------------------- testo lungo */

#define TV_PAD 10.0f
#define TV_LH 20.0f
_Static_assert(sizeof(kbd_t) <= 128, "kbd");
static NUITextView *s_responder;        /* la vista che scrive: la tastiera e' sua */

static float glyph_w(char c)
{
    const unsigned u = (uint8_t) c;
    if (u < 32 || u > 126) {
        return font_body.glyphs[0].adv16 / 16.0f;
    }
    return font_body.glyphs[u - 32].adv16 / 16.0f;
}

static const char *tv_bytes(NUITextView *t)
{
    return t->text ? NFDataBytes(t->text) : NULL;
}

/* righe a capo: inizio di ogni riga, sulle parole; dalla riga from (le precedenti non cambiano) */
static void tv_layout_from(NUITextView *t, int from)
{
    t->dirtyLayout = false;
    const char *s = tv_bytes(t);
    const float maxw = t->scroll.view.frame.w - 2 * TV_PAD;
    int n = from > 0 && from < t->lineCount ? from : 0;
    size_t i = n ? t->lineStart[n] : 0;
    for (;;) {
        if (n == t->lineCap) {
            const int cap = t->lineCap ? t->lineCap * 2 : 64;
            uint16_t *ls = nk_realloc(t->lineStart, cap * sizeof(uint16_t));
            if (!ls) {
                break;
            }
            t->lineStart = ls;
            t->lineCap = cap;
        }
        t->lineStart[n++] = (uint16_t) i;
        if (!s || i >= t->length) {
            break;
        }
        float w = 0;
        size_t brk = 0, j = i;
        while (j < t->length && s[j] != '\n') {
            const float g = glyph_w(s[j]);
            if (w + g > maxw && j > i) {
                break;
            }
            w += g;
            if (s[j] == ' ') {
                brk = j + 1;
            }
            j++;
        }
        if (j < t->length && s[j] == '\n') {
            i = j + 1;                  /* a capo: la riga dopo comincia dopo (anche vuota, in fondo) */
        } else if (j < t->length) {
            i = brk > i ? brk : j;      /* troppo lunga: si va a capo sull'ultimo spazio */
        } else {
            break;
        }
    }
    t->lineCount = n;
    t->scroll.contentHeight = TV_PAD * 2 + n * TV_LH;
}

static void tv_layout(NUITextView *t)
{
    tv_layout_from(t, 0);
}

static int tv_line_of(const NUITextView *t, size_t pos)
{
    int lo = 0, hi = t->lineCount - 1;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (t->lineStart[mid] <= pos) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

static size_t tv_line_end(const NUITextView *t, int line)
{
    size_t e = line + 1 < t->lineCount ? t->lineStart[line + 1] : t->length;
    const char *s = ((NUITextView *) t)->text ? NFDataBytes(((NUITextView *) t)->text) : NULL;
    while (s && e > t->lineStart[line] && (s[e - 1] == '\n')) {
        e--;
    }
    return e;
}

static float tv_visible_h(const NUITextView *t)
{
    return t->scroll.view.frame.h - (t->editing ? KBD_H * t->kbdShow : 0);
}

static void tv_reveal_cursor(NUITextView *t)
{
    if (t->dirtyLayout) {
        tv_layout(t);
    }
    const int line = tv_line_of(t, t->cursor);
    const float y = TV_PAD + line * TV_LH, vis = tv_visible_h(t) - TV_LH;
    if (y < t->scroll.contentOffset) {
        NUIScrollViewScrollTo(&t->scroll, y - TV_PAD, true);
    } else if (y + TV_LH > t->scroll.contentOffset + vis) {
        NUIScrollViewScrollTo(&t->scroll, y + TV_LH - vis + TV_PAD, true);
    }
}

static void tv_init(void *self)
{
    scroll_init(self);
    NUITextView *t = self;
    t->editable = true;
    t->dirtyLayout = true;
}

static void tv_dealloc(void *self)
{
    NUITextView *t = self;
    if (s_responder == t) {
        s_responder = NULL;
    }
    NFRelease(t->text);
    nk_free(t->lineStart);
    view_dealloc(self);
}

static void tv_draw(NUIView *self, NUIRect r)
{
    NUIViewDraw(self, r);
    NUITextView *t = (NUITextView *) self;
    if (t->dirtyLayout) {
        tv_layout(t);
    }
    const char *s = tv_bytes(t);
    if (!s && t->length) {
        gfx_text(r.x + r.w / 2, r.y + 60, &font_label, "LOADING", C_TEXT2, 1, ALIGN_CENTER, 1.0f);
        return;
    }
    NUIPushClip((NUIRect) { r.x, r.y, r.w, tv_visible_h(t) });
    const int first = (int) fmaxf(0, (t->scroll.contentOffset - TV_PAD) / TV_LH);
    const int cur_line = t->editing ? tv_line_of(t, t->cursor) : -1;
    char buf[128];
    for (int i = first; i < t->lineCount; i++) {
        const float y = r.y + TV_PAD + i * TV_LH - t->scroll.contentOffset;
        if (y > r.y + r.h) {
            break;
        }
        const size_t a = t->lineStart[i], b = tv_line_end(t, i);
        const int n = (int) (b - a < sizeof(buf) - 1 ? b - a : sizeof(buf) - 1);
        memcpy(buf, s + a, n);
        buf[n] = 0;
        for (int k = 0; k < n; k++) {
            if ((uint8_t) buf[k] < 32 || (uint8_t) buf[k] > 126) {
                buf[k] = buf[k] == '\t' ? ' ' : '?';
            }
        }
        text_long(r.x + TV_PAD, y + 15, &font_body, buf, C_TEXT, ALIGN_LEFT, 0);
        if (t->editing && i == cur_line) {
            float cx = r.x + TV_PAD;
            for (size_t k = a; k < t->cursor; k++) {
                cx += glyph_w(s[k]);
            }
            if (fmodf(t->blink, 1.0f) < 0.6f) {
                gfx_rect(cx, y + 1, 2, 18, 1, ui_accent(), 1);
            }
        }
    }
    NUIPopClip();
}

/* il punto del testo sotto il dito */
static size_t tv_pos_at(NUITextView *t, float x, float y)
{
    const NUIRect r = NUIViewScreenRect(&t->scroll.view);
    const char *s = tv_bytes(t);
    if (!s || !t->lineCount) {
        return 0;
    }
    int line = (int) ((y - r.y - TV_PAD + t->scroll.contentOffset) / TV_LH);
    line = line < 0 ? 0 : line >= t->lineCount ? t->lineCount - 1 : line;
    const size_t a = t->lineStart[line], b = tv_line_end(t, line);
    float cx = r.x + TV_PAD;
    for (size_t k = a; k < b; k++) {
        const float g = glyph_w(s[k]);
        if (x < cx + g / 2) {
            return k;
        }
        cx += g;
    }
    return b;
}

static bool tv_touch(NUIView *self, const NUIEvent *e)
{
    NUITextView *t = (NUITextView *) self;
    scroll_touch(self, e);
    if (e->phase == NUITouchEnded && t->editable) {
        t->cursor = tv_pos_at(t, e->x, e->y);
        t->blink = 0;
        if (!t->editing) {
            NUITextViewSetEditing(t, true);
        }
    }
    return true;
}

static void tv_tick(NUIView *self, float dt)
{
    NUITextView *t = (NUITextView *) self;
    scroll_tick(self, dt);
    t->blink += dt;
    spring1(&t->kbdShow, &t->kbdV, t->editing ? 1 : 0, 0.35f, 1.0f, dt);
}

const NUIViewClass kNUITextView = {
    { "NUITextView", &kNUIScrollView.base, sizeof(NUITextView), tv_init, tv_dealloc }, tv_draw, tv_touch, tv_tick, NULL,
};

NUITextView *NUITextViewCreate(NUIRect frame)
{
    return NUIViewAlloc(&kNUITextView, frame);
}

bool NUITextViewSetText(NUITextView *t, const char *text, size_t length)
{
    NFData *d = NFDataCreate(length);
    if (!d) {
        return false;
    }
    if (length) {
        memcpy(NFDataBytes(d), text, length);
    }
    NFRelease(t->text);
    t->text = d;
    t->length = length;
    t->cursor = 0;
    t->dirtyLayout = true;
    return true;
}

/* in fondo, senza rifare tutte le righe: solo dall'ultima (un testo che arriva a pezzi) */
bool NUITextViewAppend(NUITextView *t, const char *text, size_t length)
{
    if (!length) {
        return true;
    }
    if (!t->text) {
        return NUITextViewSetText(t, text, length);
    }
    if (t->length + length > 65000 || !NFDataSetLength(t->text, t->length + length)) {
        return false;                   /* le righe si contano a 16 bit */
    }
    memcpy((char *) NFDataBytes(t->text) + t->length, text, length);
    t->length += length;
    if (!t->dirtyLayout && t->lineCount > 0) {
        tv_layout_from(t, t->lineCount - 1);
    } else {
        t->dirtyLayout = true;
    }
    return true;
}

bool NUITextViewLoadFile(NUITextView *t, const char *path, size_t max)
{
    NFData *d = NFDataCreateWithContentsOfFile(path, max ? max : 60000);
    if (!d) {
        return false;
    }
    NFRelease(t->text);
    t->text = d;
    t->length = NFDataLength(d);
    t->cursor = 0;
    t->dirtyLayout = true;
    NUIScrollViewScrollTo(&t->scroll, 0, false);
    return true;
}

bool NUITextViewSaveFile(NUITextView *t, const char *path)
{
    if (!t->text) {
        return false;
    }
    NFDataSetLength(t->text, t->length);
    return NFDataWriteToFile(t->text, path);
}

void NUITextViewSetEditing(NUITextView *t, bool editing)
{
    t->editing = editing && t->editable;
    if (t->editing) {
        if (s_responder && s_responder != t) {
            s_responder->editing = false;
        }
        s_responder = t;
        kbd_open((kbd_t *) t->kbd, "", KBD_MAX);
        if (!t->text) {
            NUITextViewSetText(t, "", 0);
        }
        tv_reveal_cursor(t);
    } else if (s_responder == t) {
        s_responder = NULL;
    }
}

static void tv_insert(NUITextView *t, int key)
{
    if (!t->text) {
        return;
    }
    if (key == 0x7F) {
        if (!t->cursor) {
            return;
        }
        char *s = NFDataBytes(t->text);
        if (!s) {
            return;
        }
        memmove(s + t->cursor - 1, s + t->cursor, t->length - t->cursor);
        t->length--;
        t->cursor--;
    } else {
        const char c = key == '\r' ? '\n' : (char) key;
        if (t->length + 1 > nf_data_bytes_size(t->text) && !NFDataSetLength(t->text, t->length + 64)) {
            return;
        }
        char *s = NFDataBytes(t->text);
        if (!s || t->length >= 65000) {
            return;
        }
        memmove(s + t->cursor + 1, s + t->cursor, t->length - t->cursor);
        s[t->cursor] = c;
        t->length++;
        t->cursor++;
    }
    t->blink = 0;
    t->dirtyLayout = true;
    tv_reveal_cursor(t);
    if (t->delegate && t->delegate->textDidChange) {
        t->delegate->textDidChange(t, t->ctx);
    }
}

/* ---------------------------------------------------------------- controller */

static void vc_init(void *self)
{
    (void) self;
}

static void vc_dealloc(void *self)
{
    NUIViewController *vc = self;
    NFRelease(vc->view);
}

static const NUIViewControllerClass *vcclass(const NUIViewController *vc)
{
    return (const NUIViewControllerClass *) vc->obj.isa;
}

#define VMETHOD(vc, m)                                                                                        \
    ({                                                                                                         \
        const NUIViewControllerClass *_c = vcclass(vc);                                                        \
        while (_c && !_c->m && _c != &kNUIViewController) {                                                    \
            _c = (const NUIViewControllerClass *) _c->base.super;                                               \
        }                                                                                                      \
        _c ? _c->m : NULL;                                                                                     \
    })

const NUIViewControllerClass kNUIViewController = {
    { "NUIViewController", &kNFObject, sizeof(NUIViewController), vc_init, vc_dealloc }, NULL, NULL, NULL, NULL, NULL, NULL,
    NULL,
};

void *NUIViewControllerAlloc(const NUIViewControllerClass *cls)
{
    return NFAlloc(&cls->base);
}

NUIView *NUIViewControllerView(NUIViewController *vc)
{
    if (!vc->loaded) {
        vc->loaded = true;
        void (*lv)(NUIViewController *) = VMETHOD(vc, loadView);
        if (lv) {
            lv(vc);
        }
        if (!vc->view) {
            vc->view = NUIViewCreate(NUIRectMake(0, 0, W, H));
        }
        void (*dl)(NUIViewController *) = VMETHOD(vc, viewDidLoad);
        if (dl) {
            dl(vc);
        }
    }
    return vc->view;
}

void NUIViewControllerSetTitle(NUIViewController *vc, const char *title)
{
    snprintf(vc->title, sizeof(vc->title), "%s", title ? title : "");
}

void NUIViewControllerSetRightItem(NUIViewController *vc, const char *title, bool accent)
{
    snprintf(vc->rightTitle, sizeof(vc->rightTitle), "%s", title ? title : "");
    vc->rightAccent = accent;
}

static void vcall(NUIViewController *vc, int which)
{
    void (*f)(NUIViewController *) = NULL;
    switch (which) {
    case 0: f = VMETHOD(vc, viewWillAppear); break;
    case 1: f = VMETHOD(vc, viewDidAppear); break;
    default: f = VMETHOD(vc, viewWillDisappear); break;
    }
    if (f) {
        f(vc);
    }
}

/* ---------------------------------------------------------------- navigazione */

static void nav_dealloc(void *self)
{
    NUINavigationController *n = self;
    for (int i = 0; i < n->depth; i++) {
        NFRelease(n->stack[i]);
    }
    NFRelease(n->leaving);
    vc_dealloc(self);
}

const NUIViewControllerClass kNUINavigationController = {
    { "NUINavigationController", &kNUIViewController.base, sizeof(NUINavigationController), vc_init, nav_dealloc },
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

static void nav_place(NUINavigationController *n, NUIViewController *vc)
{
    NUIView *v = NUIViewControllerView(vc);
    const float top = n->barHidden ? 0 : NUI_BAR_HEIGHT;
    NUIViewSetFrame(v, NUIRectMake(0, top, W, H - top));
}

NUINavigationController *NUINavigationControllerCreate(NUIViewController *root)
{
    NUINavigationController *n = NUIViewControllerAlloc(&kNUINavigationController);
    if (n && root) {
        n->stack[n->depth++] = NFRetain(root);
        root->navigationController = n;
        n->anim = 1;
        nav_place(n, root);
        vcall(root, 0);
        vcall(root, 1);
    }
    return n;
}

void NUINavigationPush(NUINavigationController *n, NUIViewController *vc, bool animated)
{
    if (n->depth >= 8) {
        return;
    }
    NUIViewController *top = n->depth ? n->stack[n->depth - 1] : NULL;
    if (top) {
        vcall(top, 2);
    }
    n->stack[n->depth++] = NFRetain(vc);
    vc->navigationController = n;
    nav_place(n, vc);
    vcall(vc, 0);
    n->animDir = 1;
    n->anim = animated && !ui_reduce_motion() ? 0 : 1;
    n->animV = 0;
    if (n->anim >= 1) {
        vcall(vc, 1);
    }
}

/* barra nascosta (per esempio un film a tutto schermo): le viste dei controller occupano anche il suo posto */
void NUINavigationSetBarHidden(NUINavigationController *n, bool hidden)
{
    if (!n || n->barHidden == hidden) {
        return;
    }
    n->barHidden = hidden;
    for (int i = 0; i < n->depth; i++) {
        nav_place(n, n->stack[i]);
    }
}

void NUINavigationPop(NUINavigationController *n, bool animated)
{
    if (n->depth <= 1) {
        return;
    }
    NUIViewController *vc = n->stack[--n->depth];
    vcall(vc, 2);
    if (vc == (NUIViewController *) s_responder) {
        s_responder = NULL;
    }
    NFRelease(n->leaving);
    n->leaving = vc;                    /* tenuto finche' esce */
    NUIViewController *top = n->stack[n->depth - 1];
    vcall(top, 0);
    n->animDir = -1;
    n->anim = animated && !ui_reduce_motion() ? 0 : 1;
    n->animV = 0;
    if (n->anim >= 1) {
        NFRelease(n->leaving);
        n->leaving = NULL;
        vcall(top, 1);
    }
}

static void nav_tick(NUINavigationController *n, float dt)
{
    if (n->anim < 1) {
        spring1(&n->anim, &n->animV, 1, 0.36f, 1.0f, dt);
        if (n->anim >= 0.999f) {
            n->anim = 1;
            if (n->leaving) {
                NFRelease(n->leaving);
                n->leaving = NULL;
            }
            if (n->depth) {
                vcall(n->stack[n->depth - 1], 1);
            }
        }
    }
    if (n->depth) {
        tick_tree(NUIViewControllerView(n->stack[n->depth - 1]), dt);
    }
    if (n->leaving) {
        tick_tree(NUIViewControllerView(n->leaving), dt);
    }
}

static void upper(char *d, size_t n, const char *s)
{
    size_t i = 0;
    for (; s[i] && i + 1 < n; i++) {
        d[i] = (char) (s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i]);
    }
    d[i] = 0;
}

static void nav_draw(NUINavigationController *n, float ox, float oy)
{
    if (!n->depth) {
        return;
    }
    NUIViewController *top = n->stack[n->depth - 1];
    const float p = n->anim;
    const float e = 1 - (1 - p) * (1 - p);
    NUIViewController *below = n->animDir > 0 ? (n->depth > 1 ? n->stack[n->depth - 2] : NULL) : top;
    NUIViewController *above = n->animDir > 0 ? top : n->leaving;
    if (p < 1 && below && above) {
        /* sotto si sposta un po' e si scurisce, sopra entra (o esce) da destra */
        const float t = n->animDir > 0 ? e : 1 - e;
        const float la = gfx_get_layer_alpha();
        gfx_layer_alpha(la * (1 - 0.6f * t));
        draw_tree(NUIViewControllerView(below), ox - W * 0.3f * t, oy);
        gfx_layer_alpha(la);
        gfx_rect(ox + W * (1 - t), oy, W, H, 0, C_BG, 1);
        draw_tree(NUIViewControllerView(above), ox + W * (1 - t), oy);
    } else {
        draw_tree(NUIViewControllerView(top), ox, oy);
    }
    if (n->barHidden) {
        return;
    }
    /* la barra: indietro col titolo di prima, il titolo, l'azione */
    gfx_rect(ox, oy, W, NUI_BAR_HEIGHT, 0, C_BG, 1);
    if (n->depth > 1) {
        char b[24];
        upper(b, sizeof(b), n->stack[n->depth - 2]->title[0] ? n->stack[n->depth - 2]->title : "BACK");
        n->backW = ui_draw_back(ox + M, oy + 12, b, n->barPressed == 1 ? 0.92f : 1, 1);
    } else {
        n->backW = 0;
    }
    if (top->rightTitle[0]) {
        const float tw = gfx_text_width(&font_label, top->rightTitle, 1.0f);
        n->rightW = tw + 28;
        const float s = n->barPressed == 2 ? 0.92f : 1;
        const float x = ox + W - M - n->rightW, cx = x + n->rightW / 2, cy = oy + 12 + UI_BACK_H / 2;
        gfx_rect(cx - n->rightW * s / 2, cy - UI_BACK_H * s / 2, n->rightW * s, UI_BACK_H * s, UI_BACK_H * s / 2,
                 top->rightAccent ? ui_accent() : C_TILE, 1);
        gfx_text(cx, cy + 4.5f, &font_label, top->rightTitle, top->rightAccent ? C_BG : C_TEXT, 1, ALIGN_CENTER, 1.0f);
    } else {
        n->rightW = 0;
    }
    if (top->title[0]) {
        if (n->depth > 1) {
            const float room = W - 2 * (M + fmaxf(n->backW, n->rightW) + 6);
            NUIDrawText(top->title, ox + W / 2, oy + 32, NUIFontBody, C_TEXT, NUIAlignCenter, room);
        } else {
            char b[24];
            upper(b, sizeof(b), top->title);
            gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, b, C_TEXT2, 1, 0, ALIGN_LEFT, 1);
        }
    }
}

/* ---------------------------------------------------------------- l'app (host) */

static NUIView *s_track;                /* la vista che segue il dito */
static nui_host_t *s_track_host;
static float s_tx0, s_ty0, s_tt0;
static int s_bar_hit;                   /* 1 indietro, 2 azione della barra */

static NUIView *root_view(nui_host_t *h)
{
    if (!h->root) {
        return NULL;
    }
    return NUIViewControllerView(h->root);
}

static bool is_nav(const nui_host_t *h)
{
    return h->root && NFIsKindOf(h->root, &kNUINavigationController.base);
}

void nui_host_frame(nui_host_t *h, float now, float dt)
{
    h->now = now;
    s_now_ui = now;
    if (!h->root) {
        return;
    }
    if (is_nav(h)) {
        nav_tick((NUINavigationController *) h->root, dt);
    } else {
        tick_tree(root_view(h), dt);
    }
    /* tastiera della vista che scrive */
    NUITextView *t = s_responder;
    if (t) {
        const int rep = kbd_frame((kbd_t *) t->kbd, now, dt);
        for (int i = 0; i < rep; i++) {
            tv_insert(t, 0x7F);
        }
    }
}

void nui_host_draw(nui_host_t *h, float ox, float oy)
{
    s_nclip = 0;
    if (!h->root) {
        return;
    }
    if (is_nav(h)) {
        nav_draw((NUINavigationController *) h->root, ox, oy);
    } else {
        draw_tree(root_view(h), ox, oy);
    }
    NUITextView *t = s_responder;
    if (t && t->kbdShow > 0.01f) {
        kbd_draw((const kbd_t *) t->kbd, ox, oy + (1 - t->kbdShow) * (KBD_H + 40));
    }
}

static NUIScrollView *scroll_ancestor(NUIView *v)
{
    for (; v; v = v->superview) {
        if (NFIsKindOf(v, &kNUIScrollView.base)) {
            NUIScrollView *s = (NUIScrollView *) v;
            if (s->contentHeight > s->view.frame.h) {
                return s;
            }
        }
    }
    return NULL;
}

void nui_host_touch(nui_host_t *h, int phase, float x, float y, float vx, float vy)
{
    if (!h->root) {
        return;
    }
    NUIEvent e = { (NUITouchPhase) phase, x, y, vx, vy, h->now };
    /* la tastiera della vista che scrive, in basso */
    NUITextView *t = s_responder;
    if (t && t->kbdShow > 0.5f && (phase == 0 ? y >= H - KBD_H : s_track == NULL && s_bar_hit == 3)) {
        s_bar_hit = 3;
        const int r = kbd_touch((kbd_t *) t->kbd, phase, x, y);
        if (r == KBD_TYPED || r == KBD_DONE) {
            kbd_t *k = (kbd_t *) t->kbd;
            tv_insert(t, r == KBD_DONE ? '\r' : k->key);
            k->len = 0;
            k->text[0] = 0;
        }
        if (phase >= 2) {
            s_bar_hit = 0;
        }
        return;
    }
    NUINavigationController *n = is_nav(h) ? (NUINavigationController *) h->root : NULL;
    if (phase == 0) {
        s_track = NULL;
        s_bar_hit = 0;
        s_tx0 = x;
        s_ty0 = y;
        s_tt0 = h->now;
        if (n && !n->barHidden && y < NUI_BAR_HEIGHT) {
            if (n->depth > 1 && x < M + n->backW + 10) {
                s_bar_hit = 1;
            } else if (n->rightW > 0 && x > W - M - n->rightW - 10) {
                s_bar_hit = 2;
            }
            n->barPressed = s_bar_hit;
            return;
        }
        NUIView *root = n ? NUIViewControllerView(n->stack[n->depth - 1]) : root_view(h);
        if (n && n->anim < 1) {
            return;                     /* durante la transizione niente tocchi */
        }
        for (NUIView *v = root ? hit_test(root, 0, 0, x, y) : NULL; v; v = v->superview) {
            if (deliver(v, &e)) {
                s_track = NFRetain(v);
                s_track_host = h;
                break;
            }
        }
        return;
    }
    if (s_bar_hit && n) {
        if (phase >= 2) {
            n->barPressed = 0;
            const int hit = s_bar_hit;
            s_bar_hit = 0;
            if (phase == 2 && hit == 1) {
                NUIViewController *top = n->stack[n->depth - 1];
                bool (*sp)(NUIViewController *) = VMETHOD(top, shouldPop);
                if (!sp || sp(top)) {
                    NUINavigationPop(n, true);
                }
            } else if (phase == 2 && hit == 2) {
                NUIViewController *top = n->stack[n->depth - 1];
                void (*ra)(NUIViewController *) = VMETHOD(top, rightAction);
                if (ra) {
                    ra(top);
                }
            }
        }
        return;
    }
    if (!s_track) {
        return;
    }
    if (phase == 1 && fabsf(y - s_ty0) > 8 && !NFIsKindOf(s_track, &kNUIScrollView.base)) {
        /* il dito scorre: il gesto passa alla vista che scorre */
        NUIScrollView *s = scroll_ancestor(s_track->superview);
        if (s) {
            const NUIEvent c = { NUITouchCancelled, x, y, 0, 0, h->now };
            deliver(s_track, &c);
            NFRelease(s_track);
            s_track = NFRetain(&s->view);
            const NUIEvent b = { NUITouchBegan, s_tx0, s_ty0, 0, 0, s_tt0 };
            deliver(s_track, &b);
        }
    }
    deliver(s_track, &e);
    if (phase >= 2) {
        NFRelease(s_track);
        s_track = NULL;
    }
}

bool nui_host_keyboard(nui_host_t *h)
{
    (void) h;
    return (s_responder && s_responder->editing) || NUIOverlayVisible();
}

/* un pulsante visibile che arriva nella fascia in fondo (dove parte la chiusura) */
static bool bottom_button(NUIView *v, float y0)
{
    if (!v || v->hidden) {
        return false;
    }
    if (NFIsKindOf(v, &kNUIButton.base)) {
        const NUIRect r = NUIViewScreenRect(v);
        if (r.y + r.h > y0 && r.y < NUIScreenHeight()) {
            return true;
        }
    }
    for (int i = 0; i < v->subviewCount; i++) {
        if (bottom_button(v->subviews[i], y0)) {
            return true;
        }
    }
    return false;
}

bool nui_host_defers_home(nui_host_t *h)
{
    if (nui_host_keyboard(h)) {
        return true;
    }
    NUIView *v = root_view(h);
    if (is_nav(h)) {
        const NUINavigationController *n = (const NUINavigationController *) h->root;
        v = n->depth > 0 ? NUIViewControllerView(n->stack[n->depth - 1]) : v;
    }
    return bottom_button(v, NUIScreenHeight() - 28);
}

/* ---------------------------------------------------------------- strato sopra le app */

enum { OV_NONE, OV_ALERT, OV_MENU, OV_PROMPT };
#define MENU_MAX 10

typedef struct {
    int kind;
    bool shown;
    float open, openV;
    char title[48], message[96];
    char ok[16], cancel[16];
    bool destructive;
    const char *items[MENU_MAX];
    char item_buf[MENU_MAX][24];
    int n;
    uint32_t dmask, xmask;
    float anchor;
    int pressed;
    void (*done_i)(int, void *);
    void (*done_s)(const char *, void *);
    void *ctx;
    nk_proc_t *owner;
    kbd_t kbd;
    float blink;
} ov_t;
static ov_t *s_ov;                      /* allo strato serve RAM solo dal primo avviso */
#define O (*s_ov)

static bool ov_ready(void)
{
    if (!s_ov) {
        s_ov = heap_caps_calloc(1, sizeof(ov_t), MALLOC_CAP_8BIT);
    }
    return s_ov != NULL;
}

bool NUIOverlayVisible(void)
{
    return s_ov && O.kind != OV_NONE && (O.shown || O.open > 0.01f);
}

static bool ov_show(int kind, void *ctx)
{
    if (!ov_ready()) {
        return false;
    }
    O.kind = kind;
    O.shown = true;
    O.open = 0;
    O.openV = 0;
    O.pressed = -1;
    O.ctx = ctx;
    O.owner = nk_current();
    return true;
}

static void ov_finish_i(int v)
{
    O.shown = false;
    void (*f)(int, void *) = O.done_i;
    O.done_i = NULL;
    if (f && (!O.owner || nk_proc_alive(O.owner))) {
        nk_proc_t *prev = nk_set_current(O.owner);
        f(v, O.ctx);
        nk_set_current(prev);
    }
}

static void ov_finish_s(const char *s)
{
    O.shown = false;
    void (*f)(const char *, void *) = O.done_s;
    O.done_s = NULL;
    if (f && (!O.owner || nk_proc_alive(O.owner))) {
        nk_proc_t *prev = nk_set_current(O.owner);
        f(s, O.ctx);
        nk_set_current(prev);
    }
}

void NUIAlertPresent(const char *title, const char *message, const char *ok, const char *cancel, bool destructive,
                     void (*done)(int result, void *ctx), void *ctx)
{
    if (!ov_show(OV_ALERT, ctx)) {
        return;
    }
    snprintf(O.title, sizeof(O.title), "%s", title ? title : "");
    snprintf(O.message, sizeof(O.message), "%s", message ? message : "");
    snprintf(O.ok, sizeof(O.ok), "%s", ok ? ok : "OK");
    snprintf(O.cancel, sizeof(O.cancel), "%s", cancel ? cancel : "");
    O.destructive = destructive;
    O.done_i = done;
}

void NUIContextMenuPresent(const char *title, const char *const *items, int count, uint32_t destructive,
                           uint32_t disabled, float anchorY, void (*done)(int index, void *ctx), void *ctx)
{
    if (!ov_show(OV_MENU, ctx)) {
        return;
    }
    snprintf(O.title, sizeof(O.title), "%s", title ? title : "");
    O.n = count < MENU_MAX ? count : MENU_MAX;
    for (int i = 0; i < O.n; i++) {
        snprintf(O.item_buf[i], sizeof(O.item_buf[i]), "%s", items[i]);
        O.items[i] = O.item_buf[i];
    }
    O.dmask = destructive;
    O.xmask = disabled;
    O.anchor = anchorY;
    O.done_i = done;
}

void NUIPromptPresent(const char *title, const char *initial, void (*done)(const char *text, void *ctx), void *ctx)
{
    if (!ov_show(OV_PROMPT, ctx)) {
        return;
    }
    snprintf(O.title, sizeof(O.title), "%s", title ? title : "");
    kbd_open(&O.kbd, initial ? initial : "", KBD_MAX);
    O.done_s = done;
}

void nui_overlay_dismiss(void)
{
    if (!s_ov) {
        return;
    }
    O.shown = false;
    O.open = 0;
    O.kind = OV_NONE;
    O.done_i = NULL;
    O.done_s = NULL;
}

void nui_overlay_frame(float now, float dt)
{
    nf_tick(now);
    s_now_ui = now;
    if (!s_ov || O.kind == OV_NONE) {
        return;
    }
    spring1(&O.open, &O.openV, O.shown ? 1 : 0, 0.3f, 0.82f, dt);
    if (!O.shown && O.open < 0.01f) {
        O.kind = OV_NONE;
    }
    O.blink += dt;
    if (O.kind == OV_PROMPT && O.shown) {
        kbd_frame(&O.kbd, now, dt);
    }
}

/* menu: vicino all'elemento tenuto premuto; con tante voci le righe si stringono per stare sullo schermo */
#define MW (W - 56)
static float mrow(void)
{
    const float room = H - 36 - (O.title[0] ? 30 : 0);
    return O.n && room / O.n < 42 ? fmaxf(30, room / O.n) : 42;
}
#define MROW mrow()
static float menu_h(void)
{
    return O.n * MROW + (O.title[0] ? 30 : 0);
}

static float menu_top(void)
{
    const float h = menu_h();
    float y = O.anchor + 30;
    if (y + h > H - 20) {
        y = O.anchor - h - 10;
    }
    return clampf(y, 30, H - 20 - h);
}

#define AW (W - 48)
#define AH 150.0f
static void alert_buttons(frect_t *ok, frect_t *cancel, float top)
{
    const float y = top + AH - 54, x0 = W / 2 - AW / 2 + 14, w = AW - 28;
    if (O.cancel[0]) {
        *cancel = (frect_t) { x0, y, (w - 8) / 2, 40 };
        *ok = (frect_t) { x0 + (w + 8) / 2, y, (w - 8) / 2, 40 };
    } else {
        *ok = (frect_t) { x0, y, w, 40 };
        *cancel = (frect_t) { 0, 0, 0, 0 };
    }
}

static float prompt_top(void)
{
    return 40;
}

void nui_overlay_draw(float ox, float oy)
{
    if (!NUIOverlayVisible()) {
        return;
    }
    const float a = clampf(O.open, 0, 1);
    const float la = gfx_get_layer_alpha();
    gfx_rect(ox, oy, W, H, 0, C_BG, 0.6f * a * la);
    gfx_layer_alpha(la * a);
    const float s = 0.92f + 0.08f * O.open;
    if (O.kind == OV_MENU) {
        const float h = menu_h(), top = oy + menu_top(), cx = ox + W / 2, cy = top + h / 2;
        gfx_rect(cx - MW * s / 2, cy - h * s / 2, MW * s, h * s, 16 * s, C_TILE2, 1);
        float y = cy - h * s / 2;
        if (O.title[0]) {
            NUIDrawText(O.title, cx, y + 20 * s, NUIFontCaption, C_TEXT2, NUIAlignCenter, MW - 28);
            y += 30 * s;
        }
        for (int i = 0; i < O.n; i++) {
            const float ry = y + i * MROW * s;
            if (i == O.pressed) {
                gfx_rect(cx - MW * s / 2 + 4, ry + 2, MW * s - 8, MROW * s - 4, 12, C_TILE, 1);
            }
            if (i > 0) {
                gfx_rect(cx - MW * s / 2 + 14, ry, MW * s - 28, 1, 0, C_TILE, 1);
            }
            const uint16_t c = (O.xmask & (1u << i)) ? C_TEXT3 : (O.dmask & (1u << i)) ? RED : C_TEXT;
            gfx_text(cx - MW * s / 2 + 18, ry + MROW * s / 2 + 5, &font_body, O.items[i], c, 1, ALIGN_LEFT, 0);
        }
    } else if (O.kind == OV_ALERT) {
        const float top = oy + H / 2 - AH / 2, cx = ox + W / 2;
        gfx_rect(cx - AW * s / 2, top + AH * (1 - s) / 2, AW * s, AH * s, 20 * s, C_TILE2, 1);
        NUIDrawText(O.title, cx - AW / 2 + 18, top + 32, NUIFontBody, C_TEXT, NUIAlignLeft, AW - 36);
        /* il messaggio in due righe al massimo */
        char l1[64], l2[64];
        const char *m = O.message;
        size_t n = strlen(m), cut = n;
        if (gfx_text_width(&font_label, m, 0.6f) > AW - 36) {
            for (size_t i = 0; i < n && i < sizeof(l1) - 1; i++) {
                if (m[i] == ' ') {
                    char t[64];
                    snprintf(t, sizeof(t), "%.*s", (int) i, m);
                    if (gfx_text_width(&font_label, t, 0.6f) <= AW - 36) {
                        cut = i;
                    }
                }
            }
        }
        snprintf(l1, sizeof(l1), "%.*s", (int) (cut < sizeof(l1) - 1 ? cut : sizeof(l1) - 1), m);
        snprintf(l2, sizeof(l2), "%s", cut < n ? m + cut + 1 : "");
        NUIDrawText(l1, cx - AW / 2 + 18, top + 56, NUIFontCaption, C_TEXT2, NUIAlignLeft, AW - 36);
        NUIDrawText(l2, cx - AW / 2 + 18, top + 72, NUIFontCaption, C_TEXT2, NUIAlignLeft, AW - 36);
        frect_t ok, cancel;
        alert_buttons(&ok, &cancel, top - oy);
        if (O.cancel[0]) {
            const float ps = O.pressed == 0 ? 0.95f : 1;
            gfx_rect(ox + cancel.x + cancel.w * (1 - ps) / 2, oy + cancel.y + cancel.h * (1 - ps) / 2, cancel.w * ps,
                     cancel.h * ps, 20, C_TILE, 1);
            gfx_text(ox + cancel.x + cancel.w / 2, oy + cancel.y + 25, &font_label, O.cancel, C_TEXT, 1, ALIGN_CENTER,
                     1.0f);
        }
        const float ps = O.pressed == 1 ? 0.95f : 1;
        gfx_rect(ox + ok.x + ok.w * (1 - ps) / 2, oy + ok.y + ok.h * (1 - ps) / 2, ok.w * ps, ok.h * ps, 20,
                 O.destructive ? RED : ui_accent(), 1);
        gfx_text(ox + ok.x + ok.w / 2, oy + ok.y + 25, &font_label, O.ok, C_BG, 1, ALIGN_CENTER, 1.0f);
    } else if (O.kind == OV_PROMPT) {
        const float top = oy + prompt_top(), cx = ox + W / 2;
        gfx_rect(cx - AW / 2, top, AW, 120, 20, C_TILE2, 1);
        NUIDrawText(O.title, cx - AW / 2 + 18, top + 28, NUIFontBody, C_TEXT, NUIAlignLeft, AW - 36);
        gfx_rect(cx - AW / 2 + 12, top + 42, AW - 24, 34, 10, C_BG, 1);
        const float tw = gfx_text_width(&font_body, O.kbd.text, 0);
        const float tx = cx - AW / 2 + 22 - fmaxf(0, tw - (AW - 50));
        NUIPushClip((NUIRect) { cx - AW / 2 + 14, top + 42, AW - 28, 34 });
        gfx_text(tx, top + 64, &font_body, O.kbd.text, C_TEXT, 1, ALIGN_LEFT, 0);
        if (fmodf(O.blink, 1.0f) < 0.6f) {
            gfx_rect(tx + tw + 1, top + 49, 2, 20, 1, ui_accent(), 1);
        }
        NUIPopClip();
        gfx_text(cx - AW / 2 + 22, top + 100, &font_label, "CANCEL", O.pressed == 0 ? C_TEXT : C_TEXT2, 1, ALIGN_LEFT,
                 1.0f);
        gfx_text(cx + AW / 2 - 22, top + 100, &font_label, "DONE", ui_accent(), 1, ALIGN_RIGHT, 1.0f);
        kbd_draw(&O.kbd, ox, oy + (1 - clampf(O.open, 0, 1)) * (KBD_H + 40));
    }
    gfx_layer_alpha(la);
}

bool nui_overlay_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    (void) vy;
    if (!NUIOverlayVisible()) {
        return false;
    }
    if (!O.shown) {
        return true;                    /* si sta chiudendo: i tocchi si fermano qui */
    }
    if (O.kind == OV_MENU) {
        const float top = menu_top() + (O.title[0] ? 30 : 0);
        int i = -1;
        if (x >= W / 2 - MW / 2 && x <= W / 2 + MW / 2 && y >= top) {
            i = (int) ((y - top) / MROW);
            i = i < O.n ? i : -1;
        }
        if (phase <= 1) {
            O.pressed = i >= 0 && !(O.xmask & (1u << i)) ? i : -1;
            return true;
        }
        O.pressed = -1;
        if (phase != 2) {
            return true;
        }
        const float mt = menu_top();
        if (y < mt || y > mt + menu_h() || x < W / 2 - MW / 2 || x > W / 2 + MW / 2) {
            ov_finish_i(-1);
        } else if (i >= 0 && !(O.xmask & (1u << i))) {
            ov_finish_i(i);
        }
        return true;
    }
    if (O.kind == OV_ALERT) {
        frect_t ok, cancel;
        alert_buttons(&ok, &cancel, H / 2 - AH / 2);
        const bool in_ok = x >= ok.x && x < ok.x + ok.w && y >= ok.y - 6 && y < ok.y + ok.h + 6;
        const bool in_cancel = O.cancel[0] && x >= cancel.x && x < cancel.x + cancel.w && y >= cancel.y - 6 &&
                               y < cancel.y + cancel.h + 6;
        if (phase <= 1) {
            O.pressed = in_ok ? 1 : in_cancel ? 0 : -1;
            return true;
        }
        O.pressed = -1;
        if (phase == 2 && (in_ok || in_cancel)) {
            ov_finish_i(in_ok ? 1 : 0);
        }
        return true;
    }
    if (O.kind == OV_PROMPT) {
        if (y >= H - KBD_H) {
            if (kbd_touch(&O.kbd, phase, x, y) == KBD_DONE) {
                ov_finish_s(O.kbd.text);
            }
            return true;
        }
        const float top = prompt_top();
        const bool row = y >= top + 82 && y < top + 120;
        if (phase <= 1) {
            O.pressed = row && x < W / 2 ? 0 : row ? 1 : -1;
            return true;
        }
        O.pressed = -1;
        if (phase == 2 && row) {
            if (x < W / 2) {
                ov_finish_s(NULL);
            } else {
                ov_finish_s(O.kbd.text);
            }
        }
        return true;
    }
    return true;
}
