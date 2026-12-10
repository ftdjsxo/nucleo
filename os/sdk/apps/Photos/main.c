/*
 * Photos - le foto della microSD (Nucleo SDK)
 *
 * La libreria: i JPEG di /sd/photos e della radice. Un tocco apre la foto a tutta pagina; si passa
 * alla precedente e alla successiva trascinando di lato. La decodifica (NUIImage, il TJpgDec della
 * ROM) gira su NFUtilityThread: la UI non aspetta mai, intanto la foto che esce scivola via e al
 * suo posto c'e' un segnaposto. Una foto per volta in RAM; in background va nello swap da sola.
 */
#include <Nucleo/Nucleo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

NUCLEO_APP("Photos", "\x7F\x41\x45\x41\x51\x6B\x7F", "jpg,jpeg", 0, 6 * 1024);

#define PHOTOS 48
#define BUDGET (28 * 1024)              /* RAM per la foto aperta */

static const uint8_t ICON_PIC[7] = { 0x7F, 0x41, 0x45, 0x41, 0x51, 0x6B, 0x7F };

static char s_path[PHOTOS][80];
static uint32_t s_size[PHOTOS];
static int s_n;

static bool add(const char *name, const NFFileInfo *info, void *ctx)
{
    const char *dir = ctx;
    const char *e = NFPathExtension(name);
    if (!info->directory && name[0] != '.' && (!strcasecmp(e, "jpg") || !strcasecmp(e, "jpeg")) && s_n < PHOTOS) {
        s_size[s_n] = info->size;       /* letta qui: la tabella chiede le righe a ogni frame */
        snprintf(s_path[s_n++], sizeof(s_path[0]), "%s/%s", dir, name);
    }
    return s_n < PHOTOS;
}

