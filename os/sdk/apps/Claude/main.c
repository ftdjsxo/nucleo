/*
 * Claude - chattare con Claude dalla scheda (Nucleo SDK)
 *
 * Accesso: una chiave API della Claude Console (platform.claude.com, un account della Console: l'uso e'
 * fatturato li', a parte dai piani di claude.ai). Si incolla dal telefono (NFWebFormPresent: una pagina
 * sul dispositivo) o si scrive con la tastiera; si prova con una richiesta gratuita (l'elenco dei
 * modelli) e resta nel portachiavi della flash (NFKeychain), mai sulla scheda.
 *
 * La chat: Messages API in streaming (SSE) su HTTPS. La risposta si legge byte per byte mentre arriva,
 * senza mai tenere un evento intero in RAM (le firme dei blocchi di ragionamento possono essere lunghe):
 * il testo va allo schermo (in ASCII, quello che i font disegnano) e la risposta intera, blocchi di
 * ragionamento compresi (si rimandano invariati, come vuole l'API), nella conversazione. Con la microSD
 * la conversazione sta in /Library/Claude, cifrata (NFLibraryEncrypted): resta dopo il riavvio; il corpo
 * di ogni richiesta si legge da li' a pezzi. Senza scheda resta in RAM, solo gli ultimi scambi.
 */
#include <Nucleo/Nucleo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

NUCLEO_APP("Claude", "\x3E\x41\x55\x41\x3E\x20\x40", "", 0, 7 * 1024);

#ifndef CLAUDE_API                      /* le prove: NUCLEO_SDK_CFLAGS='-DCLAUDE_API="http://10.0.2.2:8098"' */
#define CLAUDE_API      "https://api.anthropic.com"
#endif
#define API_MESSAGES    CLAUDE_API "/v1/messages"
#define API_MODELS      CLAUDE_API "/v1/models?limit=1"
#define API_VERSION     "2026-10-21"
#define FALLBACK_BETA   "server-side-fallback-2026-07-01"
#define KEYS_URL        "https://platform.claude.com/settings/keys"
#define MAX_TOKENS      8192            /* lo schermo e' piccolo e la risposta resta in RAM per la vista */
#define HIST_FILE       "history.json"  /* i messaggi, ognuno seguito da una virgola */
#define REPLY_FILE      "reply.part"    /* i blocchi della risposta in arrivo */
#define MEM_HIST_MAX    (6 * 1024)      /* senza scheda: gli ultimi scambi */
#define SHOW_MAX        (12 * 1024)     /* il testo sullo schermo */
/* le app che Claude scrive (NucleoScript, NFScriptGuide): una conversazione a parte, con la guida come istruzioni */
#define GEN_FILE        "app.json"      /* la conversazione dell'app in lavorazione (come HIST_FILE) */
#define CODE_FILE       "app.js"        /* il testo della risposta, in chiaro: NFScriptInstall lo legge */
#define GEN_TOKENS      16000
#define GEN_ROUNDS      3               /* la prima risposta e fino a due correzioni */

static const char SYSTEM[] =
    "You are Claude, chatting on Nucleo, a tiny handheld computer with a 240x320 screen whose font shows plain "
    "ASCII only. Reply briefly in plain text: no Markdown, no tables, no emoji. Use the user's language.";

static const struct {
    const char *id, *name;
    bool fallbacks;                     /* il fallback sul server (rifiuti dei classificatori): Opus e Sonnet */
} MODELS[] = {
    { "claude-opus-5-5", "Opus 5.5", true },
    { "claude-sonnet-5-5", "Sonnet 5.5", true },
    { "claude-haiku-5-5", "Haiku 5.5", false },
};
#define NMODELS ((int) (sizeof(MODELS) / sizeof(MODELS[0])))

/* ---------------------------------------------------------------- stato */

enum { P_LINE, P_STRING, P_RAW, P_SKIP };           /* l'analisi di una riga dello stream */
enum { B_NONE, B_TEXT, B_THINK, B_RAW };            /* il blocco della risposta in corso */
enum { COMPOSE_MESSAGE, COMPOSE_KEY, COMPOSE_APP };     /* che cosa si scrive a pagina intera */

typedef struct {
    NUIViewController vc;
    NUITextView *text;
    NUIButton *send;
    NUILabel *net;                      /* lo stato della rete, sopra il pulsante (vuoto: collegati) */
    NUIView *signin;
    NUILabel *signinMsg;
} Chat;

static struct {
    Chat *chat;
    char key[192];                      /* la chiave API (dal portachiavi) */
    int model;
    bool lib;                           /* la conversazione sta sulla scheda */
    NFData *mem_hist;                   /* senza scheda: la conversazione in RAM */
    size_t mem_hist_len;
    NFData *mem_reply;
    size_t mem_reply_len;
    bool reply_lost;                    /* senza scheda: la risposta non entra, non resta nella conversazione */

    /* richiesta */
    NFHTTPRequest *req;
    bool busy, validating;
    NFData *user_json;                  /* {"role":"user","content":"..."}: fuori dalla zona, solo per la richiesta */
    size_t user_len;
    size_t body_len, body_off, hist_len;
    char head[440];
    size_t head_len;
    int status;
    char stop[24];
    char error[160];

    /* lo stream (sul task della richiesta) */
    int pmode;
    char line[480];
    size_t line_len;
    bool line_data;                     /* la riga e' "data: ..." */
    bool line_str, line_esc;            /* dentro una stringa della riga (gli spazi fuori si saltano) */
    int str_target;                     /* P_STRING: 1 testo, 2 ragionamento, 3 firma, 0 niente */
    bool esc;                           /* dopo una barra rovesciata */
    int uni;                            /* \\uXXXX: cifre lette (1..4), 0 niente */
    uint32_t uval, hi_sur;
    int raw_depth;
    bool raw_str, raw_esc;
    int block;
    bool sig_open;
    int nblocks;
    char out[256];                      /* i byte per la conversazione, scritti a 256 */
    size_t out_len;
    char utf[48];                       /* il testo per lo schermo, prima del passaggio in ASCII */
    size_t utf_len;
    char err_body[200];                 /* una risposta d'errore (non 200) */
    size_t err_len;

    /* un'app in lavorazione: il giro (0: chat), il codice che arriva, la guida mandata a pezzi come stringa JSON */
    int gen;
    char code[256];
    size_t code_len;
    bool code_lost;
    const char *guide;
    size_t guide_len, sys_len, mid_len;
    size_t sys_unit;
    char sys_pend[8];
    uint8_t sys_pn, sys_pi;
    int gen_result;
    char app_name[24];
    char app_err[160];

    /* testo per lo schermo: dal task della richiesta al thread principale (un produttore, un consumatore) */
    char ring[768];
    volatile uint32_t ring_head, ring_tail;
    bool follow;                        /* lo schermo segue il fondo */
    bool grew;                          /* e' arrivato testo: se segue, si va in fondo */
    float auto_pos;                     /* l'ultima posizione messa dall'app (non dal dito) */
    float last_h;                       /* l'altezza del testo al frame prima */
} C;

/* ---------------------------------------------------------------- conversazione: scheda o RAM */

/* la conversazione della chat, o quella dell'app in lavorazione */
static const char *hist_file(void)
{
    return C.gen ? GEN_FILE : HIST_FILE;
}

