/*
 * Video - i film della microSD (Nucleo SDK)
 *
 * La libreria: gli MP4 di /sd/video e della radice, con durata e misura (lette su NFUtilityThread).
 * Il lettore: il film in alto, il titolo, la barra del tempo (si trascina) e Play/Pausa; un tocco sul
 * film lo ferma o lo fa ripartire. FULL lo mette a tutto schermo di lato (si tiene la scheda girata a
 * sinistra, come sull'S3) senza barra; un tocco torna indietro. Tutto il lavoro pesante e' di
 * NMPlayerView (NucleoMedia): l'app non decodifica niente e in background non tiene fotogrammi.
 */
#include <Nucleo/Nucleo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

NUCLEO_APP("Video", "\x7F\x51\x59\x5D\x59\x51\x7F", "mp4", NFProcessDarkAppearance, 12 * 1024);

#define VIDEOS 32

static const uint8_t ICON_FILM[7] = { 0x7F, 0x51, 0x59, 0x5D, 0x59, 0x51, 0x7F };

static char s_path[VIDEOS][80];
static uint32_t s_size[VIDEOS];
static float s_dur[VIDEOS];             /* secondi, -1 se non si apre */
static int s_n;

static bool add(const char *name, const NFFileInfo *info, void *ctx)
{
    const char *dir = ctx;
    if (!info->directory && name[0] != '.' && !strcasecmp(NFPathExtension(name), "mp4") && s_n < VIDEOS) {
        s_size[s_n] = info->size;
        s_dur[s_n] = 0;
        snprintf(s_path[s_n++], sizeof(s_path[0]), "%s/%s", dir, name);
    }
    return s_n < VIDEOS;
}

static void scan(void)
{
    s_n = 0;
    NFFileListDirectory("/sd/video", add, "/sd/video");
    NFFileListDirectory("/sd", add, "/sd");
    for (int i = 1; i < s_n; i++) {
        for (int j = i; j > 0 && strcasecmp(NFPathName(s_path[j - 1]), NFPathName(s_path[j])) > 0; j--) {
            char t[80];
            memcpy(t, s_path[j], 80);
            memcpy(s_path[j], s_path[j - 1], 80);
            memcpy(s_path[j - 1], t, 80);
            const uint32_t z = s_size[j];
            s_size[j] = s_size[j - 1];
            s_size[j - 1] = z;
        }
    }
    /* le durate: solo le intestazioni di ogni film */
    for (int i = 0; i < s_n; i++) {
        NMMovie *m = NMMovieOpen(s_path[i]);
        s_dur[i] = m ? NMMovieDuration(m) : -1;
        NFRelease(m);
    }
}

static int index_of(const char *path)
{
    for (int i = 0; i < s_n; i++) {
        if (!strcmp(s_path[i], path)) {
            return i;
        }
    }
    return -1;
}

static void fmt_time(char *out, size_t n, float s)
{
    const unsigned t = s < 0 ? 0 : (unsigned) s;
    snprintf(out, n, "%u:%02u", t / 60 % 1000, t % 60);
}

/* ---------------------------------------------------------------- lettore */

typedef struct {
    NUIViewController vc;
    int index;
    NMPlayerView *player;
    NUILabel *title, *status;
    NUIView *bar;
    NUIButton *play;
    NMMovie *pending;
    bool full;
    bool was_playing;
    bool scrubbing;
    float scrub_t;
} Player;

static Player *s_player;

static void update_play(Player *v)
{
    const bool on = NMPlayerViewIsPlaying(v->player);
    if (v->was_playing != on || !v->play->title) {
        v->was_playing = on;
        NUIButtonSetTitle(v->play, on ? "PAUSE" : "PLAY");
    }
}

static void toggle(Player *v)
{
    if (!v->player->movie) {
        return;
    }
    if (NMPlayerViewIsPlaying(v->player)) {
        NMPlayerViewPause(v->player);
    } else {
        NMPlayerViewPlay(v->player);
    }
    update_play(v);
}

static void play_pressed(NUIButton *b, void *ctx)
{
    toggle(ctx);
}