static void scan(void)
{
    s_n = 0;
    NFFileListDirectory("/sd/photos", add, "/sd/photos");
    NFFileListDirectory("/sd", add, "/sd");
    /* in ordine come in File (con le dimensioni accanto) */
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

/* ---------------------------------------------------------------- visore */

typedef struct {
    NUIViewController vc;
    NUIImageView *image;
    NUILabel *status;
    int index;
    int loading;                        /* la foto che si sta decodificando, -1 nessuna */
    NUISpring slide;                    /* spostamento orizzontale della foto */
    float drag0;
    bool dragging;
    int pending;                        /* dove andare quando la foto e' uscita: -1 niente */
} Viewer;

typedef struct {
    Viewer *v;
    int index;
    NUIImage *image;
} job_t;

static Viewer *s_viewer;

static void set_title(Viewer *v)
{
    char t[24];
    snprintf(t, sizeof(t), "%d of %d", v->index + 1, s_n);
    NUIViewControllerSetTitle(&v->vc, t);
}

static void decode(void *ctx)
{
    job_t *j = ctx;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    /* la qualita' dalla RAM che c'e' (con la musica che suona ce n'e' meno): lascia 6 KB al sistema */
    const size_t avail = NFMemoryAvailable();
    const size_t budget = avail > BUDGET + 6144 ? BUDGET : avail > 10240 ? avail - 6144 : 4096;
    j->image = NUIImageCreateFromJPEG(s_path[j->index], (int) w, (int) h, budget);
}

static void decoded(void *ctx)
{
    job_t *j = ctx;
    Viewer *v = j->v;
    if (s_viewer == v && v->loading == j->index && v->index == j->index) {
        NUIImageViewSetImage(v->image, j->image);
        v->status->view.hidden = j->image != NULL;
        NUILabelSetText(v->status, j->image ? "" : "CAN'T OPEN THIS PHOTO");
        v->loading = -1;
        /* entra dal lato da cui arriva */
        v->slide.value = v->slide.value > 0 ? -60 : v->slide.value < 0 ? 60 : 0;
        v->slide.target = 0;
    }
    NFRelease(j->image);
    free(j);
}

static void load(Viewer *v, int index)
{
    v->index = index;
    set_title(v);
    NUIImageViewSetImage(v->image, NULL);          /* una foto per volta in RAM */
    NUILabelSetText(v->status, "");
    v->status->view.hidden = false;
    job_t *j = malloc(sizeof(job_t));
    if (!j) {
        return;
    }
    j->v = v;
    j->index = index;
    j->image = NULL;
    v->loading = index;
    if (!NFUtilityThread.dispatchThen(decode, decoded, j)) {
        free(j);
        v->loading = -1;
    }
}

/* la vista del visore: trascinamento laterale e molla (sottoclasse di NUIView) */
static void viewer_tick(NUIView *view, float dt)
{
    Viewer *v = view->userData;
    if (!v->dragging) {
        NUISpringStep(&v->slide, dt);
    }
    const float w = NUIScreenWidth();
    NUIRect f = v->image->view.frame;
    f.x = v->slide.value;
    NUIViewSetFrame(&v->image->view, f);
    if (v->pending >= 0 && (v->slide.value <= -w * 0.95f || v->slide.value >= w * 0.95f)) {
        /* la foto e' uscita: arriva l'altra (dallo stesso lato, quando e' pronta) */
        const int next = v->pending;
        v->pending = -1;
        v->slide.value = v->slide.value < 0 ? 1 : -1;
        v->slide.target = v->slide.value;
        v->slide.velocity = 0;
        load(v, next);
    }
}

static bool viewer_touch(NUIView *view, const NUIEvent *e)
{
    Viewer *v = view->userData;
    const float w = NUIScreenWidth();
    if (e->phase == NUITouchBegan) {
        v->dragging = true;
        v->drag0 = e->x - v->slide.value;
        return true;
    }
    if (e->phase == NUITouchMoved) {
        float x = e->x - v->drag0;
        /* agli estremi la foto resiste */
        if ((x > 0 && v->index == 0) || (x < 0 && v->index == s_n - 1)) {
            x *= 0.35f;
        }
        v->slide.value = x;
        return true;
    }
    v->dragging = false;
    const float x = v->slide.value;
    int go = 0;
    if ((x < -w * 0.25f || e->vx < -500) && v->index < s_n - 1) {
        go = 1;
    } else if ((x > w * 0.25f || e->vx > 500) && v->index > 0) {
        go = -1;
    }
    if (go) {
        v->pending = v->index + go;
        v->slide.target = go > 0 ? -w : w;
        v->slide.velocity = e->vx;
    } else {
        v->slide.target = 0;
    }
    return true;
}

static const NUIViewClass ViewerView = {
    { "ViewerView", &kNUIView.base, sizeof(NUIView), NULL, NULL }, NULL, viewer_touch, viewer_tick, NULL,
};

static void viewer_load(NUIViewController *vc)
{
    Viewer *v = (Viewer *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    NUIView *root = NUIViewAlloc(&ViewerView, NUIRectMake(0, 0, w, h));
    root->userData = v;
    root->clipsToBounds = true;
    v->image = NUIImageViewCreate(NUIRectMake(0, 0, w, h), NULL);
    v->image->mode = NUIContentFit;
    v->image->view.userInteractionEnabled = false;
    NUIViewAddSubview(root, &v->image->view);
    NFRelease(v->image);
    v->status = NUILabelCreate(NUIRectMake(0, h / 2 - 10, w, 20), "");
    v->status->font = NUIFontCaption;
    v->status->color = NUIColorSecondaryLabel;
    v->status->align = NUIAlignCenter;
    NUIViewAddSubview(root, &v->status->view);
    NFRelease(v->status);
    vc->view = root;
    v->slide = NUISpringMake(0, 0.32f, 0.9f);
    v->pending = -1;
    s_viewer = v;
    load(v, v->index);
}

static void viewer_dealloc(void *self)
{
    if (s_viewer == self) {
        s_viewer = NULL;
    }
    kNUIViewController.base.dealloc(self);
}

static const NUIViewControllerClass ViewerClass = {
    { "Viewer", &kNUIViewController.base, sizeof(Viewer), NULL, viewer_dealloc },
    viewer_load, NULL, NULL, NULL, NULL, NULL, NULL,
};

static void open_viewer(NUINavigationController *nav, int index, bool animated)
{
    if (index < 0) {
        return;
    }
    Viewer *v = NUIViewControllerAlloc(&ViewerClass);
    if (!v) {
        return;
    }
    v->index = index;
    v->loading = -1;
    NUINavigationPush(nav, &v->vc, animated);
    NFRelease(v);
}

/* ---------------------------------------------------------------- libreria */

typedef struct {
    NUIViewController vc;
    NUITableView *table;
    char sub[24];
} Library;

static int rows(NUITableView *t, void *ctx)
{
    return s_n;
}

static void cell(NUITableView *t, int row, NUITableCell *c, void *ctx)
{
    Library *l = ctx;
    c->title = NFPathName(s_path[row]);
    snprintf(l->sub, sizeof(l->sub), "%u KB", (unsigned) (s_size[row] + 1023) / 1024);
    c->subtitle = l->sub;
    c->icon = ICON_PIC;
    c->iconColor = NUIColorAccent();
    c->accessory = NUICellAccessoryChevron;
}

static void selected(NUITableView *t, int row, void *ctx)
{
    Library *l = ctx;
    open_viewer(l->vc.navigationController, row, true);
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
    NUIViewControllerSetTitle(vc, "Photos");
}

/* la libreria si legge su NFUtilityThread: la UI non aspetta la scheda */
static void scan_job(void *ctx)
{
    (void) ctx;
    scan();
}

static void scan_done(void *ctx)
{
    NUITableViewReloadData(((Library *) ctx)->table);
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
    scan();
    int i = index_of(path);
    if (i < 0 && s_n < PHOTOS) {
        snprintf(s_path[s_n], sizeof(s_path[0]), "%s", path);     /* fuori dalla libreria: la si apre lo stesso */
        i = s_n++;
    }
    while (s_nav->depth > 1) {
        NUINavigationPop(s_nav, false);
    }
    open_viewer(s_nav, i, animated);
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

static const NUIApplicationDelegate APP = {
    .didFinishLaunching = launched,
    .openFile = open_file,
};

void NUIMain(void)
{
    NUIApplicationMain(&APP, NULL);
}