static bool hist_append(const char *s, size_t n)
{
    if (C.lib) {
        return NFLibrarySize(hist_file()) >= 0 ? NFLibraryAppend(hist_file(), s, n)
                                               : NFLibraryWrite(hist_file(), s, n, NFLibraryEncrypted);
    }
    if (C.mem_hist_len + n > MEM_HIST_MAX) {
        return false;
    }
    if (!C.mem_hist) {
        C.mem_hist = NFDataCreate(MEM_HIST_MAX);
    }
    char *b = C.mem_hist ? NFDataBytes(C.mem_hist) : NULL;
    if (!b) {
        return false;
    }
    memcpy(b + C.mem_hist_len, s, n);
    C.mem_hist_len += n;
    return true;
}

static size_t hist_size(void)
{
    if (C.lib) {
        const int32_t n = NFLibrarySize(hist_file());
        return n > 0 ? (size_t) n : 0;
    }
    return C.mem_hist_len;
}

static int hist_read(size_t off, char *buf, size_t n)
{
    if (C.lib) {
        return NFLibraryRead(hist_file(), (uint32_t) off, buf, n);
    }
    const char *b = C.mem_hist ? NFDataBytes(C.mem_hist) : NULL;
    if (!b || off > C.mem_hist_len) {
        return -1;
    }
    const size_t k = C.mem_hist_len - off < n ? C.mem_hist_len - off : n;
    memcpy(buf, b + off, k);
    return (int) k;
}

/* senza scheda: via i messaggi piu' vecchi (a coppie, utente e risposta) finche' c'e' posto per n byte */
static void mem_hist_make_room(size_t n)
{
    char *b = C.mem_hist ? NFDataBytes(C.mem_hist) : NULL;
    while (b && C.mem_hist_len && C.mem_hist_len + n > MEM_HIST_MAX) {
        /* la fine del secondo messaggio: la seconda virgola che chiude un oggetto al primo livello */
        int depth = 0, ends = 0;
        bool str = false, esc = false;
        size_t cut = 0;
        for (size_t i = 0; i < C.mem_hist_len && !cut; i++) {
            const char ch = b[i];
            if (str) {
                esc = !esc && ch == '\\';
                str = esc || ch != '"';
                continue;
            }
            if (ch == '"') {
                str = true;
            } else if (ch == '{' || ch == '[') {
                depth++;
            } else if (ch == '}' || ch == ']') {
                depth--;
            } else if (ch == ',' && depth == 0 && ++ends == 2) {
                cut = i + 1;
            }
        }
        if (!cut) {
            C.mem_hist_len = 0;
            break;
        }
        memmove(b, b + cut, C.mem_hist_len - cut);
        C.mem_hist_len -= cut;
    }
}

static void hist_clear(void)
{
    if (C.lib) {
        NFLibraryRemove(HIST_FILE);
    }
    C.mem_hist_len = 0;
}

/* la risposta in arrivo (dal task della richiesta) */
static void reply_reset(void)
{
    if (C.lib) {
        NFLibraryRemove(REPLY_FILE);
    }
    C.mem_reply_len = 0;
    C.reply_lost = false;
}

static void reply_flush(void)
{
    if (!C.out_len) {
        return;
    }
    if (C.lib) {
        if (!(NFLibrarySize(REPLY_FILE) >= 0 ? NFLibraryAppend(REPLY_FILE, C.out, C.out_len)
                                             : NFLibraryWrite(REPLY_FILE, C.out, C.out_len, NFLibraryEncrypted))) {
            C.reply_lost = true;
        }
    } else if (!C.reply_lost) {
        if (!C.mem_reply) {
            C.mem_reply = NFDataCreate(MEM_HIST_MAX);
        }
        char *b = C.mem_reply ? NFDataBytes(C.mem_reply) : NULL;
        if (b && C.mem_reply_len + C.out_len <= MEM_HIST_MAX) {
            memcpy(b + C.mem_reply_len, C.out, C.out_len);
            C.mem_reply_len += C.out_len;
        } else {
            C.reply_lost = true;
        }
    }
    C.out_len = 0;
}

static void out_put(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (C.out_len == sizeof(C.out)) {
            reply_flush();
        }
        C.out[C.out_len++] = s[i];
    }
}

static void out_str(const char *s)
{
    out_put(s, strlen(s));
}

/* ---------------------------------------------------------------- testo per lo schermo */

static void ring_put(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const uint32_t h = C.ring_head, t = __atomic_load_n(&C.ring_tail, __ATOMIC_ACQUIRE);
        if (h - t >= sizeof(C.ring)) {
            return;                     /* pieno (lo schermo e' indietro di 768 byte): il resto resta nella conversazione */
        }
        C.ring[h % sizeof(C.ring)] = s[i];
        __atomic_store_n(&C.ring_head, h + 1, __ATOMIC_RELEASE);
    }
}

static void show_utf_flush(bool all)
{
    char a[160];
    const size_t used = NFTextToASCII(C.utf, C.utf_len, a, sizeof(a));
    ring_put(a, strlen(a));
    const size_t keep = all ? 0 : C.utf_len - used;
    memmove(C.utf, C.utf + C.utf_len - keep, keep);
    C.utf_len = keep;
}

/* il testo della risposta di un'app, com'e' (decodificato), nella Library: lo legge NFScriptInstall */
static void code_flush(void)
{
    if (!C.code_len) {
        return;
    }
    if (!(NFLibrarySize(CODE_FILE) >= 0 ? NFLibraryAppend(CODE_FILE, C.code, C.code_len)
                                        : NFLibraryWrite(CODE_FILE, C.code, C.code_len, NFLibraryPlain))) {
        C.code_lost = true;
    }
    C.code_len = 0;
}

static void code_byte(char c)
{
    if (C.code_len == sizeof(C.code)) {
        code_flush();
    }
    C.code[C.code_len++] = c;
}

static void show_byte(char c)
{
    if (C.gen) {
        code_byte(c);
    }
    if (C.utf_len >= sizeof(C.utf) - 4) {
        show_utf_flush(false);
    }
    C.utf[C.utf_len++] = c;
}

