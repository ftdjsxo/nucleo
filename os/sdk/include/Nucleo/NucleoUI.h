/*
 * NucleoUI - l'interfaccia delle app del Nucleo SDK
 *
 * Un albero di viste (NUIView e sottoclassi: NUILabel, NUIButton, NUIImageView, NUIScrollView,
 * NUITableView, NUITextView), controller (NUIViewController) e navigazione (NUINavigationController,
 * con la barra, il tasto indietro e le transizioni del sistema), avvisi, menu contestuali e richieste
 * di testo con la tastiera di sistema. L'app parte da NUIApplicationMain con il suo delegate; il
 * sistema la disegna a ogni frame e le consegna gli eventi del tocco.
 *
 * Una vista si personalizza con le sue proprieta' (colori, raggio, font) o con una sottoclasse: una
 * NUIViewClass con super = la classe di partenza e i metodi da cambiare (draw, touch, tick, layout),
 * che possono chiamare quelli della super.
 *
 * Coordinate: frame rispetto alla vista che contiene; draw riceve il rettangolo sullo schermo.
 * Tutto sul thread principale (NFMainThread): il lavoro lungo va su NFUtilityThread.
 */
#pragma once
#include "NucleoFoundation.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- geometria, colori, font */

typedef struct {
    float x, y, w, h;
} NUIRect;

static inline NUIRect NUIRectMake(float x, float y, float w, float h)
{
    NUIRect r = { x, y, w, h };
    return r;
}

