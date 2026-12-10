/*
 * Text - leggere e scrivere file di testo (Nucleo SDK)
 *
 * Dalla home: i documenti della scheda (radice e /sd/documents), "New" per uno nuovo, un tocco lungo
 * per rinominare o eliminare. Da File: il .txt (o .md, .log...) si apre direttamente nell'editor.
 * L'editor e' un NUITextView con la tastiera di sistema: "Edit" (o un tocco sul testo) per scrivere,
 * "Done" per salvare. Uscendo con modifiche chiede; in background salva da solo.
 */
#include <Nucleo/Nucleo.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

NUCLEO_APP("Text", "\x7E\x42\x5A\x42\x5A\x42\x7E", "txt,md,log,csv,json,ini,cfg,conf,yaml", 0,
           10 * 1024);

#define MAX_TEXT (24 * 1024)
#define DOCS_DIR "/sd/documents"

static const uint8_t ICON_PAGE[7] = { 0x7C, 0x46, 0x47, 0x41, 0x5D, 0x41, 0x7F };

static bool is_text(const char *name)
{
    static const char *const EXT[] = { "txt", "md", "log", "csv", "json", "ini", "cfg", "conf", "yaml", "yml" };
    const char *e = NFPathExtension(name);
    for (size_t i = 0; i < sizeof(EXT) / sizeof(EXT[0]); i++) {
        if (!strcasecmp(e, EXT[i])) {
            return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- editor */

typedef struct {
    NUIViewController vc;
    NUITextView *text;
    char path[160];
    bool dirty, failed;
} Editor;

static Editor *s_editor;                /* quello aperto (per il salvataggio in background) */

static bool save(Editor *e)
{
    if (!e->dirty) {
        return true;
    }
    const bool ok = NUITextViewSaveFile(e->text, e->path);
    if (ok) {
        e->dirty = false;
    } else {
        NUIAlertPresent("Not saved", "The card is full or read-only.", "OK", NULL, false, NULL, NULL);
    }
    return ok;
}

static void changed(NUITextView *t, void *ctx)
{
    (void) t;
    ((Editor *) ctx)->dirty = true;
}

static const NUITextViewDelegate TEXT_DELEGATE = { changed };

/* la vista dell'editor: tiene il tasto della barra in pari con la tastiera (sottoclasse di NUIView) */
static void editor_view_tick(NUIView *v, float dt)
{
    (void) dt;
    Editor *e = v->userData;
    if (!e->failed) {
        const bool editing = e->text->editing;
        const char *want = editing ? "DONE" : "EDIT";
        if (strcmp(e->vc.rightTitle, want)) {
            NUIViewControllerSetRightItem(&e->vc, want, editing);
        }
    }
}

static const NUIViewClass EditorView = {
    { "EditorView", &kNUIView.base, sizeof(NUIView), NULL, NULL }, NULL, NULL, editor_view_tick, NULL,
};

static void editor_load(NUIViewController *vc)
{
    Editor *e = (Editor *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    NUIView *v = NUIViewAlloc(&EditorView, NUIRectMake(0, 0, w, h));
    v->userData = e;
    e->text = NUITextViewCreate(NUIRectMake(0, 0, w, h));
    e->text->delegate = &TEXT_DELEGATE;
    e->text->ctx = e;
    NUIViewAddSubview(v, &e->text->scroll.view);
    NFRelease(e->text);                 /* la tiene la vista */
    vc->view = v;
    NUIViewControllerSetTitle(vc, NFPathName(e->path));
    NFFileInfo info;
    if (!NFFileGetInfo(e->path, &info)) {
        NUITextViewSetText(e->text, "", 0);     /* nuovo */
    } else if (info.size > MAX_TEXT || !NUITextViewLoadFile(e->text, e->path, MAX_TEXT)) {
        e->failed = true;
        e->text->editable = false;
        NUITextViewSetText(e->text, "", 0);
        NUIAlertPresent("Can't open", info.size > MAX_TEXT ? "The file is too large for Text." : "The file can't be read.",
                        "OK", NULL, false, NULL, NULL);
    }
}

static void editor_right(NUIViewController *vc)
{
    Editor *e = (Editor *) vc;
    if (e->text->editing) {
        NUITextViewSetEditing(e->text, false);
        save(e);
    } else {
        NUITextViewSetEditing(e->text, true);
    }
}

static void editor_dealloc(void *self)
{
    Editor *e = self;
    if (s_editor == e) {
        s_editor = NULL;
    }
    kNUIViewController.base.dealloc(self);
}

static void ask_done(int result, void *ctx)
{
    Editor *e = ctx;
    if (result == 1 && !save(e)) {
        return;                         /* non salvato: si resta */
    }
    e->dirty = false;
    NUINavigationPop(e->vc.navigationController, true);
}

static bool editor_should_pop(NUIViewController *vc)
{
    Editor *e = (Editor *) vc;
    NUITextViewSetEditing(e->text, false);
    if (!e->dirty) {
        return true;
    }
    NUIAlertPresent("Save changes?", NFPathName(e->path), "SAVE", "DISCARD", false, ask_done, e);
    return false;
}

static const NUIViewControllerClass EditorClass = {
    { "Editor", &kNUIViewController.base, sizeof(Editor), NULL, editor_dealloc },
    editor_load, NULL, NULL, NULL, NULL, editor_right, editor_should_pop,
};

static void open_editor(NUINavigationController *nav, const char *path, bool animated)
{
    Editor *e = NUIViewControllerAlloc(&EditorClass);
    if (!e) {
        return;
    }
    snprintf(e->path, sizeof(e->path), "%s", path);
    s_editor = e;
    NUINavigationPush(nav, &e->vc, animated);
    NFRelease(e);                       /* la pila lo tiene */
}

/* ---------------------------------------------------------------- documenti */

#define DOCS 40
typedef struct {
    NUIViewController vc;
    NUITableView *table;
    char path[DOCS][96];
    uint32_t size[DOCS];
    char sub[24];
    int n, menu;
    bool scanning;
} Docs;

typedef struct {
    Docs *d;
    const char *dir;
} scan_t;

static bool add_doc(const char *name, const NFFileInfo *info, void *ctx)
{
    scan_t *s = ctx;
    if (!info->directory && is_text(name) && name[0] != '.' && s->d->n < DOCS) {
        snprintf(s->d->path[s->d->n], sizeof(s->d->path[0]), "%s/%s", s->dir, name);
        s->d->size[s->d->n] = info->size;
        s->d->n++;
    }
    return s->d->n < DOCS;
}

/* la lettura delle cartelle su NFUtilityThread, poi la tabella sul thread principale */
static void scan_job(void *ctx)
{
    Docs *d = ctx;
    d->n = 0;
    scan_t s = { d, "/sd" };
    NFFileListDirectory("/sd", add_doc, &s);
    s.dir = DOCS_DIR;
    NFFileListDirectory(DOCS_DIR, add_doc, &s);
}

static void scan_done(void *ctx)
{
    Docs *d = ctx;
    d->scanning = false;
    NUITableViewReloadData(d->table);
}

static void docs_scan(Docs *d)
{
    if (!d->scanning) {
        d->scanning = true;
        NFUtilityThread.dispatchThen(scan_job, scan_done, d);
    }
}

static int rows(NUITableView *t, void *ctx)
{
    (void) t;
    return ((Docs *) ctx)->n;
}

static void cell(NUITableView *t, int row, NUITableCell *c, void *ctx)
{
    (void) t;
    Docs *d = ctx;
    c->title = NFPathName(d->path[row]);
    const uint32_t s = d->size[row];
    if (s < 1024) {
        snprintf(d->sub, sizeof(d->sub), "%u B", (unsigned) s);
    } else {
        snprintf(d->sub, sizeof(d->sub), "%.1f KB", s / 1024.0);
    }
    c->subtitle = d->sub;
    c->icon = ICON_PAGE;
    c->accessory = NUICellAccessoryChevron;
}

static void selected(NUITableView *t, int row, void *ctx)
{
    (void) t;
    Docs *d = ctx;
    open_editor(d->vc.navigationController, d->path[row], true);
}

static void rename_done(const char *text, void *ctx)
{
    Docs *d = ctx;
    if (!text || !text[0] || strchr(text, '/') || d->menu < 0) {
        return;
    }
    char to[128], dir[96];
    snprintf(dir, sizeof(dir), "%s", d->path[d->menu]);
    *strrchr(dir, '/') = 0;
    snprintf(to, sizeof(to), "%s/%s", dir, text);
    if (!NFFileMove(d->path[d->menu], to)) {
        NUIAlertPresent("Not renamed", "A file with that name exists.", "OK", NULL, false, NULL, NULL);
    }
    docs_scan(d);
}

static void delete_done(int result, void *ctx)
{
    Docs *d = ctx;
    if (result == 1 && d->menu >= 0) {
        NFFileRemove(d->path[d->menu]);
        docs_scan(d);
    }
}

static void menu_done(int index, void *ctx)
{
    Docs *d = ctx;
    if (index == 0) {
        open_editor(d->vc.navigationController, d->path[d->menu], true);
    } else if (index == 1) {
        NUIPromptPresent("Rename", NFPathName(d->path[d->menu]), rename_done, d);
    } else if (index == 2) {
        NUIAlertPresent("Delete this document?", NFPathName(d->path[d->menu]), "DELETE", "CANCEL", true, delete_done, d);
    }
}

static void held(NUITableView *t, int row, float y, void *ctx)
{
    (void) t;
    Docs *d = ctx;
    d->menu = row;
    static const char *const ITEMS[] = { "Open", "Rename", "Delete" };
    NUIContextMenuPresent(NFPathName(d->path[row]), ITEMS, 3, 1u << 2, 0, y, menu_done, d);
}

static const NUITableViewDataSource DS = { rows, cell };
static const NUITableViewDelegate DL = { selected, held };

static void docs_load(NUIViewController *vc)
{
    Docs *d = (Docs *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    vc->view = NUIViewCreate(NUIRectMake(0, 0, w, h));
    d->table = NUITableViewCreate(NUIRectMake(0, 0, w, h), &DS, &DL, d);
    NUIViewAddSubview(vc->view, &d->table->scroll.view);
    NFRelease(d->table);
    NUIViewControllerSetTitle(vc, "Text");
    NUIViewControllerSetRightItem(vc, "NEW", true);
}

static void docs_appear(NUIViewController *vc)
{
    docs_scan((Docs *) vc);
}

static void new_done(const char *text, void *ctx)
{
    Docs *d = ctx;
    if (!text || !text[0] || strchr(text, '/')) {
        return;
    }
    NFFileMakeDirectory(DOCS_DIR);
    char path[128];
    snprintf(path, sizeof(path), "%s/%s%s", DOCS_DIR, text, strchr(text, '.') ? "" : ".txt");
    if (NFFileExists(path)) {
        NUIAlertPresent("Already there", "A document with that name exists.", "OK", NULL, false, NULL, NULL);
        return;
    }
    open_editor(d->vc.navigationController, path, true);
    if (s_editor) {
        s_editor->dirty = true;         /* il file nasce al primo salvataggio */
    }
}

static void docs_right(NUIViewController *vc)
{
    NUIPromptPresent("New document", "note", new_done, vc);
}

static const NUIViewControllerClass DocsClass = {
    { "Docs", &kNUIViewController.base, sizeof(Docs), NULL, NULL },
    docs_load, NULL, docs_appear, NULL, NULL, docs_right, NULL,
};

/* ---------------------------------------------------------------- applicazione */

static NUINavigationController *s_nav;

static void launched(const char *path, void *ctx)
{
    (void) ctx;
    Docs *docs = NUIViewControllerAlloc(&DocsClass);
    docs->menu = -1;
    s_nav = NUINavigationControllerCreate(&docs->vc);
    NFRelease(docs);
    NUIApplicationSetRootViewController(&s_nav->vc);
    if (path) {
        open_editor(s_nav, path, false);
    }
}

static void open_file(const char *path, void *ctx)
{
    (void) ctx;
    if (s_editor && !strcmp(s_editor->path, path)) {
        return;
    }
    while (s_nav->depth > 1) {
        if (s_editor) {
            save(s_editor);
        }
        NUINavigationPop(s_nav, false);
    }
    open_editor(s_nav, path, false);
}

static void background(void *ctx)
{
    (void) ctx;
    if (s_editor) {
        NUITextViewSetEditing(s_editor->text, false);
        save(s_editor);                 /* come le app di sistema: niente da perdere */
    }
}

static const NUIApplicationDelegate APP = {
    .didFinishLaunching = launched,
    .openFile = open_file,
    .didEnterBackground = background,
};

void NUIMain(void)
{
    NUIApplicationMain(&APP, NULL);
}