static void show_cp(uint32_t cp)
{
    if (cp < 0x80) {
        show_byte((char) cp);
    } else if (cp < 0x800) {
        show_byte((char) (0xC0 | cp >> 6));
        show_byte((char) (0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        show_byte((char) (0xE0 | cp >> 12));
        show_byte((char) (0x80 | ((cp >> 6) & 0x3F)));
        show_byte((char) (0x80 | (cp & 0x3F)));
    } else {
        show_byte((char) (0xF0 | cp >> 18));
        show_byte((char) (0x80 | ((cp >> 12) & 0x3F)));
        show_byte((char) (0x80 | ((cp >> 6) & 0x3F)));
        show_byte((char) (0x80 | (cp & 0x3F)));
    }
}

/* dal thread principale */
static void show_text(const char *s)
{
    if (C.chat && C.chat->text) {
        NUITextViewAppend(C.chat->text, s, strlen(s));
        C.grew = true;
    }
}

/* dal thread principale: il testo arrivato dal task della richiesta va sullo schermo (prima di ogni testo
   scritto qui, cosi' l'ordine resta quello giusto); torna quanti byte */
static size_t ring_drain(void)
{
    char b[257];
    size_t total = 0;
    for (;;) {
        size_t n = 0;
        const uint32_t h = __atomic_load_n(&C.ring_head, __ATOMIC_ACQUIRE);
        uint32_t t = C.ring_tail;
        while (t != h && n < sizeof(b) - 1) {
            b[n++] = C.ring[t % sizeof(C.ring)];
            t++;
        }
        __atomic_store_n(&C.ring_tail, t, __ATOMIC_RELEASE);
        if (!n) {
            return total;
        }
        b[n] = 0;
        show_text(b);
        total += n;
    }
}

/* ---------------------------------------------------------------- JSON piccolo */

/* il valore stringa della chiave key nell'oggetto (il primo che si trova): senza i caratteri di fuga */
static bool json_str(const char *j, const char *key, char *out, size_t n)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(j, pat);
    if (!p || !n) {
        return false;
    }
    p += strlen(pat);
    size_t o = 0;
    for (; *p && *p != '"' && o + 1 < n; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            out[o++] = *p == 'n' ? '\n' : *p == 't' ? ' ' : *p == 'u' ? '?' : *p;
            if (*p == 'u') {
                for (int k = 0; k < 4 && p[1]; k++) {
                    p++;
                }
            }
        } else {
            out[o++] = *p;
        }
    }
    out[o] = 0;
    return true;
}

/* la stringa s (UTF-8) come valore JSON fra virgolette, in out (al piu' n byte): la lunghezza, 0 se non entra */
static size_t json_quote(const char *s, char *out, size_t n)
{
    size_t o = 0;
    if (n < 3) {
        return 0;
    }
    out[o++] = '"';
    for (; *s; s++) {
        char e[8];
        const unsigned char c = (unsigned char) *s;
        if (c == '"' || c == '\\') {
            e[0] = '\\';
            e[1] = (char) c;
            e[2] = 0;
        } else if (c == '\n') {
            strcpy(e, "\\n");
        } else if (c < 0x20) {
            snprintf(e, sizeof(e), "\\u%04x", c);
        } else {
            e[0] = (char) c;
            e[1] = 0;
        }
        const size_t k = strlen(e);
        if (o + k + 2 > n) {
            return 0;
        }
        memcpy(out + o, e, k);
        o += k;
    }
    out[o++] = '"';
    out[o] = 0;
    return o;
}

/* ---------------------------------------------------------------- lo stream della risposta */

static void block_begin(int type)
{
    if (C.nblocks++) {
        out_str(",");
    }
    C.block = type;
    C.sig_open = false;
    if (type == B_TEXT) {
        out_str("{\"type\":\"text\",\"text\":\"");
    } else if (type == B_THINK) {
        out_str("{\"type\":\"thinking\",\"thinking\":\"");
    }
}

static void block_end(void)
{
    if (C.block == B_TEXT) {
        out_str("\"}");
    } else if (C.block == B_THINK) {
        if (!C.sig_open) {
            out_str("\",\"signature\":\"");
        }
        out_str("\"}");
    }
    C.block = B_NONE;
}

/* una riga intera dello stream (corta: gli eventi grandi passano dai modi P_STRING e P_RAW) */
static void line_done(void)
{
    C.line[C.line_len] = 0;
    const char *l = C.line;
    if (strncmp(l, "data:", 5)) {
        return;
    }
    char type[32];
    if (!json_str(l, "type", type, sizeof(type))) {
        return;
    }
    if (!strcmp(type, "content_block_stop")) {
        block_end();
    } else if (!strcmp(type, "message_delta")) {
        json_str(l, "stop_reason", C.stop, sizeof(C.stop));
    } else if (!strcmp(type, "error")) {
        char m[120];
        if (json_str(l, "message", m, sizeof(m))) {
            snprintf(C.error, sizeof(C.error), "%s", m);
        }
    }
}

/* un byte dentro un valore stringa lungo (testo, ragionamento, firma): com'e' alla conversazione, decodificato
   allo schermo */
static void string_byte(char c)
{
    if (C.str_target) {
        out_put(&c, 1);
    }
    if (C.str_target != 1) {
        return;
    }
    if (C.uni) {
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0;
        C.uval = C.uval << 4 | (uint32_t) v;
        if (++C.uni == 5) {
            C.uni = 0;
            if (C.uval >= 0xD800 && C.uval < 0xDC00) {
                C.hi_sur = C.uval;
            } else if (C.uval >= 0xDC00 && C.uval < 0xE000 && C.hi_sur) {
                show_cp(0x10000 + ((C.hi_sur - 0xD800) << 10) + (C.uval - 0xDC00));
                C.hi_sur = 0;
            } else {
                show_cp(C.uval);
            }
        }
        return;
    }
    if (C.esc) {
        C.esc = false;
        if (c == 'u') {
            C.uni = 1;
            C.uval = 0;
        } else {
            show_byte(c == 'n' ? '\n' : c == 't' ? ' ' : c == 'r' ? '\n' : c);
        }
        return;
    }
    if (c == '\\') {
        C.esc = true;
        return;
    }
    show_byte(c);
}

/* riconosce dove una riga diventa un valore lungo da passare senza tenerlo in RAM */
static void line_switch(void)
{
    const char *l = C.line;
    const size_t n = C.line_len;
    if (!C.line_data || n < 8) {
        return;
    }
    C.line[n] = 0;
    if (l[n - 1] == '"' && strstr(l, "\"content_block_delta\"")) {
        static const char *const KEYS[3] = { "\"text\":\"", "\"thinking\":\"", "\"signature\":\"" };
        for (int k = 0; k < 3; k++) {
            const size_t kl = strlen(KEYS[k]);
            if (n >= kl && !strcmp(l + n - kl, KEYS[k])) {
                const int want = k == 0 ? B_TEXT : B_THINK;
                C.str_target = C.block == want ? k + 1 : 0;
                if (k == 2 && C.block == B_THINK && !C.sig_open) {
                    out_str("\",\"signature\":\"");
                    C.sig_open = true;
                }
                C.pmode = P_STRING;
                C.esc = false;
                C.uni = 0;
                return;
            }
        }
    }
    if (l[n - 1] == '{' && strstr(l, "\"content_block_start\"") && n >= 18 && !strncmp(l + n - 17, "\"content_block\":{", 17)) {
        C.pmode = P_RAW;
        C.raw_depth = 1;
        C.raw_str = C.raw_esc = false;
        C.line_len = 0;                 /* da qui la riga tiene l'inizio del blocco, per il tipo */
        C.line[C.line_len++] = '{';
    }
}

/* l'inizio di un blocco: testo e ragionamento si ricostruiscono dai delta, gli altri (fallback,
   ragionamento nascosto...) passano com'e' */
static bool raw_decide(void)
{
    char type[32];
    C.line[C.line_len] = 0;
    if (!json_str(C.line, "type", type, sizeof(type))) {
        return false;
    }
    if (!strcmp(type, "text")) {
        block_begin(B_TEXT);
        return true;
    }
    if (!strcmp(type, "thinking")) {
        block_begin(B_THINK);
        return true;
    }
    block_begin(B_RAW);
    out_put(C.line, C.line_len);
    return true;
}

static bool s_raw_known;