static inline bool NUIRectContains(NUIRect r, float x, float y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

typedef uint16_t NUIColor;                  /* RGB565 */
#define NUIColorRGB(hex) ((NUIColor) (((((hex) >> 16) & 0xF8) << 8) | ((((hex) >> 8) & 0xFC) << 3) | (((hex) & 0xFF) >> 3)))
#define NUIColorClear 0x0001                /* niente sfondo */
#define NUIColorBackground NUIColorRGB(0x000000)
#define NUIColorSecondaryBackground NUIColorRGB(0x161616)
#define NUIColorTertiaryBackground NUIColorRGB(0x262626)
#define NUIColorLabel NUIColorRGB(0xF4F4F4)
#define NUIColorSecondaryLabel NUIColorRGB(0x8E8E8E)
#define NUIColorTertiaryLabel NUIColorRGB(0x3C3C3C)
#define NUIColorRed NUIColorRGB(0xFF4433)
NUIColor NUIColorAccent(void);              /* quello scelto nelle Impostazioni */

typedef enum {
    NUIFontBody,                            /* testo normale */
    NUIFontCaption,                         /* etichette piccole, maiuscole */
    NUIFontTitle,
    NUIFontLargeTitle,
    NUIFontDots,                            /* lettere a punti 5x7, come le intestazioni */
} NUIFont;

typedef enum { NUIAlignLeft, NUIAlignCenter, NUIAlignRight } NUIAlign;

float NUITextWidth(NUIFont font, const char *text);
float NUIScreenWidth(void);
float NUIScreenHeight(void);

/* disegno, per le sottoclassi (coordinate sullo schermo, come il rettangolo di draw) */
void NUIFillRect(NUIRect r, float radius, NUIColor color, float alpha);
void NUIFillCircle(float cx, float cy, float d, NUIColor color, float alpha);
/* y = linea di base (NUIFontDots: bordo alto); max_w > 0: se non sta finisce con "..." */
void NUIDrawText(const char *text, float x, float y, NUIFont font, NUIColor color, NUIAlign align, float max_w);
void NUIDrawIcon(const uint8_t icon[7], float x, float y, float pitch, NUIColor color, float alpha);
void NUIPushClip(NUIRect r);
void NUIPopClip(void);
/* pixel propri: fn riempie buf (righe di stride pixel, l'angolo in alto a sinistra e' (bx0, by0)) per
   l'area (x0, y0)-(x1, y1); con la stessa version e niente sopra che cambia non si richiama */
typedef void (*NUIRasterFn)(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1);
void NUIDrawPixels(NUIRect r, NUIRasterFn fn, void *ctx, uint32_t version);

/* molla per le animazioni, la stessa del sistema: si muove verso target (response: secondi, damping:
   1 senza rimbalzo, meno di 1 con); NUISpringStep a ogni frame, true finche' si muove */
typedef struct {
    float value, velocity, target;
    float response, damping;
} NUISpring;
static inline NUISpring NUISpringMake(float value, float response, float damping)
{
    NUISpring s = { value, 0, value, response, damping };
    return s;
}
bool NUISpringStep(NUISpring *s, float dt);

/* ---------------------------------------------------------------- eventi */

typedef enum {
    NUITouchBegan,
    NUITouchMoved,
    NUITouchEnded,                          /* un tocco breve: e' un tap */
    NUITouchCancelled,                      /* fine di un trascinamento */
} NUITouchPhase;

typedef struct {
    NUITouchPhase phase;
    float x, y;                             /* sullo schermo */
    float vx, vy;                           /* px/s */
    float t;                                /* secondi */
} NUIEvent;

/* ---------------------------------------------------------------- viste */

typedef struct NUIView NUIView;

typedef struct NUIViewClass {
    NFClass base;
    void (*draw)(NUIView *self, NUIRect r);
    bool (*touch)(NUIView *self, const NUIEvent *e);   /* true: preso; false: va alla vista sotto */
    void (*tick)(NUIView *self, float dt);              /* a ogni frame, prima del disegno */
    void (*layout)(NUIView *self);                      /* dopo un cambio di frame o NUIViewSetNeedsLayout */
} NUIViewClass;

struct NUIView {
    NFObject obj;
    NUIRect frame;
    NUIColor backgroundColor;               /* NUIColorClear: niente */
    float cornerRadius;
    float alpha;
    bool hidden;
    bool clipsToBounds;
    bool userInteractionEnabled;
    bool needsLayout;
    int tag;
    void *userData;
    NUIView *superview;
    NUIView **subviews;
    int subviewCount, subviewCap;
};

extern const NUIViewClass kNUIView;

void *NUIViewAlloc(const NUIViewClass *cls, NUIRect frame);
NUIView *NUIViewCreate(NUIRect frame);
void NUIViewAddSubview(NUIView *view, NUIView *sub);           /* la vista tiene un riferimento */
void NUIViewRemoveFromSuperview(NUIView *view);
void NUIViewSetFrame(NUIView *view, NUIRect frame);
void NUIViewSetNeedsLayout(NUIView *view);
NUIRect NUIViewScreenRect(const NUIView *view);
/* i metodi della classe, da chiamare da una sottoclasse ("super") */
void NUIViewDraw(NUIView *view, NUIRect r);
bool NUIViewTouch(NUIView *view, const NUIEvent *e);

/* etichetta */
typedef struct {
    NUIView view;
    char *text;
    NUIFont font;
    NUIColor color;
    NUIAlign align;
    int lines;                              /* 1: una riga con "..."; 0: va a capo quanto serve */
} NUILabel;
extern const NUIViewClass kNUILabel;
NUILabel *NUILabelCreate(NUIRect frame, const char *text);
void NUILabelSetText(NUILabel *l, const char *text);

/* pulsante */
typedef struct NUIButton NUIButton;
typedef void (*NUIButtonAction)(NUIButton *b, void *ctx);
typedef enum { NUIButtonFilled, NUIButtonTinted, NUIButtonPlain } NUIButtonStyle;
struct NUIButton {
    NUIView view;
    char *title;
    const uint8_t *icon;                    /* 7x7 punti, anche insieme al titolo */
    NUIButtonStyle style;
    bool destructive;
    bool enabled;
    NUIButtonAction action;
    void *actionCtx;
    /* del sistema */
    float press, pressV;
    bool down;
};
extern const NUIViewClass kNUIButton;
NUIButton *NUIButtonCreate(NUIRect frame, const char *title, NUIButtonStyle style, NUIButtonAction action, void *ctx);
void NUIButtonSetTitle(NUIButton *b, const char *title);

/*
 * Immagine: un JPEG della scheda ridotto quanto serve per stare in maxWidth x maxHeight e in maxBytes
 * di RAM (RGB565, o 256 colori con la tavolozza dell'immagine quando non basta). La decodifica e'
 * lenta: va fatta su NFUtilityThread (dispatchThen), poi l'immagine si da' alla vista. I pixel sono
 * in un NFData: in background vanno nello swap da soli. E' un NFObject (NFRetain / NFRelease).
 */
typedef struct NUIImage NUIImage;
NUIImage *NUIImageCreateFromJPEG(const char *path, int maxWidth, int maxHeight, size_t maxBytes);
bool NUIImageJPEGSize(const char *path, int *width, int *height);   /* solo l'intestazione: veloce */
int NUIImageWidth(const NUIImage *image);
int NUIImageHeight(const NUIImage *image);

typedef enum { NUIContentFit, NUIContentFill } NUIContentMode;

/* icona a punti, o un'immagine adattata alla vista */
typedef struct {
    NUIView view;
    const uint8_t *icon;
    NUIColor tint;
    float pitch;
    NUIImage *image;                        /* la vista tiene un riferimento */
    NUIContentMode mode;
} NUIImageView;
extern const NUIViewClass kNUIImageView;
NUIImageView *NUIImageViewCreate(NUIRect frame, const uint8_t icon[7]);
void NUIImageViewSetImage(NUIImageView *view, NUIImage *image);

/* vista che scorre: le sottoviste si spostano di contentOffset */
typedef struct NUIScrollView NUIScrollView;
typedef struct {
    void (*didScroll)(NUIScrollView *s, void *ctx);
} NUIScrollViewDelegate;
struct NUIScrollView {
    NUIView view;
    float contentHeight;
    float contentOffset;                    /* in alto: 0 */
    const NUIScrollViewDelegate *scrollDelegate;
    void *scrollCtx;
    /* del sistema */
    uint8_t physics[64];
    int grab;
    float y0, x0;
};
extern const NUIViewClass kNUIScrollView;
NUIScrollView *NUIScrollViewCreate(NUIRect frame);
void NUIScrollViewScrollTo(NUIScrollView *s, float offset, bool animated);

/* tabella: righe da una sorgente dati, scelte e tenute premute in un delegate */
typedef struct NUITableView NUITableView;
typedef enum { NUICellAccessoryNone, NUICellAccessoryChevron, NUICellAccessoryCheck } NUICellAccessory;
typedef struct {
    const char *title;
    const char *subtitle;
    const uint8_t *icon;
    NUIColor iconColor;                     /* 0: quello di sistema */
    NUICellAccessory accessory;
    const char *detail;                     /* testo a destra */
} NUITableCell;
/* cellForRow si chiama quando una riga entra nello schermo: la tabella tiene una copia delle righe
   visibili. Se i dati cambiano: NUITableViewReloadData */
typedef struct {
    int (*numberOfRows)(NUITableView *t, void *ctx);
    void (*cellForRow)(NUITableView *t, int row, NUITableCell *cell, void *ctx);
} NUITableViewDataSource;
typedef struct {
    void (*didSelectRow)(NUITableView *t, int row, void *ctx);
    /* tenuta premuta (per un menu contestuale): y = centro della riga sullo schermo */
    void (*didLongPressRow)(NUITableView *t, int row, float y, void *ctx);
} NUITableViewDelegate;
struct NUITableView {
    NUIScrollView scroll;
    const NUITableViewDataSource *dataSource;
    const NUITableViewDelegate *delegate;
    void *ctx;
    float rowHeight;                        /* 0: 52 */
    float rowGap;
    /* del sistema */
    int rows;
    int pressed;
    float pressScale, pressV, pressT;
    bool held;
    void *cache;                            /* le righe visibili, copiate */
    uint32_t cacheTick;
};
extern const NUIViewClass kNUITableView;
NUITableView *NUITableViewCreate(NUIRect frame, const NUITableViewDataSource *ds, const NUITableViewDelegate *dl,
                                 void *ctx);
void NUITableViewReloadData(NUITableView *t);

/* testo lungo che si legge e si scrive (con la tastiera di sistema) */
typedef struct NUITextView NUITextView;
typedef struct {
    void (*textDidChange)(NUITextView *t, void *ctx);
} NUITextViewDelegate;
struct NUITextView {
    NUIScrollView scroll;
    NFData *text;                           /* il testo (UTF-8, senza zero in fondo): spostabile */
    size_t length;
    size_t cursor;
    bool editable;
    bool monospace;
    const NUITextViewDelegate *delegate;
    void *ctx;
    /* del sistema */
    uint16_t *lineStart;                    /* inizio di ogni riga a capo */
    int lineCount, lineCap;
    bool editing, dirtyLayout;
    float blink;
    uint8_t kbd[128];
    float kbdShow, kbdV;
};
extern const NUIViewClass kNUITextView;
NUITextView *NUITextViewCreate(NUIRect frame);
bool NUITextViewSetText(NUITextView *t, const char *text, size_t length);
bool NUITextViewAppend(NUITextView *t, const char *text, size_t length);  /* in fondo (testo che arriva a pezzi) */
bool NUITextViewLoadFile(NUITextView *t, const char *path, size_t max);   /* false: non si legge o e' troppo */
bool NUITextViewSaveFile(NUITextView *t, const char *path);
void NUITextViewSetEditing(NUITextView *t, bool editing);                 /* tastiera su e giu' */

/* ---------------------------------------------------------------- avvisi, menu, richieste */

/* result: 1 ok, 0 annulla */
void NUIAlertPresent(const char *title, const char *message, const char *ok, const char *cancel, bool destructive,
                     void (*done)(int result, void *ctx), void *ctx);
/* index della voce scelta, -1 chiuso senza scelta; bit i di destructive/disabled: voce i */
void NUIContextMenuPresent(const char *title, const char *const *items, int count, uint32_t destructive,
                           uint32_t disabled, float anchorY, void (*done)(int index, void *ctx), void *ctx);
/* una riga di testo con la tastiera: text NULL se annullato */
void NUIPromptPresent(const char *title, const char *initial, void (*done)(const char *text, void *ctx), void *ctx);
bool NUIOverlayVisible(void);

/* ---------------------------------------------------------------- controller */

typedef struct NUIViewController NUIViewController;
typedef struct NUINavigationController NUINavigationController;

typedef struct NUIViewControllerClass {
    NFClass base;
    void (*loadView)(NUIViewController *vc);            /* crea vc->view (di base: una vista vuota) */
    void (*viewDidLoad)(NUIViewController *vc);
    void (*viewWillAppear)(NUIViewController *vc);
    void (*viewDidAppear)(NUIViewController *vc);
    void (*viewWillDisappear)(NUIViewController *vc);
    void (*rightAction)(NUIViewController *vc);         /* il tasto a destra della barra */
    bool (*shouldPop)(NUIViewController *vc);           /* false: resta (per esempio per chiedere di salvare) */
} NUIViewControllerClass;

struct NUIViewController {
    NFObject obj;
    NUIView *view;
    char title[32];
    char rightTitle[16];                    /* "" niente */
    bool rightAccent;
    NUINavigationController *navigationController;
    void *userData;
    bool loaded;
};
extern const NUIViewControllerClass kNUIViewController;
void *NUIViewControllerAlloc(const NUIViewControllerClass *cls);
NUIView *NUIViewControllerView(NUIViewController *vc);        /* la carica se serve */
void NUIViewControllerSetTitle(NUIViewController *vc, const char *title);
void NUIViewControllerSetRightItem(NUIViewController *vc, const char *title, bool accent);

/* pila di controller con la barra in alto e la transizione laterale */
struct NUINavigationController {
    NUIViewController vc;
    NUIViewController *stack[8];
    int depth;
    bool barHidden;
    /* del sistema */
    float anim, animV;
    int animDir;
    NUIViewController *leaving;
    float backW, rightW, backPress, rightPress;
    int barPressed;
};
extern const NUIViewControllerClass kNUINavigationController;
NUINavigationController *NUINavigationControllerCreate(NUIViewController *root);
void NUINavigationPush(NUINavigationController *nav, NUIViewController *vc, bool animated);
void NUINavigationPop(NUINavigationController *nav, bool animated);
/* niente barra: le viste dei controller cominciano da y = 0 (un film a tutto schermo) */
void NUINavigationSetBarHidden(NUINavigationController *nav, bool hidden);
#define NUI_BAR_HEIGHT 44.0f                /* le viste dei controller cominciano qui sotto */

/* ---------------------------------------------------------------- applicazione */

typedef struct {
    /* path: il file con cui l'app e' stata aperta (da File), NULL dalla home */
    void (*didFinishLaunching)(const char *path, void *ctx);
    void (*openFile)(const char *path, void *ctx);      /* gia' aperta, un altro file */
    void (*willResignActive)(void *ctx);
    void (*didEnterBackground)(void *ctx);              /* dopo: il sistema puo' mettere tutto nello swap */
    void (*willEnterForeground)(void *ctx);
    void (*didBecomeActive)(void *ctx);
} NUIApplicationDelegate;

void NUIApplicationMain(const NUIApplicationDelegate *delegate, void *ctx);
void NUIApplicationSetRootViewController(NUIViewController *vc);
void NUIApplicationSetFullscreen(bool fullscreen);     /* senza barra di stato */
void NUIApplicationQuit(void);                           /* chiude e torna alla home */
const char *NUIApplicationBundlePath(void);              /* il .par */

#ifdef __cplusplus
}
#endif