/* in verticale i comandi sotto il film; a tutto schermo solo il film, girato */
static void layout(Player *v)
{
    const NUIRect f = v->vc.view->frame;
    const float w = f.w;
    v->player->landscape = v->full;
    NUIViewSetFrame(&v->player->view, v->full ? NUIRectMake(0, 0, w, f.h) : NUIRectMake(0, 0, w, 136));
    v->title->view.hidden = v->full;
    v->bar->hidden = v->full;
    v->play->view.hidden = v->full;
    v->status->view.hidden = v->full || v->player->movie;
}

static void set_full(Player *v, bool full)
{
    v->full = full;
    NUINavigationSetBarHidden(v->vc.navigationController, full);
    layout(v);
}

static void root_tick(NUIView *view, float dt)
{
    Player *v = view->userData;
    update_play(v);
}

static bool root_touch(NUIView *view, const NUIEvent *e)
{
    Player *v = view->userData;
    if (e->phase != NUITouchEnded) {
        return true;
    }
    if (v->full) {
        set_full(v, false);             /* un tocco: di nuovo in verticale */
    } else if (e->y < v->player->view.frame.h) {
        toggle(v);                      /* sul film: pausa e ripresa */
    }
    return true;
}

static void root_layout(NUIView *view)
{
    layout(view->userData);
}

static const NUIViewClass PlayerRoot = {
    { "PlayerRoot", &kNUIView.base, sizeof(NUIView), NULL, NULL }, NULL, root_touch, root_tick, root_layout,
};

/* la barra del tempo: si tocca o si trascina per spostarsi nel film */
static float bar_value(Player *v)
{
    if (v->scrubbing) {
        return v->scrub_t;
    }
    return NMPlayerViewPosition(v->player);
}

static void bar_draw(NUIView *view, NUIRect r)
{
    Player *v = view->userData;
    const float d = v->player->movie ? NMMovieDuration(v->player->movie) : 0;
    const float t = bar_value(v);
    const float k = d > 0 ? t / d : 0;
    const float y = r.y + 10;
    NUIFillRect(NUIRectMake(r.x, y - 2, r.w, 4), 2, NUIColorTertiaryBackground, 1);
    NUIFillRect(NUIRectMake(r.x, y - 2, r.w * k, 4), 2, NUIColorAccent(), 1);
    NUIFillCircle(r.x + r.w * k, y, v->scrubbing ? 16 : 11, NUIColorRGB(0xF4F4F4), 1);
    char a[12], b[12];
    fmt_time(a, sizeof(a), t);
    b[0] = '-';
    fmt_time(b + 1, sizeof(b) - 1, d - t);
    NUIDrawText(a, r.x, r.y + 34, NUIFontCaption, NUIColorSecondaryLabel, NUIAlignLeft, 0);
    NUIDrawText(b, r.x + r.w, r.y + 34, NUIFontCaption, NUIColorSecondaryLabel, NUIAlignRight, 0);
}

static bool bar_touch(NUIView *view, const NUIEvent *e)
{
    Player *v = view->userData;
    if (!v->player->movie) {
        return true;
    }
    const float d = NMMovieDuration(v->player->movie);
    float k = (e->x - view->frame.x) / view->frame.w;
    k = k < 0 ? 0 : k > 1 ? 1 : k;
    v->scrub_t = k * d;
    if (e->phase == NUITouchBegan || e->phase == NUITouchMoved) {
        v->scrubbing = true;
        NMPlayerViewSeek(v->player, v->scrub_t);    /* il fotogramma segue il dito */
        return true;
    }
    v->scrubbing = false;
    NMPlayerViewSeek(v->player, v->scrub_t);
    return true;
}

static const NUIViewClass TimeBar = {
    { "TimeBar", &kNUIView.base, sizeof(NUIView), NULL, NULL }, bar_draw, bar_touch, NULL, NULL,
};

static void finished(NMPlayerView *p, void *ctx)
{
    Player *v = ctx;
    if (v->full) {
        set_full(v, false);
    }
    update_play(v);
}

static const NMPlayerViewDelegate PLAYER_DL = { finished };

/* il film si apre su NFUtilityThread: legge le intestazioni dalla scheda */
static void open_job(void *ctx)
{
    Player *v = ctx;
    v->pending = NMMovieOpen(s_path[v->index]);
}