static void parse_byte(char c)
{
    switch (C.pmode) {
    case P_LINE:
        if (c == '\n') {
            line_done();
            C.line_len = 0;
            C.line_data = false;
            C.line_str = C.line_esc = false;
            return;
        }
        if (c == '\r') {
            return;
        }
        /* gli spazi fuori dalle stringhe non contano: la riga resta compatta ("chiave":"valore") */
        if (C.line_str) {
            if (C.line_esc) {
                C.line_esc = false;
            } else if (c == '\\') {
                C.line_esc = true;
            } else if (c == '"') {
                C.line_str = false;
            }
        } else if (c == '"') {
            C.line_str = true;
        } else if ((c == ' ' || c == '\t') && C.line_len > 5) {
            return;
        }
        if (C.line_len + 1 >= sizeof(C.line)) {
            C.pmode = P_SKIP;           /* una riga lunga che non serve (message_start...) */
            return;
        }
        C.line[C.line_len++] = c;
        if (C.line_len == 5) {
            C.line_data = !strncmp(C.line, "data:", 5);
        }
        if (c == '"' || c == '{') {
            line_switch();
        }
        return;
    case P_STRING:
        if (!C.esc && !C.uni && c == '"') {
            C.pmode = P_SKIP;           /* il resto della riga: }} */
            return;
        }
        if (C.str_target != 1) {
            /* ragionamento e firma: com'e', tenendo conto solo delle barre */
            if (C.esc) {
                C.esc = false;
            } else if (c == '\\') {
                C.esc = true;
            }
            if (C.str_target) {
                out_put(&c, 1);
            }
            return;
        }
        string_byte(c);
        return;
    case P_RAW: {
        /* l'oggetto content_block: si legge il tipo nei primi byte, poi o si salta o si copia */
        if (!s_raw_known) {
            /* l'inizio, per leggerne il tipo: compatto (gli spazi fuori dalle stringhe non contano) */
            if (C.line_len + 1 < sizeof(C.line) && (C.raw_str || (c != ' ' && c != '\t'))) {
                C.line[C.line_len++] = c;
            }
        } else if (C.block == B_RAW) {
            out_put(&c, 1);
        }
        if (C.raw_str) {
            if (C.raw_esc) {
                C.raw_esc = false;
            } else if (c == '\\') {
                C.raw_esc = true;
            } else if (c == '"') {
                C.raw_str = false;
                if (!s_raw_known && C.line_len > 12) {
                    s_raw_known = raw_decide();
                }
            }
        } else if (c == '"') {
            C.raw_str = true;
        } else if (c == '{' || c == '[') {
            C.raw_depth++;
        } else if (c == '}' || c == ']') {
            if (--C.raw_depth == 0) {
                if (!s_raw_known) {
                    s_raw_known = raw_decide();
                }
                s_raw_known = false;
                C.pmode = P_SKIP;
                C.line_len = 0;
            }
        }
        return;
    }
    case P_SKIP:
    default:
        if (c == '\n') {
            C.pmode = P_LINE;
            C.line_len = 0;
            C.line_data = false;
            C.line_str = C.line_esc = false;
        }
        return;
    }
}

/* ---------------------------------------------------------------- la richiesta */

/* un carattere della guida come JSON */
static size_t json_char(char ch, char out[8])
{
    if (ch == '"' || ch == '\\') {
        out[0] = '\\';
        out[1] = ch;
        return 2;
    }
    if (ch == '\n') {
        out[0] = '\\';
        out[1] = 'n';
        return 2;
    }
    if ((unsigned char) ch < 0x20) {
        snprintf(out, 8, "\\u%04x", (unsigned char) ch);
        return 6;
    }
    out[0] = ch;
    return 1;
}

/* la guida (nel firmware, qualche KB) come stringa JSON, generata mentre si manda: virgolette, caratteri, virgolette */
static size_t sys_fill(char *buf, size_t n)
{
    size_t k = 0;
    while (k < n) {
        if (C.sys_pi < C.sys_pn) {
            buf[k++] = C.sys_pend[C.sys_pi++];
            continue;
        }
        if (C.sys_unit > C.guide_len + 1) {
            break;
        }
        if (C.sys_unit == 0 || C.sys_unit == C.guide_len + 1) {
            C.sys_pend[0] = '"';
            C.sys_pn = 1;
        } else {
            C.sys_pn = (uint8_t) json_char(C.guide[C.sys_unit - 1], C.sys_pend);
        }
        C.sys_pi = 0;
        C.sys_unit++;
    }
    return k;
}

static size_t body_cb(NFHTTPRequest *r, char *buf, size_t cap, void *ctx)
{
    (void) r;
    (void) ctx;
    static const char MID[] = ",\"messages\":[", TAIL[] = "]}";
    size_t o = C.body_off, k = 0;
    /* testa, istruzioni (per un'app), conversazione, il messaggio nuovo, coda */
    const size_t e_head = C.head_len, e_sys = e_head + C.sys_len, e_mid = e_sys + C.mid_len,
                 e_hist = e_mid + C.hist_len, e_user = e_hist + C.user_len;
    if (o < e_head) {
        k = e_head - o < cap ? e_head - o : cap;
        memcpy(buf, C.head + o, k);
    } else if (o < e_sys) {
        k = sys_fill(buf, e_sys - o < cap ? e_sys - o : cap);
    } else if (o < e_mid) {
        k = e_mid - o < cap ? e_mid - o : cap;
        memcpy(buf, MID + (o - e_sys), k);
    } else if (o < e_hist) {
        const int g = hist_read(o - e_mid, buf, cap < e_hist - o ? cap : e_hist - o);
        k = g > 0 ? (size_t) g : 0;
    } else if (o < e_user) {
        const size_t u = o - e_hist;
        const char *j = C.user_json ? NFDataBytes(C.user_json) : NULL;
        k = !j ? 0 : C.user_len - u < cap ? C.user_len - u : cap;
        if (j) {
            memcpy(buf, j + u, k);
        }
    } else if (o < C.body_len) {
        const size_t t = o - e_user;
        k = 2 - t < cap ? 2 - t : cap;
        memcpy(buf, TAIL + t, k);
    }
    C.body_off += k;
    return k;
}

static void response_cb(NFHTTPRequest *r, int status, void *ctx)
{
    (void) r;
    (void) ctx;
    C.status = status;
}

static void data_cb(NFHTTPRequest *r, const char *bytes, size_t n, void *ctx)
{
    (void) r;
    (void) ctx;
    if (C.status != 200) {
        /* un errore: il corpo e' un JSON corto con il messaggio */
        const size_t k = n < sizeof(C.err_body) - 1 - C.err_len ? n : sizeof(C.err_body) - 1 - C.err_len;
        memcpy(C.err_body + C.err_len, bytes, k);
        C.err_len += k;
        C.err_body[C.err_len] = 0;
        return;
    }
    for (size_t i = 0; i < n; i++) {
        parse_byte(bytes[i]);
    }
    show_utf_flush(false);
}

static void set_idle(void);

typedef struct {
    bool ok;
} save_t;

/* sul thread di lavoro: la domanda e la risposta finiscono nella conversazione */
static void save_exchange(void *ctx)
{
    (void) ctx;
    reply_flush();
    if (C.reply_lost) {
        return;
    }
    if (!C.lib) {
        mem_hist_make_room(C.user_len + C.mem_reply_len + 48);
    }
    static const char MID[] = ",{\"role\":\"assistant\",\"content\":[";
    const char *uj = C.user_json ? NFDataBytes(C.user_json) : NULL;
    bool ok = uj && hist_append(uj, C.user_len) && hist_append(MID, sizeof(MID) - 1);
    if (C.lib) {
        char b[512];
        const int32_t n = NFLibrarySize(REPLY_FILE);
        for (int32_t o = 0; ok && n > 0 && o < n;) {
            const int g = NFLibraryRead(REPLY_FILE, (uint32_t) o, b, sizeof(b));
            if (g <= 0) {
                ok = false;
                break;
            }
            ok = hist_append(b, (size_t) g);
            o += g;
        }
        NFLibraryRemove(REPLY_FILE);
    } else {
        const char *b = C.mem_reply ? NFDataBytes(C.mem_reply) : NULL;
        ok = ok && b && hist_append(b, C.mem_reply_len);
    }
    ok = ok && hist_append("]},", 3);
    if (!ok && C.lib) {
        /* a meta': meglio ricominciare che mandare una conversazione rotta */
        hist_clear();
    }
}

static void saved(void *ctx)
{
    (void) ctx;
    set_idle();
}

static void gen_job(void *ctx);
static void gen_done(void *ctx);

static void end_cb(NFHTTPRequest *r, int status, const char *error, void *ctx)
{
    (void) ctx;
    show_utf_flush(true);
    ring_drain();
    NFRelease(r);
    C.req = NULL;
    char msg[200] = "";
    if (error) {
        snprintf(msg, sizeof(msg), "\n(Couldn't reach Claude: %s)\n\n", error);
    } else if (status == 401) {
        snprintf(msg, sizeof(msg), "\n(The API key was refused: sign in again from the menu)\n\n");
    } else if (status != 200) {
        char m[120] = "";
        json_str(C.err_body, "message", m, sizeof(m));
        snprintf(msg, sizeof(msg), "\n(Claude: HTTP %d %s)\n\n", status, m);
    } else if (C.error[0]) {
        snprintf(msg, sizeof(msg), "\n(Claude: %s)\n\n", C.error);
    } else if (!strcmp(C.stop, "refusal")) {
        snprintf(msg, sizeof(msg), "\n(Claude declined to answer this.)\n\n");
    } else if (!C.nblocks) {
        snprintf(msg, sizeof(msg), "\n(No answer arrived: try again.)\n\n");
    } else {
        snprintf(msg, sizeof(msg), "%s\n\n", !strcmp(C.stop, "max_tokens") ? "\n(reply cut: too long)" : "");
    }
    char a[200];
    NFTextToASCII(msg, strlen(msg), a, sizeof(a));
    show_text(a);
    /* nella conversazione solo uno scambio riuscito (se no si manda di nuovo la domanda) */
    if (!error && status == 200 && !C.error[0] && strcmp(C.stop, "refusal") && C.nblocks > 0) {
        if (C.gen) {
            /* un'app: lo scambio nella sua conversazione, poi la prova e l'installazione (scheda, compilazione) */
            show_text("(Checking the app on this device...)\n");
            NFUtilityThread.dispatchThen(gen_job, gen_done, NULL);
            return;
        }
        NFUtilityThread.dispatchThen(save_exchange, saved, NULL);
        if (C.reply_lost) {
            show_text("(This exchange is too long to keep in memory without a microSD.)\n\n");
        }
        return;
    }
    reply_reset();
    set_idle();
}

static void set_idle(void)
{
    C.busy = false;
    C.gen = 0;
    NFRelease(C.user_json);
    C.user_json = NULL;
    if (C.chat) {
        NUIButtonSetTitle(C.chat->send, "Message Claude");
    }
}

static const NFHTTPHandler CHAT = { body_cb, response_cb, data_cb, end_cb };

/* una richiesta: il messaggio text dopo la conversazione (della chat, o dell'app se C.gen); shown sullo schermo */
static bool request(const char *text, const char *shown)
{
    /* il messaggio come JSON, della misura giusta (fuori dalla zona dell'app) */
    size_t need = 48;
    for (const char *t = text; *t; t++) {
        need += (unsigned char) *t < 0x20 ? 6 : (*t == '"' || *t == '\\') ? 2 : 1;
    }
    NFRelease(C.user_json);
    C.user_json = NFDataCreate(need);
    char *uj = C.user_json ? NFDataBytes(C.user_json) : NULL;
    if (!uj) {
        NFRelease(C.user_json);
        C.user_json = NULL;
        NUIAlertPresent("Too long", "There isn't memory for this message.", "OK", NULL, false, NULL, NULL);
        return false;
    }
    size_t o = (size_t) snprintf(uj, need, "{\"role\":\"user\",\"content\":");
    o += json_quote(text, uj + o, need - o - 2);
    uj[o++] = '}';
    uj[o] = 0;
    C.user_len = o;
    /* la testa: modello, limiti, istruzioni (per un'app la guida di NucleoScript, mandata a pezzi da body_cb) */
    const int m = C.model;
    C.sys_len = C.mid_len = 0;
    if (C.gen) {
        C.guide = NFScriptGuide();
        C.guide_len = strlen(C.guide);
        C.sys_len = 2;
        for (size_t i = 0; i < C.guide_len; i++) {
            char t[8];
            C.sys_len += json_char(C.guide[i], t);
        }
        C.mid_len = 13;                 /* ,"messages":[ */
        C.sys_unit = 0;
        C.sys_pn = C.sys_pi = 0;
        C.head_len = (size_t) snprintf(C.head, sizeof(C.head),
                                       "{\"model\":\"%s\",\"max_tokens\":%d,\"stream\":true,"
                                       "\"output_config\":{\"effort\":\"medium\"},%s\"system\":",
                                       MODELS[m].id, GEN_TOKENS, MODELS[m].fallbacks ? "\"fallbacks\":\"default\"," : "");
    } else {
        char sys[300];
        json_quote(SYSTEM, sys, sizeof(sys));
        C.head_len = (size_t) snprintf(C.head, sizeof(C.head),
                                       "{\"model\":\"%s\",\"max_tokens\":%d,\"stream\":true,\"output_config\":{\"effort\":\"low\"},%s"
                                       "\"system\":%s,\"messages\":[",
                                       MODELS[m].id, MAX_TOKENS, MODELS[m].fallbacks ? "\"fallbacks\":\"default\"," : "", sys);
    }
    if (C.head_len >= sizeof(C.head) - 1) {
        show_text("(Internal error: request header too long)\n\n");
        set_idle();
        return false;
    }
    C.hist_len = hist_size();
    C.body_len = C.head_len + C.sys_len + C.mid_len + C.hist_len + C.user_len + 2;
    C.body_off = 0;
    /* lo stream da capo */
    C.status = 0;
    C.stop[0] = C.error[0] = 0;
    C.pmode = P_LINE;
    C.line_len = 0;
    C.line_data = false;
    C.block = B_NONE;
    C.nblocks = 0;
    C.out_len = 0;
    C.utf_len = 0;
    C.err_len = 0;
    C.err_body[0] = 0;
    s_raw_known = false;
    reply_reset();
    if (C.gen) {
        NFLibraryRemove(CODE_FILE);
        C.code_len = 0;
        C.code_lost = false;
    }
    show_text(shown);
    C.follow = true;
    C.req = NFHTTPRequestCreate("POST", API_MESSAGES);
    if (!C.req) {
        set_idle();
        return false;
    }
    NFHTTPRequestSetHeader(C.req, "x-api-key", C.key);
    NFHTTPRequestSetHeader(C.req, "anthropic-version", API_VERSION);
    NFHTTPRequestSetHeader(C.req, "content-type", "application/json");
    if (MODELS[m].fallbacks) {
        NFHTTPRequestSetHeader(C.req, "anthropic-beta", FALLBACK_BETA);
    }
    NFHTTPRequestSetBodyLength(C.req, C.body_len);
    C.busy = true;
    NUIButtonSetTitle(C.chat->send, "Stop");
    if (!NFHTTPRequestStart(C.req, &CHAT, NULL)) {
        NFRelease(C.req);
        C.req = NULL;
        show_text("(Couldn't start the request: not enough memory)\n\n");
        set_idle();
        return false;
    }
    return true;
}