static void open_done(void *ctx)
{
    Player *v = ctx;
    if (s_player == v) {
        NMPlayerViewSetMovie(v->player, v->pending);
        if (v->pending) {
            NMPlayerViewPlay(v->player);
        } else {
            NUILabelSetText(v->status, "CAN'T PLAY THIS VIDEO");
        }
        layout(v);
    }
    NFRelease(v->pending);
    v->pending = NULL;
    NFRelease(v);
}

static void player_load(NUIViewController *vc)
{
    Player *v = (Player *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    NUIView *root = NUIViewAlloc(&PlayerRoot, NUIRectMake(0, 0, w, h));
    root->userData = v;
    root->backgroundColor = NUIColorRGB(0x000000);
    vc->view = root;

    v->player = NMPlayerViewCreate(NUIRectMake(0, 0, w, 136));
    v->player->delegate = &PLAYER_DL;
    v->player->ctx = v;
    NUIViewAddSubview(root, &v->player->view);
    NFRelease(v->player);

    v->status = NUILabelCreate(NUIRectMake(0, 58, w, 20), "");
    v->status->font = NUIFontCaption;
    v->status->color = NUIColorSecondaryLabel;
    v->status->align = NUIAlignCenter;
    v->status->view.userInteractionEnabled = false;
    NUIViewAddSubview(root, &v->status->view);
    NFRelease(v->status);

    char name[48];
    snprintf(name, sizeof(name), "%s", NFPathName(s_path[v->index]));
    char *dot = strrchr(name, '.');
    if (dot) {
        *dot = 0;
    }
    v->title = NUILabelCreate(NUIRectMake(16, 148, w - 32, 24), name);
    v->title->view.userInteractionEnabled = false;
    NUIViewAddSubview(root, &v->title->view);
    NFRelease(v->title);

    v->bar = NUIViewAlloc(&TimeBar, NUIRectMake(20, 180, w - 40, 40));
    v->bar->userData = v;
    NUIViewAddSubview(root, v->bar);
    NFRelease(v->bar);

    v->play = NUIButtonCreate(NUIRectMake(w / 2 - 56, 226, 112, 40), "PLAY", NUIButtonFilled, play_pressed, v);
    NUIViewAddSubview(root, &v->play->view);
    NFRelease(v->play);

    NUIViewControllerSetTitle(vc, "Video");
    NUIViewControllerSetRightItem(vc, "FULL", false);
    s_player = v;
    layout(v);
    NFRetain(v);                        /* fino all'apertura del film */
    if (!NFUtilityThread.dispatchThen(open_job, open_done, v)) {
        NFRelease(v);
    }
}

static void player_right(NUIViewController *vc)
{
    Player *v = (Player *) vc;
    if (v->player->movie) {
        set_full(v, true);
    }
}

static void player_disappear(NUIViewController *vc)
{
    Player *v = (Player *) vc;
    NMPlayerViewPause(v->player);
    if (v->full) {
        set_full(v, false);
    }
}

static void player_dealloc(void *self)
{
    if (s_player == self) {
        s_player = NULL;
    }
    kNUIViewController.base.dealloc(self);
}

static const NUIViewControllerClass PlayerClass = {
    { "Player", &kNUIViewController.base, sizeof(Player), NULL, player_dealloc },
    player_load, NULL, NULL, NULL, player_disappear, player_right, NULL,
};

static void open_player(NUINavigationController *nav, int index, bool animated)
{
    if (index < 0) {
        return;
    }
    Player *v = NUIViewControllerAlloc(&PlayerClass);
    if (!v) {
        return;
    }
    v->index = index;
    NUINavigationPush(nav, &v->vc, animated);
    NFRelease(v);
}

/* ---------------------------------------------------------------- libreria */

typedef struct {
    NUIViewController vc;
    NUITableView *table;
    NUILabel *empty;
    char sub[32];
} Library;

static int rows(NUITableView *t, void *ctx)
{
    return s_n;
}

static void cell(NUITableView *t, int row, NUITableCell *c, void *ctx)
{
    Library *l = ctx;
    static char title[48];
    snprintf(title, sizeof(title), "%s", NFPathName(s_path[row]));
    char *dot = strrchr(title, '.');
    if (dot) {
        *dot = 0;
    }
    c->title = title;
    const unsigned kb = (unsigned) ((s_size[row] + 1023) / 1024);
    char d[12];
    if (s_dur[row] > 0) {
        fmt_time(d, sizeof(d), s_dur[row]);
    } else {
        snprintf(d, sizeof(d), "%s", s_dur[row] < 0 ? "?" : "...");
    }
    if (kb >= 1024) {
        snprintf(l->sub, sizeof(l->sub), "%s  %u.%u MB", d, kb / 1024, (kb % 1024) * 10 / 1024);
    } else {
        snprintf(l->sub, sizeof(l->sub), "%s  %u KB", d, kb);
    }
    c->subtitle = l->sub;
    c->icon = ICON_FILM;
    c->iconColor = NUIColorAccent();
    c->accessory = NUICellAccessoryChevron;
}

static void selected(NUITableView *t, int row, void *ctx)
{
    Library *l = ctx;
    open_player(l->vc.navigationController, row, true);
}

static const NUITableViewDataSource DS = { rows, cell };
static const NUITableViewDelegate DL = { selected, NULL };

static void library_load(NUIViewController *vc)
{
    Library *l = (Library *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    vc->view = NUIViewCreate(NUIRectMake(0, 0, w, h));
    l->table = NUITableViewCreate(NUIRectMake(0, 0, w, h), &DS, &DL, l);
    NUIViewAddSubview(vc->view, &l->table->scroll.view);
    NFRelease(l->table);
    l->empty = NUILabelCreate(NUIRectMake(0, h / 2 - 20, w, 20), "READING...");
    l->empty->font = NUIFontCaption;
    l->empty->color = NUIColorSecondaryLabel;
    l->empty->align = NUIAlignCenter;
    l->empty->view.userInteractionEnabled = false;
    NUIViewAddSubview(vc->view, &l->empty->view);
    NFRelease(l->empty);
    NUIViewControllerSetTitle(vc, "Video");
}

static void scan_job(void *ctx)
{
    (void) ctx;
    scan();
}

static void scan_done(void *ctx)
{
    Library *l = ctx;
    NUILabelSetText(l->empty, s_n ? "" : "COPY .MP4 FILES TO /VIDEO");
    l->empty->view.hidden = s_n > 0;
    NUITableViewReloadData(l->table);
}

static void library_load_done(NUIViewController *vc)
{
    NFUtilityThread.dispatchThen(scan_job, scan_done, vc);
}

static const NUIViewControllerClass LibraryClass = {
    { "Library", &kNUIViewController.base, sizeof(Library), NULL, NULL },
    library_load, library_load_done, NULL, NULL, NULL, NULL, NULL,
};

/* ---------------------------------------------------------------- applicazione */

static NUINavigationController *s_nav;

static void open_path(const char *path, bool animated)
{
    int i = index_of(path);
    if (i < 0) {
        if (s_n >= VIDEOS) {
            s_n = VIDEOS - 1;
        }
        snprintf(s_path[s_n], sizeof(s_path[0]), "%s", path);     /* fuori dalla libreria: si apre lo stesso */
        s_dur[s_n] = 0;
        s_size[s_n] = 0;
        i = s_n++;
    }
    while (s_nav->depth > 1) {
        NUINavigationPop(s_nav, false);
    }
    open_player(s_nav, i, animated);
}

static void launched(const char *path, void *ctx)
{
    Library *l = NUIViewControllerAlloc(&LibraryClass);
    s_nav = NUINavigationControllerCreate(&l->vc);
    NFRelease(l);
    NUIApplicationSetRootViewController(&s_nav->vc);
    if (path) {
        open_path(path, false);
    }
}

static void open_file(const char *path, void *ctx)
{
    open_path(path, false);
}

static void resign(void *ctx)
{
    if (s_player) {
        NMPlayerViewPause(s_player->player);
    }
}

static const NUIApplicationDelegate APP = {
    .didFinishLaunching = launched,
    .openFile = open_file,
    .willResignActive = resign,
};

void NUIMain(void)
{
    NUIApplicationMain(&APP, NULL);
}