static void send_message(const char *text)
{
    if (C.busy || !text || !text[0] || !C.key[0]) {
        return;
    }
    char shown[600];
    char t[560];
    NFTextToASCII(text, strlen(text), t, sizeof(t));
    snprintf(shown, sizeof(shown), "> %s\n\n", t);
    request(text, shown);
}

/* ---------------------------------------------------------------- app scritte da Claude */

/* sul thread di lavoro: lo scambio nella conversazione dell'app, poi NFScriptInstall (compila, prova, installa) */
static void gen_job(void *ctx)
{
    (void) ctx;
    save_exchange(NULL);
    code_flush();
    C.app_name[0] = C.app_err[0] = 0;
    if (C.code_lost) {
        C.gen_result = -1;
        snprintf(C.app_err, sizeof(C.app_err), "the reply couldn't be saved on the microSD");
        return;
    }
    C.gen_result = NFScriptInstall(CODE_FILE, C.app_name, sizeof(C.app_name), C.app_err, sizeof(C.app_err));
}

static void gen_cleanup(void *ctx)
{
    (void) ctx;
    NFLibraryRemove(GEN_FILE);
    NFLibraryRemove(CODE_FILE);
}

static void gen_done(void *ctx)
{
    (void) ctx;
    char m[320], a[320];
    if (!C.gen) {
        /* fermata mentre si provava: niente correzioni; se e' installata lo si dice comunque */
        if (C.gen_result == 0) {
            snprintf(m, sizeof(m), "\nInstalled \"%s\".\n\n", C.app_name);
            NFTextToASCII(m, strlen(m), a, sizeof(a));
            show_text(a);
        }
        NFUtilityThread.dispatch(gen_cleanup, NULL);
        return;
    }
    if (C.gen_result == 0) {
        snprintf(m, sizeof(m), "\nInstalled \"%s\": it's on the home screen (if there's room) and in Files > apps > "
                               "Claude.\n\n", C.app_name);
    } else if (C.gen_result == 1 && C.gen < GEN_ROUNDS) {
        /* un errore del codice: torna a Claude, che manda l'app corretta (la conversazione dell'app continua) */
        C.gen++;
        char fix[300];
        snprintf(fix, sizeof(fix), "Nucleo couldn't run this app: %s. Fix it and send the whole app again, in the "
                                   "same format.", C.app_err);
        snprintf(m, sizeof(m), "\n(Nucleo found a problem: %s. Claude is fixing it.)\n\n", C.app_err);
        NFTextToASCII(m, strlen(m), a, sizeof(a));
        request(fix, a);
        return;
    } else {
        snprintf(m, sizeof(m), "\n(The app couldn't be made: %s)\n\n", C.app_err[0] ? C.app_err : "unknown error");
    }
    NFTextToASCII(m, strlen(m), a, sizeof(a));
    show_text(a);
    NFUtilityThread.dispatch(gen_cleanup, NULL);
    set_idle();
}

static void make_app(const char *desc)
{
    if (C.busy || !desc || !desc[0] || !C.key[0]) {
        return;
    }
    C.lib = NFLibraryAvailable();
    if (!C.lib) {
        NUIAlertPresent("No microSD", "The apps Claude writes are saved on the microSD: insert one first.", "OK", NULL,
                        false, NULL, NULL);
        return;
    }
    const size_t n = strlen(desc);
    char *msg = malloc(n + 32);
    if (!msg) {
        return;
    }
    snprintf(msg, n + 32, "Write this app: %s", desc);
    char shown[300], t[260];
    NFTextToASCII(desc, n, t, sizeof(t));
    snprintf(shown, sizeof(shown), "> New app: %s\n\n", t);
    C.gen = 1;
    NFLibraryRemove(GEN_FILE);          /* un'app nuova: la sua conversazione da capo */
    request(msg, shown);
    memset(msg, 0, n);
    free(msg);
}

static void stop_message(void)
{
    if (C.req) {
        NFHTTPRequestCancel(C.req);
        NFRelease(C.req);
        C.req = NULL;
    }
    show_utf_flush(true);
    ring_drain();
    show_text("\n(stopped)\n\n");
    reply_reset();
    set_idle();
}

/* ---------------------------------------------------------------- accesso */

static void show_signin(bool on)
{
    Chat *c = C.chat;
    if (!c) {
        return;
    }
    c->signin->hidden = !on;
    c->text->scroll.view.hidden = on;
    c->send->view.hidden = on;
    c->net->view.hidden = on;
    NUIViewControllerSetRightItem(&c->vc, on ? "" : "MENU", false);
}

static char s_try_key[192];

static void check_end(NFHTTPRequest *r, int status, const char *error, void *ctx)
{
    (void) ctx;
    NFRelease(r);
    C.validating = false;
    NFWebFormDismiss();
    if (status == 200) {
        snprintf(C.key, sizeof(C.key), "%s", s_try_key);
        NFKeychainSet("api_key", C.key);
        memset(s_try_key, 0, sizeof(s_try_key));
        show_signin(false);
        show_text("Signed in. Ask Claude anything.\n\n");
        return;
    }
    memset(s_try_key, 0, sizeof(s_try_key));
    char m[160];
    if (error) {
        snprintf(m, sizeof(m), "Couldn't check the key: %s.", error);
    } else if (status == 401 || status == 403) {
        snprintf(m, sizeof(m), "The key was refused. Create a new one in the Claude Console.");
    } else {
        snprintf(m, sizeof(m), "Couldn't check the key (HTTP %d).", status);
    }
    NUILabelSetText(C.chat->signinMsg, m);
}

static const NFHTTPHandler CHECK = { NULL, NULL, NULL, check_end };

/* una chiave dal telefono o dalla tastiera: la prova una richiesta gratuita (l'elenco dei modelli) */
static void key_received(const char *value, void *ctx)
{
    (void) ctx;
    if (!value || !value[0] || C.validating) {
        return;
    }
    if (strncmp(value, "sk-ant-", 7) || strlen(value) >= sizeof(s_try_key)) {
        NUILabelSetText(C.chat->signinMsg, "That doesn't look like a Claude API key (it starts with sk-ant-).");
        return;
    }
    snprintf(s_try_key, sizeof(s_try_key), "%s", value);
    NFHTTPRequest *r = NFHTTPRequestCreate("GET", API_MODELS);
    if (!r) {
        return;
    }
    NFHTTPRequestSetHeader(r, "x-api-key", s_try_key);
    NFHTTPRequestSetHeader(r, "anthropic-version", API_VERSION);
    C.validating = NFHTTPRequestStart(r, &CHECK, NULL);
    NUILabelSetText(C.chat->signinMsg, C.validating ? "Checking the key..." : "Not enough memory to check the key.");
    if (!C.validating) {
        NFRelease(r);
    }
}

static void phone_tapped(NUIButton *b, void *ctx)
{
    (void) b;
    (void) ctx;
    if (!NFWebFormPresent("Claude for Nucleo",
                          "Paste your Claude API key: it stays in the device's flash, never on the microSD. "
                          "Create a key in the Claude Console:", KEYS_URL, key_received, NULL)) {
        NUILabelSetText(C.chat->signinMsg, "Couldn't open the page (not enough memory?).");
        return;
    }
    NUILabelSetText(C.chat->signinMsg, "Connecting to Wi-Fi...");
}

static void compose(int mode);

static void type_tapped(NUIButton *b, void *ctx)
{
    (void) b;
    (void) ctx;
    compose(COMPOSE_KEY);
}

/* ---------------------------------------------------------------- menu */

static void model_chosen(int index, void *ctx)
{
    (void) ctx;
    if (index >= 0 && index < NMODELS) {
        C.model = index;
        NFDefaultsSetInt("model", index);
    }
}

static void signout_done(int result, void *ctx)
{
    (void) ctx;
    if (result == 1) {
        NFKeychainSet("api_key", NULL);
        memset(C.key, 0, sizeof(C.key));
        show_signin(true);
        NUILabelSetText(C.chat->signinMsg, "Signed out.");
    }
}

static void new_done(int result, void *ctx)
{
    (void) ctx;
    if (result == 1) {
        NFUtilityThread.dispatch((NFBlock) hist_clear, NULL);
        NUITextViewSetText(C.chat->text, "", 0);
    }
}

static void menu_chosen(int index, void *ctx)
{
    (void) ctx;
    if (index == 0) {
        NUIAlertPresent("New chat", "Claude forgets this conversation.", "New chat", "Cancel", true, new_done, NULL);
    } else if (index == 1) {
        static const char *names[NMODELS];
        for (int i = 0; i < NMODELS; i++) {
            names[i] = MODELS[i].name;
        }
        NUIContextMenuPresent("Model", names, NMODELS, 0, 0, 120, model_chosen, NULL);
    } else if (index == 2) {
        compose(COMPOSE_APP);
    } else if (index == 3) {
        NUIAlertPresent("Sign out", "The API key is removed from this device.", "Sign out", "Cancel", true, signout_done, NULL);
    }
}

static void chat_right(NUIViewController *vc)
{
    (void) vc;
    static char model_item[32];
    snprintf(model_item, sizeof(model_item), "Model: %s", MODELS[C.model].name);
    C.lib = NFLibraryAvailable();
    /* "New app": l'app finisce sulla scheda, e Claude deve essere libero */
    const char *items[4] = { "New chat", model_item, "New app", "Sign out" };
    const uint32_t off = (C.busy ? 1u : 0) | (C.busy || !C.lib || !C.key[0] ? 1u << 2 : 0);
    NUIContextMenuPresent("Claude", items, 4, 1u << 3, off, 60, menu_chosen, NULL);
}

/* ---------------------------------------------------------------- scrivere */

/* un messaggio (o la chiave) a pagina intera, con l'editor e la tastiera di sistema: la riga singola di
   NUIPromptPresent tiene 64 caratteri, una chiave API ne ha piu' di cento */
#define COMPOSE_MAX 2000

typedef struct {
    NUIViewController vc;
    NUITextView *text;
    int mode;
} Compose;

static void compose_load(NUIViewController *vc)
{
    Compose *c = (Compose *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    vc->view = NUIViewCreate(NUIRectMake(0, 0, w, h));
    c->text = NUITextViewCreate(NUIRectMake(0, 0, w, h));
    c->text->monospace = c->mode == COMPOSE_KEY;
    NUIViewAddSubview(vc->view, &c->text->scroll.view);
    NFRelease(c->text);
    NUITextViewSetText(c->text, "", 0);
    NUIViewControllerSetTitle(vc, c->mode == COMPOSE_KEY ? "API key" : c->mode == COMPOSE_APP ? "New app" : "Message");
    NUIViewControllerSetRightItem(vc, c->mode == COMPOSE_KEY ? "SAVE" : c->mode == COMPOSE_APP ? "MAKE" : "SEND", true);
}

static void compose_appear(NUIViewController *vc)
{
    NUITextViewSetEditing(((Compose *) vc)->text, true);
}

static void compose_right(NUIViewController *vc)
{
    Compose *c = (Compose *) vc;
    const size_t n = c->text->length < COMPOSE_MAX ? c->text->length : COMPOSE_MAX;
    char *t = malloc(n + 1);
    if (!t) {
        return;
    }
    const char *b = c->text->text ? NFDataBytes(c->text->text) : NULL;
    memcpy(t, b ? b : "", b ? n : 0);
    t[b ? n : 0] = 0;
    /* spazi e a capo intorno: via */
    size_t e = strlen(t), a = 0;
    while (e && (t[e - 1] == ' ' || t[e - 1] == '\n')) {
        t[--e] = 0;
    }
    while (t[a] == ' ' || t[a] == '\n') {
        a++;
    }
    const int mode = c->mode;
    NUITextViewSetEditing(c->text, false);
    NUINavigationPop(vc->navigationController, true);
    if (t[a]) {
        if (mode == COMPOSE_KEY) {
            key_received(t + a, NULL);
        } else if (mode == COMPOSE_APP) {
            make_app(t + a);
        } else {
            send_message(t + a);
        }
    }
    memset(t, 0, strlen(t));
    free(t);
}

static const NUIViewControllerClass ComposeClass = {
    { "Compose", &kNUIViewController.base, sizeof(Compose), NULL, NULL },
    compose_load, NULL, NULL, compose_appear, NULL, compose_right, NULL,
};

static void compose(int mode)
{
    Compose *c = NUIViewControllerAlloc(&ComposeClass);
    if (!c) {
        return;
    }
    c->mode = mode;
    NUINavigationPush(C.chat->vc.navigationController, &c->vc, true);
    NFRelease(c);
}

/* ---------------------------------------------------------------- vista */

static void send_tapped(NUIButton *b, void *ctx)
{
    (void) b;
    (void) ctx;
    if (C.busy) {
        stop_message();
    } else {
        compose(COMPOSE_MESSAGE);
    }
}

/* a ogni frame: il testo arrivato va sullo schermo, che segue il fondo */
static void chat_tick(NUIView *v, float dt)
{
    (void) dt;
    Chat *c = v->userData;
    ring_drain();
    NUIScrollView *s = &c->text->scroll;
    const float max = s->contentHeight - s->view.frame.h;
    /* in fondo solo quando il testo cresce (e chi legge non si e' spostato in su): mai mentre si scorre */
    const bool grown = C.grew || s->contentHeight != C.last_h;
    C.grew = false;
    C.last_h = s->contentHeight;
    if (grown && C.follow && max > 0 && s->contentOffset < max - 0.5f) {
        C.auto_pos = max;
        NUIScrollViewScrollTo(s, max, false);
    }
    if (c->signin->hidden == false && !C.validating) {
        char addr[48];
        if (NFWebFormAddress(addr, sizeof(addr))) {
            char m[120];
            snprintf(m, sizeof(m), "On your phone (same Wi-Fi) open %s", addr);
            if (strcmp(c->signinMsg->text ? c->signinMsg->text : "", m)) {
                NUILabelSetText(c->signinMsg, m);
            }
        }
    }
}

static void scrolled(NUIScrollView *s, void *ctx)
{
    (void) ctx;
    const float d = s->contentOffset - C.auto_pos;
    if (d > -0.5f && d < 0.5f) {
        return;                         /* lo spostamento l'ha fatto l'app */
    }
    /* chi scorre in su legge: lo schermo smette di seguire il fondo finche' non ci torna (o manda un messaggio) */
    const float max = s->contentHeight - s->view.frame.h;
    C.follow = max <= 0 || s->contentOffset >= max - 4;
}

static const NUIScrollViewDelegate SCROLL = { scrolled };

static const NUIViewClass ChatView = {
    { "ChatView", &kNUIView.base, sizeof(NUIView), NULL, NULL }, NULL, NULL, chat_tick, NULL,
};

static void chat_load(NUIViewController *vc)
{
    Chat *c = (Chat *) vc;
    const float w = NUIScreenWidth(), h = NUIScreenHeight() - NUI_BAR_HEIGHT;
    NUIView *v = NUIViewAlloc(&ChatView, NUIRectMake(0, 0, w, h));
    v->userData = c;
    vc->view = v;
    c->text = NUITextViewCreate(NUIRectMake(0, 0, w, h - 72));
    c->text->editable = false;
    c->text->scroll.scrollDelegate = &SCROLL;
    NUIViewAddSubview(v, &c->text->scroll.view);
    NFRelease(c->text);
    c->net = NUILabelCreate(NUIRectMake(12, h - 70, w - 24, 18), "");
    c->net->font = NUIFontCaption;
    c->net->color = NUIColorSecondaryLabel;
    c->net->align = NUIAlignCenter;
    NUIViewAddSubview(v, &c->net->view);
    NFRelease(c->net);
    c->send = NUIButtonCreate(NUIRectMake(12, h - 48, w - 24, 40), "Message Claude", NUIButtonFilled, send_tapped, c);
    NUIViewAddSubview(v, &c->send->view);
    NFRelease(c->send);
    /* l'accesso */
    c->signin = NUIViewCreate(NUIRectMake(0, 0, w, h));
    NUIViewAddSubview(v, c->signin);
    NFRelease(c->signin);
    NUILabel *t = NUILabelCreate(NUIRectMake(16, 12, w - 32, 30), "Sign in");
    t->font = NUIFontTitle;
    NUIViewAddSubview(c->signin, &t->view);
    NFRelease(t);
    NUILabel *e = NUILabelCreate(NUIRectMake(16, 44, w - 32, 80),
                                 "Use an API key from your Claude Console account (platform.claude.com). "
                                 "It stays in this device.");
    e->lines = 0;
    e->color = NUIColorSecondaryLabel;
    NUIViewAddSubview(c->signin, &e->view);
    NFRelease(e);
    NUIButton *phone = NUIButtonCreate(NUIRectMake(16, 130, w - 32, 40), "Paste from phone", NUIButtonFilled, phone_tapped, c);
    NUIViewAddSubview(c->signin, &phone->view);
    NFRelease(phone);
    NUIButton *type = NUIButtonCreate(NUIRectMake(16, 176, w - 32, 40), "Type the key", NUIButtonTinted, type_tapped, c);
    NUIViewAddSubview(c->signin, &type->view);
    NFRelease(type);
    c->signinMsg = NUILabelCreate(NUIRectMake(16, 224, w - 32, 48), "");
    c->signinMsg->lines = 0;
    c->signinMsg->color = NUIColorSecondaryLabel;
    NUIViewAddSubview(c->signin, &c->signinMsg->view);
    NFRelease(c->signinMsg);
    NUIViewControllerSetTitle(vc, "Claude");
    show_signin(!C.key[0]);
}

static const NUIViewControllerClass ChatClass = {
    { "Chat", &kNUIViewController.base, sizeof(Chat), NULL, NULL },
    chat_load, NULL, NULL, NULL, NULL, chat_right, NULL,
};

/* ---------------------------------------------------------------- rete */

static void net_status(const char *s)
{
    if (C.chat && C.chat->net) {
        NUILabelSetText(C.chat->net, s);
    }
}

static void net_connected(const char *network, void *ctx)
{
    (void) network;
    (void) ctx;
    net_status("");
}

static void net_negotiating(const char *network, void *ctx)
{
    (void) ctx;
    char b[64];
    snprintf(b, sizeof(b), network && network[0] ? "CONNECTING TO %s..." : "TURNING ON WI-FI...", network);
    char a[64];
    NFTextToASCII(b, strlen(b), a, sizeof(a));
    net_status(a);
}

static void net_lost(const char *reason, void *ctx)
{
    (void) ctx;
    char b[64];
    snprintf(b, sizeof(b), "OFFLINE: %s", reason ? reason : "NO WI-FI");
    net_status(b);
}

static const NFNetworkDelegate NET = { net_connected, net_lost, net_negotiating };

/* ---------------------------------------------------------------- applicazione */

static void launched(const char *path, void *ctx)
{
    (void) path;
    (void) ctx;
    C.ring_head = C.ring_tail = 0;
    C.follow = true;
    C.lib = NFLibraryAvailable();
    C.model = NFDefaultsInt("model", 0);
    if (C.model < 0 || C.model >= NMODELS) {
        C.model = 0;
    }
    NFKeychainGet("api_key", C.key, sizeof(C.key));
    C.chat = NUIViewControllerAlloc(&ChatClass);
    NUINavigationController *nav = NUINavigationControllerCreate(&C.chat->vc);
    NUIApplicationSetRootViewController(&nav->vc);
    NFRelease(nav);
    NFNetworkUse(true);                 /* il primo messaggio parte senza aspettare la radio */
    NFNetworkSetDelegate(&NET, NULL);
    if (C.key[0]) {
        show_text(C.lib && NFLibrarySize(HIST_FILE) > 0 ? "(The conversation goes on: MENU > New chat to start over.)\n\n"
                                                       : "Ask Claude anything.\n\n");
    }
}

static void resign(void *ctx)
{
    (void) ctx;
    if (C.busy) {
        /* in background la richiesta si ferma: la risposta a meta' non resta nella conversazione */
        stop_message();
    }
    if (C.validating) {
        C.validating = false;
    }
}

static void enter_background(void *ctx)
{
    (void) ctx;
    NFNetworkUse(false);
}

static void enter_foreground(void *ctx)
{
    (void) ctx;
    NFNetworkUse(true);
    C.lib = NFLibraryAvailable();
}

static const NUIApplicationDelegate APP = {
    .didFinishLaunching = launched,
    .willResignActive = resign,
    .didEnterBackground = enter_background,
    .willEnterForeground = enter_foreground,
};

void NUIMain(void)
{
    NUIApplicationMain(&APP, NULL);
}
