/*
 * NucleoScript (vedi nscript.h): compilatore in una passata e macchina a pila.
 *
 * Variabili. Al primo livello let/const/var/function sono globali (una tabella per nome, risolta a
 * esecuzione: una funzione puo' usare un'altra dichiarata dopo). Dentro le funzioni le variabili stanno
 * in un ambiente (env) per chiamata, sul mucchio: le chiusure tengono l'ambiente in cui sono nate e
 * raggiungono le variabili con (quanti ambienti su, posto). I blocchi riusano lo stesso ambiente.
 *
 * Memoria. Ogni oggetto (stringa, array, oggetto, funzione, ambiente) comincia con un'intestazione in
 * una lista; il mark-and-sweep parte dalla pila, dalle chiamate in corso, dalle globali, dalle costanti
 * dei prototipi e dai valori tenuti con ns_root. Si raccoglie quando i byte allocati dall'ultima volta
 * superano un quarto del limite, o quando l'allocazione fallisce.
 */
#include <math.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nscript.h"

#define STACK_MAX   128
#define FRAMES_MAX  32
#define ROOTS_MAX   16
#define LOCALS_MAX  64
#define LOOPS_MAX   8
#define PATCH_MAX   24
#define HOIST_MAX   48

/* ---------------------------------------------------------------- oggetti */

/* i numeri di G_NAT e G_TAB sono anche in NS_FN e NS_TAB (nscript.h) */
enum { G_STR = 1, G_ARR, G_OBJ, G_FUN, G_NAT, G_ENV, G_TAB };
#define MARK_STATIC 2                   /* in flash: la raccolta non lo tocca e non lo libera */

typedef struct gco {
    struct gco *next;
    uint8_t type, mark;
} gco;

typedef struct {
    gco h;
    uint32_t len, hash;
    char s[];
} nstr;

typedef struct {
    gco h;
    uint32_t n, cap;
    ns_val *v;
} narr;

typedef struct {
    gco h;
    uint32_t n, cap;
    ns_val *k, *v;
} nobj;

typedef struct proto proto;

typedef struct nenv {
    gco h;
    struct nenv *parent;
    uint16_t n;
    ns_val v[];
} nenv;

typedef struct {
    gco h;
    proto *p;
    nenv *env;
} nfun;

typedef struct {
    gco h;
    ns_native fn;
} nnat;

/*
 * Una funzione compilata. Mentre si compila sta nella memoria del compilatore e cresce a raddoppi; finita
 * (proto_finish) diventa un blocco solo nel mucchio dello script: l'intestazione, le costanti (numeri e
 * funzioni interne: i nomi e le stringhe sono nella tabella dei nomi della macchina), il codice e le righe
 * compresse (un byte per cambio di riga, di solito).
 */
struct proto {
    proto *next;
    uint8_t *code;
    ns_val *k;
    uint8_t *lmap;
    uint32_t ncode, capcode;
    uint16_t nk, capk;
    uint16_t nparams, nlocals;
    uint32_t *lines;                    /* solo compilando: (pc << 12 | riga) dove cambia la riga */
    uint16_t nlines, caplines, nlmap;
};

typedef struct {
    nfun *fn;
    nenv *env;
    const uint8_t *pc;
    int sp;                             /* la pila prima della chiamata */
} frame;

struct ns_vm {
    ns_config cfg;
    gco *objs;
    size_t bytes;                       /* occupati (con l'ingombro di ogni blocco) */
    size_t gc_next;                     /* oltre questi si raccoglie */
    ns_val stack[STACK_MAX];
    int sp;
    frame frames[FRAMES_MAX];
    int fp;
    nobj *globals;
    proto *protos;
    nstr **names;                       /* nomi e stringhe del sorgente, una copia sola (OP_NAME e gli altri) */
    uint16_t nnames, capnames;
    void *name_arena;                   /* finita la compilazione: tutti i nomi in un blocco (pack_names) */
    ns_val roots[ROOTS_MAX];
    int nroots;
    jmp_buf *jb;
    char err[160];
    bool in_gc;
    uint32_t seed;
    uint32_t budget;                    /* quanto resta a questa chiamata dall'esterno */
    const char *stack_base;             /* la pila C all'ingresso (per stack_limit) */
    void *user;
};

void ns_set_user(ns_vm *vm, void *user)
{
    vm->user = user;
}

void *ns_user(ns_vm *vm)
{
    return vm->user;
}


/* la pila C usata dall'ingresso: troppa (codice annidato, callback dentro callback) e' un errore, non un crash */
static bool stack_deep(ns_vm *vm)
{
    char here;
    return vm->cfg.stack_limit && vm->stack_base && (size_t) (vm->stack_base - &here) > vm->cfg.stack_limit;
}

static void enter(ns_vm *vm, char *base)
{
    vm->budget = vm->cfg.budget;
    if (!vm->stack_base) {
        vm->stack_base = base;
    }
}

static void vm_error(ns_vm *vm, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));

static void *raw_alloc(ns_vm *vm, size_t n);
static void raw_free(ns_vm *vm, void *p);
static void gc(ns_vm *vm);
/* la memoria del compilatore: fuori dal mucchio dello script se chi lo usa la da' */
static __attribute__((noinline)) void *scratch(ns_vm *vm, size_t n)
{
    if (!vm->cfg.scratch_alloc) {
        return raw_alloc(vm, n);
    }
    void *p = vm->cfg.scratch_alloc(n);
    if (!p) {
        vm_error(vm, "out of memory (compiler)");
    }
    return p;
}

static void scratch_free(ns_vm *vm, void *p)
{
    if (!vm->cfg.scratch_alloc) {
        raw_free(vm, p);
    } else if (p) {
        vm->cfg.scratch_free(p);
    }
}

ns_val ns_num(float n)
{
    ns_val v = { .t = NS_NUM };
    v.u.n = n;
    return v;
}

ns_val ns_bool(bool b)
{
    ns_val v = { .t = NS_BOOL };
    v.u.b = b;
    return v;
}

ns_val ns_null(void)
{
    ns_val v = { .t = NS_NULL };
    v.u.o = NULL;
    return v;
}

static ns_val mkobj(uint8_t t, void *o)
{
    ns_val v = { .t = t };
    v.u.o = o;
    return v;
}

/* quanto occupa davvero un blocco: i dati, la misura davanti, l'intestazione dell'allocatore, l'allineamento */
#define COST(n) (((n) + sizeof(size_t) + 4 + 3) & ~(size_t) 3)     /* TLSF: 4 byte d'intestazione */

static void *gc_new(ns_vm *vm, size_t size, uint8_t type)
{
    if (!vm->in_gc && vm->bytes + COST(size) > vm->gc_next) {
        gc(vm);
    }
    gco *o = raw_alloc(vm, size);
    o->type = type;
    o->mark = 0;
    o->next = vm->objs;
    vm->objs = o;
    return o;
}

static void *raw_alloc(ns_vm *vm, size_t n)
{
    void *p = vm->cfg.alloc(n + sizeof(size_t));
    if (!p && !vm->in_gc) {
        gc(vm);
        p = vm->cfg.alloc(n + sizeof(size_t));
    }
    if (!p) {
        vm_error(vm, "out of memory");
    }
    *(size_t *) p = n;
    vm->bytes += COST(n);
    return (char *) p + sizeof(size_t);
}

static void raw_free(ns_vm *vm, void *p)
{
    if (!p) {
        return;
    }
    size_t *h = (size_t *) ((char *) p - sizeof(size_t));
    vm->bytes -= COST(*h);
    vm->cfg.free(h);
}

static void *raw_realloc(ns_vm *vm, void *p, size_t oldn, size_t n)
{
    void *q = raw_alloc(vm, n);
    if (p) {
        memcpy(q, p, oldn < n ? oldn : n);
        raw_free(vm, p);
    }
    return q;
}

static uint32_t hash_bytes(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ (uint8_t) s[i]) * 16777619u;
    }
    return h;
}

ns_val ns_str(ns_vm *vm, const char *s, size_t n)
{
    nstr *o = gc_new(vm, sizeof(nstr) + n + 1, G_STR);
    o->len = (uint32_t) n;
    memcpy(o->s, s, n);
    o->s[n] = 0;
    o->hash = hash_bytes(s, n);
    return mkobj(NS_STR, o);
}

ns_val ns_cstr(ns_vm *vm, const char *s)
{
    return ns_str(vm, s, strlen(s));
}

const char *ns_str_ptr(ns_val v)
{
    return v.t == NS_STR ? ((nstr *) v.u.o)->s : NULL;
}

size_t ns_str_len(ns_val v)
{
    return v.t == NS_STR ? ((nstr *) v.u.o)->len : 0;
}

/* hash 0: non calcolato (le stringhe in flash) */
static bool str_eq(const nstr *a, const nstr *b)
{
    return a == b || (a->len == b->len && (a->hash == b->hash || !a->hash || !b->hash) && !memcmp(a->s, b->s, a->len));
}

static bool str_is(const nstr *a, const char *s)
{
    return strlen(s) == a->len && !memcmp(a->s, s, a->len);
}

ns_val ns_new_array(ns_vm *vm)
{
    narr *a = gc_new(vm, sizeof(narr), G_ARR);
    a->n = a->cap = 0;
    a->v = NULL;
    return mkobj(NS_ARR, a);
}

/* gli array e gli oggetti nati di una misura nota (letterali) tengono i valori nel loro blocco: un blocco
   in meno ciascuno (un [x, y] costa la meta'); crescendo passano a un blocco a parte */
static bool arr_inline(const narr *a)
{
    return a->v == (const ns_val *) (a + 1);
}

static bool obj_inline(const nobj *o)
{
    return o->k == (const ns_val *) (o + 1);
}

static ns_val new_array_n(ns_vm *vm, uint32_t n)
{
    narr *a = gc_new(vm, sizeof(narr) + n * sizeof(ns_val), G_ARR);
    a->n = 0;
    a->cap = n;
    a->v = n ? (ns_val *) (a + 1) : NULL;
    return mkobj(NS_ARR, a);
}

static ns_val new_object_n(ns_vm *vm, uint32_t n)
{
    nobj *o = gc_new(vm, sizeof(nobj) + 2 * n * sizeof(ns_val), G_OBJ);
    o->n = 0;
    o->cap = n;
    o->k = n ? (ns_val *) (o + 1) : NULL;
    o->v = n ? o->k + n : NULL;
    return mkobj(NS_OBJ, o);
}

static void arr_reserve(ns_vm *vm, narr *a, uint32_t n)
{
    if (n <= a->cap) {
        return;
    }
    uint32_t cap = a->cap ? a->cap * 2 : 4;
    while (cap < n) {
        cap *= 2;
    }
    if (arr_inline(a)) {
        ns_val *q = raw_alloc(vm, cap * sizeof(ns_val));
        memcpy(q, a->v, a->n * sizeof(ns_val));
        a->v = q;
    } else {
        a->v = raw_realloc(vm, a->v, a->cap * sizeof(ns_val), cap * sizeof(ns_val));
    }
    a->cap = cap;
}

void ns_arr_push(ns_vm *vm, ns_val arr, ns_val v)
{
    narr *a = arr.u.o;
    vm->stack[vm->sp++] = v;            /* tenuto vivo se l'allocazione raccoglie */
    arr_reserve(vm, a, a->n + 1);
    vm->sp--;
    a->v[a->n++] = v;
}

int ns_arr_len(ns_val arr)
{
    return arr.t == NS_ARR ? (int) ((narr *) arr.u.o)->n : 0;
}

ns_val ns_arr_get(ns_val arr, int i)
{
    if (arr.t != NS_ARR || i < 0 || (uint32_t) i >= ((narr *) arr.u.o)->n) {
        return ns_null();
    }
    return ((narr *) arr.u.o)->v[i];
}

ns_val ns_new_object(ns_vm *vm)
{
    nobj *o = gc_new(vm, sizeof(nobj), G_OBJ);
    o->n = o->cap = 0;
    o->k = o->v = NULL;
    return mkobj(NS_OBJ, o);
}

static int obj_find(const nobj *o, const nstr *key)
{
    for (uint32_t i = 0; i < o->n; i++) {
        if (str_eq(o->k[i].u.o, key)) {
            return (int) i;
        }
    }
    return -1;
}

static int obj_find_c(const nobj *o, const char *key)
{
    const size_t n = strlen(key);
    const uint32_t h = hash_bytes(key, n);
    for (uint32_t i = 0; i < o->n; i++) {
        const nstr *s = o->k[i].u.o;
        if ((s->hash == h || !s->hash) && s->len == n && !memcmp(s->s, key, n)) {
            return (int) i;
        }
    }
    return -1;
}

static void obj_put(ns_vm *vm, nobj *o, ns_val key, ns_val v)
{
    const int i = obj_find(o, key.u.o);
    if (i >= 0) {
        o->v[i] = v;
        return;
    }
    if (o->n == o->cap) {
        const uint32_t cap = o->cap ? o->cap * 2 : 4;
        vm->stack[vm->sp++] = key;
        vm->stack[vm->sp++] = v;
        ns_val *k = raw_alloc(vm, cap * sizeof(ns_val));
        ns_val *vv = NULL;
        vm->stack[vm->sp++] = mkobj(NS_NULL, NULL);
        vv = raw_alloc(vm, cap * sizeof(ns_val));
        vm->sp -= 3;
        if (o->n) {
            memcpy(k, o->k, o->n * sizeof(ns_val));
            memcpy(vv, o->v, o->n * sizeof(ns_val));
        }
        if (!obj_inline(o)) {
            raw_free(vm, o->k);
            raw_free(vm, o->v);
        }
        o->k = k;
        o->v = vv;
        o->cap = cap;
    }
    o->k[o->n] = key;
    o->v[o->n] = v;
    o->n++;
}

void ns_obj_set(ns_vm *vm, ns_val obj, const char *key, ns_val v)
{
    vm->stack[vm->sp++] = v;
    const ns_val k = ns_cstr(vm, key);
    vm->stack[vm->sp++] = k;
    obj_put(vm, obj.u.o, k, v);
    vm->sp -= 2;
}

ns_val ns_obj_get(ns_vm *vm, ns_val obj, const char *key)
{
    (void) vm;
    if (obj.t != NS_OBJ || ((const gco *) obj.u.o)->type == G_TAB) {
        return ns_null();
    }
    const int i = obj_find_c(obj.u.o, key);
    return i >= 0 ? ((nobj *) obj.u.o)->v[i] : ns_null();
}

ns_val ns_native_val(ns_vm *vm, ns_native fn)
{
    nnat *n = gc_new(vm, sizeof(nnat), G_NAT);
    n->fn = fn;
    return mkobj(NS_NAT, n);
}

/* ---------------------------------------------------------------- raccolta */

static void mark_val(ns_val v);

static void mark_obj(gco *o)
{
    while (o && !o->mark) {
        o->mark = 1;
        switch (o->type) {
        case G_ARR: {
            narr *a = (narr *) o;
            for (uint32_t i = 0; i < a->n; i++) {
                mark_val(a->v[i]);
            }
            return;
        }
        case G_OBJ: {
            nobj *b = (nobj *) o;
            for (uint32_t i = 0; i < b->n; i++) {
                mark_val(b->k[i]);
                mark_val(b->v[i]);
            }
            return;
        }
        case G_FUN:
            o = (gco *) ((nfun *) o)->env;
            continue;
        case G_ENV: {
            nenv *e = (nenv *) o;
            for (uint16_t i = 0; i < e->n; i++) {
                mark_val(e->v[i]);
            }
            o = (gco *) e->parent;
            continue;
        }
        default:
            return;
        }
    }
}

static void mark_val(ns_val v)
{
    if (v.t >= NS_STR && v.t <= NS_NAT && v.u.o) {
        mark_obj(v.u.o);
    }
}

static void free_obj(ns_vm *vm, gco *o)
{
    if (o->type == G_ARR && !arr_inline((narr *) o)) {
        raw_free(vm, ((narr *) o)->v);
    } else if (o->type == G_OBJ && !obj_inline((nobj *) o)) {
        raw_free(vm, ((nobj *) o)->k);
        raw_free(vm, ((nobj *) o)->v);
    }
    raw_free(vm, o);
}

static void gc(ns_vm *vm)
{
    if (vm->in_gc) {
        return;
    }
    vm->in_gc = true;
    for (int i = 0; i < vm->sp; i++) {
        mark_val(vm->stack[i]);
    }
    for (int i = 0; i < vm->fp; i++) {
        mark_obj((gco *) vm->frames[i].fn);
        mark_obj((gco *) vm->frames[i].env);
    }
    mark_obj((gco *) vm->globals);
    for (uint16_t i = 0; i < vm->nnames; i++) {
        mark_obj((gco *) vm->names[i]);
    }
    for (int i = 0; i < vm->nroots; i++) {
        mark_val(vm->roots[i]);
    }
    for (gco **pp = &vm->objs; *pp;) {
        gco *o = *pp;
        if (o->mark) {
            o->mark = 0;
            pp = &o->next;
        } else {
            *pp = o->next;
            free_obj(vm, o);
        }
    }
    /* la prossima: quando la spazzatura e' la meta' di quello che vive (almeno 1,5 KB), entro i 3/4 del limite */
    const size_t live = vm->bytes, cap = vm->cfg.heap_limit * 7 / 8;
    vm->gc_next = live + (live / 2 > 1536 ? live / 2 : 1536);
    if (vm->gc_next > cap) {
        vm->gc_next = cap > live + 512 ? cap : live + 512;
    }
    vm->in_gc = false;
}

void ns_push(ns_vm *vm, ns_val v)
{
    if (vm->sp < STACK_MAX) {
        vm->stack[vm->sp++] = v;
    }
}

void ns_pop(ns_vm *vm, int n)
{
    vm->sp -= n;
}

void ns_root(ns_vm *vm, ns_val v)
{
    if (vm->nroots < ROOTS_MAX) {
        vm->roots[vm->nroots++] = v;
    }
}

void ns_unroot(ns_vm *vm, ns_val v)
{
    for (int i = 0; i < vm->nroots; i++) {
        if (vm->roots[i].t == v.t && vm->roots[i].u.o == v.u.o) {
            vm->roots[i] = vm->roots[--vm->nroots];
            return;
        }
    }
}

size_t ns_heap_used(ns_vm *vm)
{
    return vm->bytes;
}

void ns_stats(ns_vm *vm, ns_stats_t *st)
{
    memset(st, 0, sizeof(*st));
    for (gco *o = vm->objs; o; o = o->next) {
        st->count[o->type & 7]++;
        switch (o->type) {
        case G_STR: st->items[G_STR] += ((nstr *) o)->len + 1; break;
        case G_ARR: st->items[G_ARR] += ((narr *) o)->cap; break;
        case G_OBJ: st->items[G_OBJ] += ((nobj *) o)->cap; break;
        case G_ENV: st->items[G_ENV] += ((nenv *) o)->n; break;
        default: break;
        }
    }
    for (proto *p = vm->protos; p; p = p->next) {
        st->protos++;
        st->code += p->ncode;
        st->consts += p->nk;
        st->lines += p->nlmap;
    }
    st->names = vm->nnames;
    for (uint16_t i = 0; i < vm->nnames; i++) {
        st->name_chars += vm->names[i]->len + 1;
    }
}

void ns_seed(ns_vm *vm, uint32_t seed)
{
    vm->seed = seed ? seed : 2463534242u;
}

/* ---------------------------------------------------------------- errori */

/* la riga di pc dalle righe compresse: byte (riga in piu' << 6 | pc in piu'), o 0xFF e due int16 */
static int line_of(const proto *p, uint32_t pc)
{
    uint32_t at = 0;
    int line = 0, found = 0;
    for (uint16_t i = 0; i < p->nlmap;) {
        const uint8_t b = p->lmap[i];
        if (b == 0xFF && i + 4 < p->nlmap) {
            at += (uint32_t) (uint16_t) (p->lmap[i + 1] | p->lmap[i + 2] << 8);
            line += (int16_t) (p->lmap[i + 3] | p->lmap[i + 4] << 8);
            i += 5;
        } else {
            at += b & 63u;
            line += b >> 6;
            i++;
        }
        if (at > pc) {
            break;
        }
        found = line;
    }
    return found;
}

static void vm_error(ns_vm *vm, const char *fmt, ...)
{
    char m[120];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    int line = 0;
    if (vm->fp > 0) {
        const frame *f = &vm->frames[vm->fp - 1];
        const proto *p = f->fn->p;
        const uint32_t pc = (uint32_t) (f->pc - p->code);
        line = line_of(p, pc);
    }
    if (!vm->err[0]) {
        if (line) {
            snprintf(vm->err, sizeof(vm->err), "line %d: %s", line, m);
        } else {
            snprintf(vm->err, sizeof(vm->err), "%s", m);
        }
    }
    if (vm->jb) {
        longjmp(*vm->jb, 1);
    }
    abort();
}

ns_val ns_throw(ns_vm *vm, const char *msg)
{
    vm_error(vm, "%s", msg);
}

const char *ns_error(ns_vm *vm)
{
    return vm->err[0] ? vm->err : NULL;
}

void ns_clear_error(ns_vm *vm)
{
    vm->err[0] = 0;
}

/* ---------------------------------------------------------------- conversioni */

bool ns_truthy(ns_val v)
{
    switch (v.t) {
    case NS_NULL:
        return false;
    case NS_BOOL:
        return v.u.b;
    case NS_NUM:
        return v.u.n != 0 && v.u.n == v.u.n;
    case NS_STR:
        return ((nstr *) v.u.o)->len > 0;
    default:
        return true;
    }
}

static size_t fmt_num(float f, char *buf, size_t n)
{
    if (f != f) {
        return (size_t) snprintf(buf, n, "NaN");
    }
    if (f > 3e38f || f < -3e38f) {
        return (size_t) snprintf(buf, n, f > 0 ? "Infinity" : "-Infinity");
    }
    const double d = f;
    if (d == (double) (long long) d && d < 1e15 && d > -1e15) {
        return (size_t) snprintf(buf, n, "%lld", (long long) d);
    }
    /* sei cifre dopo la virgola al piu', senza zeri in fondo (il float ne ha circa sette in tutto) */
    char t[40];
    const double a = d < 0 ? -d : d;
    int dec = a >= 1000 ? 3 : a >= 1 ? 5 : 6;
    if (a < 1e-4) {
        snprintf(t, sizeof(t), "%.3e", d);
    } else {
        snprintf(t, sizeof(t), "%.*f", dec, d);
        char *e = t + strlen(t) - 1;
        while (e > t && *e == '0') {
            *e-- = 0;
        }
        if (*e == '.') {
            *e = 0;
        }
    }
    return (size_t) snprintf(buf, n, "%s", t);
}

size_t ns_tostring(ns_val v, char *buf, size_t n)
{
    switch (v.t) {
    case NS_NULL:
        return (size_t) snprintf(buf, n, "null");
    case NS_BOOL:
        return (size_t) snprintf(buf, n, v.u.b ? "true" : "false");
    case NS_NUM:
        return fmt_num(v.u.n, buf, n);
    case NS_STR:
        return (size_t) snprintf(buf, n, "%s", ((nstr *) v.u.o)->s);
    case NS_ARR: {
        size_t o = 0;
        const narr *a = v.u.o;
        buf[0] = 0;
        for (uint32_t i = 0; i < a->n && o + 2 < n; i++) {
            if (i) {
                buf[o++] = ',';
                buf[o] = 0;
            }
            o += ns_tostring(a->v[i], buf + o, n - o);
            if (o >= n) {
                o = n - 1;
            }
        }
        return o;
    }
    case NS_OBJ:
        return (size_t) snprintf(buf, n, "[object Object]");
    default:
        return (size_t) snprintf(buf, n, "function");
    }
}

static ns_val to_str_val(ns_vm *vm, ns_val v)
{
    if (v.t == NS_STR) {
        return v;
    }
    char b[256];
    const size_t k = ns_tostring(v, b, sizeof(b));
    return ns_str(vm, b, k < sizeof(b) ? k : sizeof(b) - 1);
}

float ns_tonum(ns_val v)
{
    switch (v.t) {
    case NS_NUM:
        return v.u.n;
    case NS_BOOL:
        return v.u.b ? 1 : 0;
    case NS_NULL:
        return 0;
    case NS_STR: {
        const char *s = ((nstr *) v.u.o)->s;
        char *e;
        while (*s == ' ') {
            s++;
        }
        if (!*s) {
            return 0;
        }
        const double d = strtod(s, &e);
        while (*e == ' ') {
            e++;
        }
        return *e ? NAN : (float) d;
    }
    default:
        return NAN;
    }
}

static bool vals_eq(ns_val a, ns_val b)
{
    if (a.t != b.t) {
        return false;
    }
    switch (a.t) {
    case NS_NULL:
        return true;
    case NS_BOOL:
        return a.u.b == b.u.b;
    case NS_NUM:
        return a.u.n == b.u.n;
    case NS_STR:
        return str_eq(a.u.o, b.u.o);
    default:
        return a.u.o == b.u.o;
    }
}

static const char *type_name(ns_val v)
{
    static const char *const N[] = { "undefined", "boolean", "number", "string", "object", "object", "function", "function" };
    return N[v.t];
}

/* ---------------------------------------------------------------- lessico */

enum {
    T_EOF, T_NUM, T_STR, T_NAME, T_TEMPLATE,
    /* parole chiave */
    T_LET, T_CONST, T_VAR, T_FUNCTION, T_RETURN, T_IF, T_ELSE, T_WHILE, T_DO, T_FOR, T_OF, T_IN, T_BREAK,
    T_CONTINUE, T_TRUE, T_FALSE, T_NULL, T_UNDEFINED, T_TYPEOF, T_SWITCH, T_CASE, T_DEFAULT, T_NEW,
    /* segni */
    T_LP, T_RP, T_LB, T_RB, T_LC, T_RC, T_COMMA, T_SEMI, T_COLON, T_DOT, T_QUEST, T_ARROW,
    T_ASSIGN, T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ, T_PERCENTEQ,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT, T_POW, T_INC, T_DEC,
    T_EQ, T_NE, T_LT, T_LE, T_GT, T_GE, T_AND, T_OR, T_NOT,
};

static const char *const KW[] = { "let", "const", "var", "function", "return", "if", "else", "while", "do", "for", "of",
                                  "in", "break", "continue", "true", "false", "null", "undefined", "typeof", "switch",
                                  "case", "default", "new" };

typedef struct {
    int t;
    const char *s;                      /* nel sorgente */
    int len;
    float num;
    int line;
} token;

typedef struct {
    const char *src, *p, *end;
    int line;
    token tok;                          /* quello corrente */
} lexer;

typedef struct fstate fstate;

typedef struct {
    ns_vm *vm;
    lexer lx;
    fstate *fs;
    char *err;
    size_t errn;
    jmp_buf jb;
    char sbuf[512];                     /* una stringa letterale decodificata */
    size_t slen;
    uint16_t hoist[HOIST_MAX][2];       /* funzioni del primo livello: (costante della chiusura, nome) */
    int nhoist;
} comp;

static void cerror(comp *c, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));

static void cerror(comp *c, const char *fmt, ...)
{
    char m[100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    snprintf(c->err, c->errn, "line %d: %s", c->lx.tok.line ? c->lx.tok.line : c->lx.line, m);
    longjmp(c->jb, 1);
}

static bool is_id(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '$';
}

static void skip_space(lexer *lx)
{
    for (;;) {
        while (lx->p < lx->end && (*lx->p == ' ' || *lx->p == '\t' || *lx->p == '\r' || *lx->p == '\n')) {
            if (*lx->p == '\n') {
                lx->line++;
            }
            lx->p++;
        }
        if (lx->p + 1 < lx->end && lx->p[0] == '/' && lx->p[1] == '/') {
            while (lx->p < lx->end && *lx->p != '\n') {
                lx->p++;
            }
            continue;
        }
        if (lx->p + 1 < lx->end && lx->p[0] == '/' && lx->p[1] == '*') {
            lx->p += 2;
            while (lx->p + 1 < lx->end && !(lx->p[0] == '*' && lx->p[1] == '/')) {
                if (*lx->p == '\n') {
                    lx->line++;
                }
                lx->p++;
            }
            lx->p += 2;
            continue;
        }
        return;
    }
}

/* una stringa fra virgolette, decodificata in c->sbuf */
static void read_string(comp *c, char q)
{
    lexer *lx = &c->lx;
    c->slen = 0;
    while (lx->p < lx->end && *lx->p != q) {
        char ch = *lx->p++;
        if (ch == '\n') {
            cerror(c, "unterminated string");
        }
        if (ch == '\\' && lx->p < lx->end) {
            ch = *lx->p++;
            switch (ch) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '0': ch = 0; break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 0; i < 4 && lx->p < lx->end; i++) {
                    const char h = *lx->p++;
                    cp = cp * 16 + (unsigned) (h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                }
                /* in UTF-8 */
                if (cp < 0x80) {
                    ch = (char) cp;
                } else {
                    if (c->slen + 3 >= sizeof(c->sbuf)) {
                        cerror(c, "string too long");
                    }
                    if (cp < 0x800) {
                        c->sbuf[c->slen++] = (char) (0xC0 | cp >> 6);
                    } else {
                        c->sbuf[c->slen++] = (char) (0xE0 | cp >> 12);
                        c->sbuf[c->slen++] = (char) (0x80 | ((cp >> 6) & 0x3F));
                    }
                    ch = (char) (0x80 | (cp & 0x3F));
                }
                break;
            }
            default:
                break;                  /* \" \' \\ \` e il resto: il carattere */
            }
        }
        if (c->slen + 1 >= sizeof(c->sbuf)) {
            cerror(c, "string too long (max %d)", (int) sizeof(c->sbuf) - 1);
        }
        c->sbuf[c->slen++] = ch;
    }
    if (lx->p >= lx->end) {
        cerror(c, "unterminated string");
    }
    lx->p++;
    c->sbuf[c->slen] = 0;
}

static void next(comp *c)
{
    lexer *lx = &c->lx;
    skip_space(lx);
    token *t = &lx->tok;
    t->line = lx->line;
    t->s = lx->p;
    if (lx->p >= lx->end) {
        t->t = T_EOF;
        t->len = 0;
        return;
    }
    const char ch = *lx->p;
    if ((ch >= '0' && ch <= '9') || (ch == '.' && lx->p + 1 < lx->end && lx->p[1] >= '0' && lx->p[1] <= '9')) {
        char *e;
        double d;
        if (ch == '0' && lx->p + 1 < lx->end && (lx->p[1] | 32) == 'x') {
            d = (double) strtoul(lx->p + 2, &e, 16);
        } else {
            d = strtod(lx->p, &e);
        }
        t->t = T_NUM;
        t->num = (float) d;
        lx->p = e;
        t->len = (int) (lx->p - t->s);
        return;
    }
    if (is_id(ch)) {
        while (lx->p < lx->end && is_id(*lx->p)) {
            lx->p++;
        }
        t->len = (int) (lx->p - t->s);
        t->t = T_NAME;
        for (size_t i = 0; i < sizeof(KW) / sizeof(KW[0]); i++) {
            if ((int) strlen(KW[i]) == t->len && !memcmp(KW[i], t->s, (size_t) t->len)) {
                t->t = T_LET + (int) i;
                break;
            }
        }
        return;
    }
    lx->p++;
    const char n1 = lx->p < lx->end ? lx->p[0] : 0, n2 = lx->p + 1 < lx->end ? lx->p[1] : 0;
#define ONE(k) do { t->t = (k); t->len = (int) (lx->p - t->s); return; } while (0)
#define TWO(k) do { lx->p++; ONE(k); } while (0)
#define THREE(k) do { lx->p += 2; ONE(k); } while (0)
    switch (ch) {
    case '"':
    case '\'':
        read_string(c, ch);
        ONE(T_STR);
    case '`':
        ONE(T_TEMPLATE);
    case '(': ONE(T_LP);
    case ')': ONE(T_RP);
    case '[': ONE(T_LB);
    case ']': ONE(T_RB);
    case '{': ONE(T_LC);
    case '}': ONE(T_RC);
    case ',': ONE(T_COMMA);
    case ';': ONE(T_SEMI);
    case ':': ONE(T_COLON);
    case '.': ONE(T_DOT);
    case '?': ONE(T_QUEST);
    case '=':
        if (n1 == '=' && n2 == '=') THREE(T_EQ);
        if (n1 == '=') TWO(T_EQ);
        if (n1 == '>') TWO(T_ARROW);
        ONE(T_ASSIGN);
    case '!':
        if (n1 == '=' && n2 == '=') THREE(T_NE);
        if (n1 == '=') TWO(T_NE);
        ONE(T_NOT);
    case '+':
        if (n1 == '+') TWO(T_INC);
        if (n1 == '=') TWO(T_PLUSEQ);
        ONE(T_PLUS);
    case '-':
        if (n1 == '-') TWO(T_DEC);
        if (n1 == '=') TWO(T_MINUSEQ);
        ONE(T_MINUS);
    case '*':
        if (n1 == '*') TWO(T_POW);
        if (n1 == '=') TWO(T_STAREQ);
        ONE(T_STAR);
    case '/':
        if (n1 == '=') TWO(T_SLASHEQ);
        ONE(T_SLASH);
    case '%':
        if (n1 == '=') TWO(T_PERCENTEQ);
        ONE(T_PERCENT);
    case '<':
        if (n1 == '=') TWO(T_LE);
        ONE(T_LT);
    case '>':
        if (n1 == '=') TWO(T_GE);
        ONE(T_GT);
    case '&':
        if (n1 == '&') TWO(T_AND);
        break;
    case '|':
        if (n1 == '|') TWO(T_OR);
        break;
    default:
        break;
    }
    cerror(c, "unexpected character '%c'", ch);
}

static bool accept(comp *c, int t)
{
    if (c->lx.tok.t == t) {
        next(c);
        return true;
    }
    return false;
}

static void expect(comp *c, int t, const char *what)
{
    if (!accept(c, t)) {
        cerror(c, "expected %s near '%.*s'", what, c->lx.tok.len > 12 ? 12 : c->lx.tok.len, c->lx.tok.s);
    }
}

/* ---------------------------------------------------------------- codice */

enum {
    OP_NULL, OP_TRUE, OP_FALSE, OP_CONST, OP_POP, OP_DUP, OP_DUP2,
    OP_GETL, OP_SETL, OP_GETG, OP_SETG, OP_DEFG,
    OP_GETF, OP_SETF, OP_GETI, OP_SETI,
    OP_CALL, OP_CALLM, OP_RET, OP_RETNULL,
    OP_JMP, OP_JF, OP_JT, OP_JFK, OP_JTK,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_POW, OP_NEG, OP_NOT, OP_TYPEOF,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_ARRAY, OP_OBJECT, OP_CLOSURE, OP_LEN, OP_KEYS, OP_STR, OP_IN,
    OP_GETB,                            /* un nome del sistema gia' trovato (OP_GETG riscritto) */
    OP_NAME,                            /* una stringa del sorgente (dalla tabella dei nomi) */
};

typedef struct {
    uint16_t brk[PATCH_MAX], cont[PATCH_MAX];
    uint8_t nbrk, ncont;
    bool is_switch;
} loop;

struct fstate {
    fstate *up;
    proto *p;
    struct {
        const char *name;
        uint8_t len, block, slot;
    } loc[LOCALS_MAX];
    int nloc;
    int block;
    bool top;
    loop loops[LOOPS_MAX];
    int nloops;
};

/* un vettore del compilatore piu' grande */
static void *scratch_grow(ns_vm *vm, void *old, size_t oldn, size_t n)
{
    void *q = scratch(vm, n);
    if (old) {
        memcpy(q, old, oldn);
        scratch_free(vm, old);
    }
    return q;
}

static void emit(comp *c, uint8_t b)
{
    proto *p = c->fs->p;
    if (p->ncode == p->capcode) {
        const uint32_t cap = p->capcode ? p->capcode * 2 : 64;
        p->code = scratch_grow(c->vm, p->code, p->capcode, cap);
        p->capcode = cap;
    }
    p->code[p->ncode++] = b;
    /* la riga, per gli errori a esecuzione */
    const int line = c->lx.tok.line;
    if (!p->nlines || (int) (p->lines[p->nlines - 1] & 0xFFF) != (line & 0xFFF)) {
        if (p->nlines == p->caplines) {
            const uint16_t cap = p->caplines ? p->caplines * 2 : 16;
            p->lines = scratch_grow(c->vm, p->lines, p->caplines * 4u, cap * 4u);
            p->caplines = cap;
        }
        p->lines[p->nlines++] = (p->ncode - 1) << 12 | (uint32_t) (line & 0xFFF);
    }
}

static void emit16(comp *c, uint8_t op, int v)
{
    emit(c, op);
    emit(c, (uint8_t) (v & 0xFF));
    emit(c, (uint8_t) ((v >> 8) & 0xFF));
}

static int here(comp *c)
{
    return (int) c->fs->p->ncode;
}

static int emit_jump(comp *c, uint8_t op)
{
    emit16(c, op, 0);
    return here(c) - 2;
}

static void patch_to(comp *c, int at, int target)
{
    const int off = target - (at + 2);
    if (off < -32768 || off > 32767) {
        cerror(c, "function too long");
    }
    c->fs->p->code[at] = (uint8_t) (off & 0xFF);
    c->fs->p->code[at + 1] = (uint8_t) ((off >> 8) & 0xFF);
}

static void patch(comp *c, int at)
{
    patch_to(c, at, here(c));
}

static void emit_loop(comp *c, int target)
{
    emit16(c, OP_JMP, 0);
    patch_to(c, here(c) - 2, target);
}

static int add_const(comp *c, ns_val v)
{
    proto *p = c->fs->p;
    for (uint16_t i = 0; i < p->nk; i++) {
        if (vals_eq(p->k[i], v) && (v.t != NS_NUM || signbit(p->k[i].u.n) == signbit(v.u.n))) {
            return i;
        }
    }
    if (p->nk == p->capk) {
        /* solo numeri e funzioni interne (niente da tenere vivo per la raccolta) */
        const uint16_t cap = p->capk ? p->capk * 2 : 8;
        p->k = scratch_grow(c->vm, p->k, p->capk * sizeof(ns_val), cap * sizeof(ns_val));
        p->capk = cap;
    }
    if (p->nk >= 65535) {
        cerror(c, "too many constants");
    }
    p->k[p->nk] = v;
    return p->nk++;
}

/* un nome o una stringa del sorgente nella tabella della macchina (una copia sola per tutto lo script) */
static int name_const(comp *c, const char *s, int len)
{
    ns_vm *vm = c->vm;
    for (uint16_t i = 0; i < vm->nnames; i++) {
        const nstr *x = vm->names[i];
        if (x->len == (uint32_t) len && !memcmp(x->s, s, (size_t) len)) {
            return i;
        }
    }
    if (vm->nnames == 65535) {
        cerror(c, "too many names and strings");
    }
    const ns_val v = ns_str(vm, s, (size_t) len);
    vm->stack[vm->sp++] = v;
    if (vm->nnames == vm->capnames) {
        const uint16_t cap = vm->capnames ? (vm->capnames > 32767 ? 65535 : vm->capnames * 2) : 32;
        vm->names = raw_realloc(vm, vm->names, vm->capnames * sizeof(nstr *), cap * sizeof(nstr *));
        vm->capnames = cap;
    }
    vm->sp--;
    vm->names[vm->nnames] = v.u.o;
    return vm->nnames++;
}

static void emit_num(comp *c, float n)
{
    emit16(c, OP_CONST, add_const(c, ns_num(n)));
}

/* ---------------------------------------------------------------- variabili */

enum { E_VAL, E_LOCAL, E_GLOBAL, E_MEMBER, E_INDEX };

typedef struct {
    int kind;
    int a, b;                           /* LOCAL: profondita', posto; GLOBAL/MEMBER: costante del nome */
} expr;

static int declare_local(comp *c, const char *name, int len)
{
    fstate *fs = c->fs;
    if (fs->nloc >= LOCALS_MAX || fs->p->nlocals >= 255 || len > 255) {
        cerror(c, "too many variables in a function");
    }
    const int slot = fs->p->nlocals++;
    fs->loc[fs->nloc].name = name;
    fs->loc[fs->nloc].len = (uint8_t) len;
    fs->loc[fs->nloc].block = (uint8_t) fs->block;
    fs->loc[fs->nloc].slot = (uint8_t) slot;
    fs->nloc++;
    return slot;
}

static expr resolve(comp *c, const char *name, int len)
{
    int depth = 0;
    for (fstate *fs = c->fs; fs; fs = fs->up, depth++) {
        for (int i = fs->nloc - 1; i >= 0; i--) {
            if (fs->loc[i].len == len && !memcmp(fs->loc[i].name, name, (size_t) len)) {
                return (expr) { E_LOCAL, depth, fs->loc[i].slot };
            }
        }
    }
    return (expr) { E_GLOBAL, name_const(c, name, len), 0 };
}

static void discharge(comp *c, expr *e)
{
    switch (e->kind) {
    case E_LOCAL:
        emit(c, OP_GETL);
        emit(c, (uint8_t) e->a);
        emit(c, (uint8_t) e->b);
        break;
    case E_GLOBAL:
        emit16(c, OP_GETG, e->a);
        break;
    case E_MEMBER:
        emit16(c, OP_GETF, e->a);
        break;
    case E_INDEX:
        emit(c, OP_GETI);
        break;
    default:
        break;
    }
    e->kind = E_VAL;
}

/* il valore in cima alla pila nella variabile (resta in cima) */
static void store(comp *c, const expr *e)
{
    switch (e->kind) {
    case E_LOCAL:
        emit(c, OP_SETL);
        emit(c, (uint8_t) e->a);
        emit(c, (uint8_t) e->b);
        break;
    case E_GLOBAL:
        emit16(c, OP_SETG, e->a);
        break;
    case E_MEMBER:
        emit16(c, OP_SETF, e->a);
        break;
    case E_INDEX:
        emit(c, OP_SETI);
        break;
    default:
        cerror(c, "invalid assignment target");
    }
}

/* ---------------------------------------------------------------- espressioni */

static void expression(comp *c);
static void assignment(comp *c, expr *e);
static void statement(comp *c);

/* l'oggetto dei campi base (obj e chiave restano sulla pila) per un'assegnazione composta */
static void dup_target(comp *c, const expr *e)
{
    if (e->kind == E_MEMBER) {
        emit(c, OP_DUP);
    } else if (e->kind == E_INDEX) {
        emit(c, OP_DUP2);
    }
}

static int arguments(comp *c)
{
    int n = 0;
    if (!accept(c, T_RP)) {
        do {
            if (c->lx.tok.t == T_RP) {
                break;                  /* virgola finale */
            }
            expression(c);
            if (++n > 32) {
                cerror(c, "too many arguments");
            }
        } while (accept(c, T_COMMA));
        expect(c, T_RP, "')'");
    }
    return n;
}

/* dopo '(' : guarda se e' l'inizio di una funzione freccia ( ... ) => */
static bool arrow_ahead(comp *c)
{
    lexer save = c->lx;
    /* un errore di lessico guardando avanti (un template, un carattere strano) vuol dire "no" */
    jmp_buf outer;
    memcpy(outer, c->jb, sizeof(jmp_buf));
    if (setjmp(c->jb)) {
        memcpy(c->jb, outer, sizeof(jmp_buf));
        c->err[0] = 0;
        c->lx = save;
        return false;
    }
    int depth = 1;
    while (depth > 0) {
        next(c);
        if (c->lx.tok.t == T_EOF || c->lx.tok.t == T_TEMPLATE) {
            memcpy(c->jb, outer, sizeof(jmp_buf));
            c->lx = save;
            return false;
        }
        if (c->lx.tok.t == T_LP || c->lx.tok.t == T_LB || c->lx.tok.t == T_LC) {
            depth++;
        } else if (c->lx.tok.t == T_RP || c->lx.tok.t == T_RB || c->lx.tok.t == T_RC) {
            depth--;
        }
    }
    next(c);
    const bool arrow = c->lx.tok.t == T_ARROW;
    memcpy(c->jb, outer, sizeof(jmp_buf));
    c->lx = save;
    return arrow;
}

/* funzione (function o freccia): i parametri sono gia' il token corrente (dopo la '(' o il nome solo) */
static void function_literal(comp *c, bool arrow, bool single_param);

static void template_literal(comp *c)
{
    /* il lessico e' subito dopo la ` : si legge a mano fino alla ` o a ${ */
    lexer *lx = &c->lx;
    bool first = true;
    for (;;) {
        c->slen = 0;
        while (lx->p < lx->end && *lx->p != '`' && !(lx->p[0] == '$' && lx->p + 1 < lx->end && lx->p[1] == '{')) {
            char ch = *lx->p++;
            if (ch == '\n') {
                lx->line++;
            }
            if (ch == '\\' && lx->p < lx->end) {
                ch = *lx->p++;
                ch = ch == 'n' ? '\n' : ch == 't' ? '\t' : ch;
            }
            if (c->slen + 1 >= sizeof(c->sbuf)) {
                cerror(c, "template too long");
            }
            c->sbuf[c->slen++] = ch;
        }
        if (lx->p >= lx->end) {
            cerror(c, "unterminated template");
        }
        emit16(c, OP_NAME, name_const(c, c->sbuf, (int) c->slen));
        if (!first) {
            emit(c, OP_ADD);
        }
        first = false;
        if (*lx->p == '`') {
            lx->p++;
            next(c);
            return;
        }
        lx->p += 2;                     /* ${ */
        next(c);
        expression(c);
        emit(c, OP_STR);
        emit(c, OP_ADD);
        if (c->lx.tok.t != T_RC) {
            cerror(c, "expected '}' in template");
        }
        /* si riprende dal carattere dopo la } */
        lx->p = c->lx.tok.s + 1;
    }
}

static void primary(comp *c, expr *e)
{
    token t = c->lx.tok;
    e->kind = E_VAL;
    switch (t.t) {
    case T_NUM:
        next(c);
        emit_num(c, t.num);
        return;
    case T_STR:
        emit16(c, OP_NAME, name_const(c, c->sbuf, (int) c->slen));
        next(c);
        return;
    case T_TEMPLATE:
        template_literal(c);
        return;
    case T_TRUE:
        next(c);
        emit(c, OP_TRUE);
        return;
    case T_FALSE:
        next(c);
        emit(c, OP_FALSE);
        return;
    case T_NULL:
    case T_UNDEFINED:
        next(c);
        emit(c, OP_NULL);
        return;
    case T_NAME:
        next(c);
        if (c->lx.tok.t == T_ARROW) {
            /* x => ... */
            c->lx.tok = t;              /* il nome del parametro, rimesso come token corrente */
            function_literal(c, true, true);
            return;
        }
        *e = resolve(c, t.s, t.len);
        return;
    case T_LP:
        if (arrow_ahead(c)) {
            next(c);
            function_literal(c, true, false);
            return;
        }
        next(c);
        expression(c);
        expect(c, T_RP, "')'");
        return;
    case T_LB: {
        next(c);
        int n = 0;
        while (c->lx.tok.t != T_RB) {
            expression(c);
            n++;
            if (!accept(c, T_COMMA)) {
                break;
            }
        }
        expect(c, T_RB, "']'");
        emit16(c, OP_ARRAY, n);
        return;
    }
    case T_LC: {
        next(c);
        int n = 0;
        while (c->lx.tok.t != T_RC) {
            const token k = c->lx.tok;
            if (k.t == T_STR) {
                emit16(c, OP_NAME, name_const(c, c->sbuf, (int) c->slen));
                next(c);
            } else if (k.t == T_NUM) {
                char b[24];
                const size_t bl = fmt_num(k.num, b, sizeof(b));
                emit16(c, OP_NAME, name_const(c, b, (int) bl));
                next(c);
            } else if (k.t == T_NAME || (k.t >= T_LET && k.t <= T_NEW)) {
                emit16(c, OP_NAME, name_const(c, k.s, k.len));
                next(c);
            } else {
                cerror(c, "bad object key");
            }
            if (accept(c, T_COLON)) {
                expression(c);
            } else if (k.t == T_NAME && (c->lx.tok.t == T_COMMA || c->lx.tok.t == T_RC)) {
                expr v = resolve(c, k.s, k.len);      /* { a } */
                discharge(c, &v);
            } else if (k.t == T_NAME && c->lx.tok.t == T_LP) {
                next(c);                               /* { f() {...} } */
                function_literal(c, false, false);
            } else {
                cerror(c, "expected ':' in object");
            }
            n++;
            if (!accept(c, T_COMMA)) {
                break;
            }
        }
        expect(c, T_RC, "'}'");
        emit16(c, OP_OBJECT, n);
        return;
    }
    case T_FUNCTION: {
        next(c);
        const token nm = c->lx.tok;
        if (nm.t == T_NAME) {
            next(c);
        }
        expect(c, T_LP, "'('");
        function_literal(c, false, false);
        return;
    }
    case T_NEW:
        /* new X(...) e' X(...): Array, Date... quello che il sistema da' come funzione */
        next(c);
        primary(c, e);
        return;
    default:
        cerror(c, "unexpected '%.*s'", t.len > 12 ? 12 : t.len, t.s ? t.s : "");
    }
}

static void postfix(comp *c, expr *e)
{
    primary(c, e);
    for (;;) {
        const int t = c->lx.tok.t;
        if (t == T_DOT) {
            next(c);
            if (c->lx.tok.t < T_NAME) {
                cerror(c, "expected a name after '.'");
            }
            discharge(c, e);
            const token nm = c->lx.tok;
            next(c);
            if (c->lx.tok.t == T_LP) {
                /* metodo: obj.f(...) */
                next(c);
                const int k = name_const(c, nm.s, nm.len);
                const int n = arguments(c);
                emit16(c, OP_CALLM, k);
                emit(c, (uint8_t) n);
                e->kind = E_VAL;
                continue;
            }
            e->kind = E_MEMBER;
            e->a = name_const(c, nm.s, nm.len);
        } else if (t == T_LB) {
            next(c);
            discharge(c, e);
            expression(c);
            expect(c, T_RB, "']'");
            e->kind = E_INDEX;
        } else if (t == T_LP) {
            next(c);
            discharge(c, e);
            const int n = arguments(c);
            emit(c, OP_CALL);
            emit(c, (uint8_t) n);
            e->kind = E_VAL;
        } else if (t == T_INC || t == T_DEC) {
            /* x++: il valore di prima */
            if (e->kind == E_VAL) {
                cerror(c, "invalid increment");
            }
            next(c);
            if (e->kind == E_LOCAL || e->kind == E_GLOBAL) {
                expr v = *e;
                discharge(c, &v);
                emit(c, OP_DUP);
                emit_num(c, 1);
                emit(c, t == T_INC ? OP_ADD : OP_SUB);
                store(c, e);
                emit(c, OP_POP);
            } else {
                /* su un campo vale come ++x (il valore dopo) */
                dup_target(c, e);
                expr v = *e;
                discharge(c, &v);
                emit_num(c, 1);
                emit(c, t == T_INC ? OP_ADD : OP_SUB);
                store(c, e);
            }
            e->kind = E_VAL;
        } else {
            return;
        }
    }
}

static void unary(comp *c, expr *e)
{
    const int t = c->lx.tok.t;
    if (t == T_NOT || t == T_MINUS || t == T_PLUS || t == T_TYPEOF) {
        next(c);
        unary(c, e);
        discharge(c, e);
        if (t == T_NOT) {
            emit(c, OP_NOT);
        } else if (t == T_MINUS) {
            emit(c, OP_NEG);
        } else if (t == T_PLUS) {
            emit(c, OP_NEG);            /* +x: il numero (-(-x)) */
            emit(c, OP_NEG);
        } else {
            emit(c, OP_TYPEOF);
        }
        return;
    }
    if (t == T_INC || t == T_DEC) {
        next(c);
        unary(c, e);
        if (e->kind == E_VAL) {
            cerror(c, "invalid increment");
        }
        dup_target(c, e);
        expr v = *e;
        discharge(c, &v);
        emit_num(c, 1);
        emit(c, t == T_INC ? OP_ADD : OP_SUB);
        store(c, e);
        e->kind = E_VAL;
        return;
    }
    postfix(c, e);
}

/* precedenze: piu' alto lega di piu' */
static int binprec(int t)
{
    switch (t) {
    case T_OR: return 1;
    case T_AND: return 2;
    case T_EQ: case T_NE: return 3;
    case T_LT: case T_LE: case T_GT: case T_GE: case T_IN: return 4;
    case T_PLUS: case T_MINUS: return 5;
    case T_STAR: case T_SLASH: case T_PERCENT: return 6;
    case T_POW: return 7;
    default: return 0;
    }
}

static void binary(comp *c, expr *e, int minprec)
{
    unary(c, e);
    for (;;) {
        const int t = c->lx.tok.t, p = binprec(t);
        if (!p || p < minprec) {
            return;
        }
        next(c);
        discharge(c, e);
        if (t == T_AND || t == T_OR) {
            const int j = emit_jump(c, t == T_AND ? OP_JFK : OP_JTK);
            expr r;
            binary(c, &r, p + 1);
            discharge(c, &r);
            patch(c, j);
            continue;
        }
        expr r;
        binary(c, &r, t == T_POW ? p : p + 1);  /* ** a destra */
        discharge(c, &r);
        static const uint8_t OPS[] = {
            [T_PLUS] = OP_ADD, [T_MINUS] = OP_SUB, [T_STAR] = OP_MUL, [T_SLASH] = OP_DIV, [T_PERCENT] = OP_MOD,
            [T_POW] = OP_POW, [T_EQ] = OP_EQ, [T_NE] = OP_NE, [T_LT] = OP_LT, [T_LE] = OP_LE, [T_GT] = OP_GT,
            [T_GE] = OP_GE, [T_IN] = OP_IN,
        };
        emit(c, OPS[t]);
    }
}

static void conditional(comp *c, expr *e)
{
    binary(c, e, 1);
    if (c->lx.tok.t != T_QUEST) {
        return;
    }
    next(c);
    discharge(c, e);
    const int jf = emit_jump(c, OP_JF);
    expression(c);
    const int jend = emit_jump(c, OP_JMP);
    patch(c, jf);
    expect(c, T_COLON, "':'");
    expr r;
    assignment(c, &r);
    discharge(c, &r);
    patch(c, jend);
    e->kind = E_VAL;
}

static void assignment(comp *c, expr *e)
{
    if (stack_deep(c->vm)) {
        cerror(c, "code nested too deeply");
    }
    conditional(c, e);
    const int t = c->lx.tok.t;
    if (t == T_ASSIGN) {
        if (e->kind == E_VAL) {
            cerror(c, "invalid assignment target");
        }
        next(c);
        expr r;
        assignment(c, &r);
        discharge(c, &r);
        store(c, e);
        e->kind = E_VAL;
    } else if (t >= T_PLUSEQ && t <= T_PERCENTEQ) {
        if (e->kind == E_VAL) {
            cerror(c, "invalid assignment target");
        }
        next(c);
        dup_target(c, e);
        expr old = *e;
        discharge(c, &old);
        expr r;
        assignment(c, &r);
        discharge(c, &r);
        static const uint8_t OPS[] = { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD };
        emit(c, OPS[t - T_PLUSEQ]);
        store(c, e);
        e->kind = E_VAL;
    }
}

static void expression(comp *c)
{
    expr e;
    assignment(c, &e);
    discharge(c, &e);
}

/* ---------------------------------------------------------------- funzioni */

/* una funzione da compilare, nella memoria del compilatore */
static proto *new_proto(comp *c)
{
    proto *p = scratch(c->vm, sizeof(proto));
    memset(p, 0, sizeof(*p));
    return p;
}

static void proto_drop(ns_vm *vm, proto *p)
{
    if (p) {
        scratch_free(vm, p->code);
        scratch_free(vm, p->k);
        scratch_free(vm, p->lines);
        scratch_free(vm, p);
    }
}

/* le righe compresse: un byte per cambio (riga in piu' 0..3, pc in piu' 0..63), se no 0xFF e due int16 */
static uint16_t lmap_put(const proto *p, uint8_t *out)
{
    uint16_t n = 0;
    uint32_t pc = 0;
    int line = 0;
    for (uint16_t i = 0; i < p->nlines; i++) {
        const uint32_t at = p->lines[i] >> 12;
        const int l = (int) (p->lines[i] & 0xFFF);
        const uint32_t dpc = at - pc;
        const int dl = l - line;
        if (dpc < 64 && dl >= 0 && dl <= 3 && !(dl == 3 && dpc == 63)) {
            if (out) {
                out[n] = (uint8_t) (dl << 6 | (int) dpc);
            }
            n++;
        } else {
            if (out) {
                out[n] = 0xFF;
                out[n + 1] = (uint8_t) (dpc & 0xFF);
                out[n + 2] = (uint8_t) ((dpc >> 8) & 0xFF);
                out[n + 3] = (uint8_t) (dl & 0xFF);
                out[n + 4] = (uint8_t) ((dl >> 8) & 0xFF);
            }
            n += 5;
        }
        pc = at;
        line = l;
    }
    return n;
}

/* finita: un blocco solo nel mucchio dello script (intestazione, costanti, codice, righe); quella del
   compilatore si rende */
static proto *proto_finish(comp *c, proto *p)
{
    ns_vm *vm = c->vm;
    const uint16_t nl = lmap_put(p, NULL);
    const size_t size = sizeof(proto) + p->nk * sizeof(ns_val) + p->ncode + nl;
    proto *q = raw_alloc(vm, size);
    memset(q, 0, sizeof(*q));
    q->k = (ns_val *) (q + 1);
    q->code = (uint8_t *) (q->k + p->nk);
    q->lmap = q->code + p->ncode;
    if (p->nk) {
        memcpy(q->k, p->k, p->nk * sizeof(ns_val));
    }
    memcpy(q->code, p->code, p->ncode);
    lmap_put(p, q->lmap);
    q->ncode = p->ncode;
    q->nk = p->nk;
    q->nlmap = nl;
    q->nparams = p->nparams;
    q->nlocals = p->nlocals;
    q->next = vm->protos;
    vm->protos = q;
    proto_drop(vm, p);
    return q;
}

static void block_begin(comp *c)
{
    if (++c->fs->block > 200) {
        cerror(c, "blocks nested too deep");
    }
}

static void block_end(comp *c)
{
    fstate *fs = c->fs;
    while (fs->nloc > 0 && fs->loc[fs->nloc - 1].block >= fs->block) {
        fs->nloc--;
    }
    fs->block--;
}

static void function_literal(comp *c, bool arrow, bool single_param)
{
    fstate *fs = scratch(c->vm, sizeof(fstate));
    memset(fs, 0, sizeof(*fs));
    fs->up = c->fs;
    fs->p = new_proto(c);
    c->fs = fs;
    /* parametri */
    if (single_param) {
        /* x => ...: il lessico e' gia' dopo la freccia, il token corrente e' il nome rimesso li' */
        declare_local(c, c->lx.tok.s, c->lx.tok.len);
        fs->p->nparams = 1;
        next(c);                        /* il primo token del corpo */
    } else {
        while (c->lx.tok.t != T_RP) {
            if (c->lx.tok.t != T_NAME) {
                cerror(c, "expected a parameter name");
            }
            declare_local(c, c->lx.tok.s, c->lx.tok.len);
            fs->p->nparams++;
            next(c);
            if (accept(c, T_ASSIGN)) {
                cerror(c, "default parameter values are not supported");
            }
            if (!accept(c, T_COMMA)) {
                break;
            }
        }
        expect(c, T_RP, "')'");
    }
    if (arrow && !single_param) {
        expect(c, T_ARROW, "'=>'");
    }
    if (arrow && c->lx.tok.t != T_LC) {
        expression(c);                  /* (x) => espressione */
        emit(c, OP_RET);
    } else {
        expect(c, T_LC, "'{'");
        while (c->lx.tok.t != T_RC && c->lx.tok.t != T_EOF) {
            statement(c);
        }
        expect(c, T_RC, "'}'");
        emit(c, OP_RETNULL);
    }
    /* finita: nel mucchio dello script, poi costante "grezza" (tipo 0xFF, solo per OP_CLOSURE) di chi la contiene.
       c->fs resta su questa finche' non e' finita: un errore a meta' la rende con le altre (compile) */
    proto *p = proto_finish(c, fs->p);
    fs->p = NULL;
    c->fs = fs->up;
    scratch_free(c->vm, fs);
    ns_val pv = { .t = 0xFF };
    pv.u.o = p;
    emit16(c, OP_CLOSURE, add_const(c, pv));
}

/* ---------------------------------------------------------------- istruzioni */

static void declare_var(comp *c, const char *name, int len)
{
    /* il valore e' in cima alla pila */
    if (c->fs->top && c->fs->block == 0) {
        emit16(c, OP_DEFG, name_const(c, name, len));
    } else {
        const int slot = declare_local(c, name, len);
        emit(c, OP_SETL);
        emit(c, 0);
        emit(c, (uint8_t) slot);
        emit(c, OP_POP);
    }
}

static void var_decl(comp *c)
{
    do {
        if (c->lx.tok.t != T_NAME) {
            if (c->lx.tok.t == T_LB || c->lx.tok.t == T_LC) {
                cerror(c, "destructuring is not supported");
            }
            cerror(c, "expected a variable name");
        }
        const token nm = c->lx.tok;
        next(c);
        if (accept(c, T_ASSIGN)) {
            expression(c);
        } else {
            emit(c, OP_NULL);
        }
        declare_var(c, nm.s, nm.len);
    } while (accept(c, T_COMMA));
}

static void semicolon(comp *c)
{
    accept(c, T_SEMI);
}

static loop *loop_push(comp *c, bool sw)
{
    fstate *fs = c->fs;
    if (fs->nloops >= LOOPS_MAX) {
        cerror(c, "loops nested too deep");
    }
    loop *l = &fs->loops[fs->nloops++];
    memset(l, 0, sizeof(*l));
    l->is_switch = sw;
    return l;
}

static void loop_pop(comp *c, int cont_target)
{
    fstate *fs = c->fs;
    loop *l = &fs->loops[--fs->nloops];
    for (int i = 0; i < l->ncont; i++) {
        patch_to(c, l->cont[i], cont_target);
    }
    for (int i = 0; i < l->nbrk; i++) {
        patch(c, l->brk[i]);
    }
}

static void statement(comp *c)
{
    if (stack_deep(c->vm)) {
        cerror(c, "code nested too deeply");
    }
    const int t = c->lx.tok.t;
    switch (t) {
    case T_SEMI:
        next(c);
        return;
    case T_LC:
        next(c);
        block_begin(c);
        while (c->lx.tok.t != T_RC && c->lx.tok.t != T_EOF) {
            statement(c);
        }
        expect(c, T_RC, "'}'");
        block_end(c);
        return;
    case T_LET:
    case T_CONST:
    case T_VAR:
        next(c);
        var_decl(c);
        semicolon(c);
        return;
    case T_FUNCTION: {
        next(c);
        const token nm = c->lx.tok;
        if (nm.t != T_NAME) {
            cerror(c, "expected a function name");
        }
        next(c);
        expect(c, T_LP, "'('");
        if (!(c->fs->top && c->fs->block == 0)) {
            /* il nome prima del corpo: la funzione puo' chiamare se stessa */
            const int slot = declare_local(c, nm.s, nm.len);
            function_literal(c, false, false);
            emit(c, OP_SETL);
            emit(c, 0);
            emit(c, (uint8_t) slot);
            emit(c, OP_POP);
            return;
        }
        function_literal(c, false, false);
        /* al primo livello le funzioni ci sono prima di ogni istruzione (come in JavaScript): la chiusura va
           nel preludio (compile), non qui */
        proto *mp = c->fs->p;
        if (c->nhoist < HOIST_MAX) {
            mp->ncode -= 3;
            c->hoist[c->nhoist][0] = (uint16_t) (mp->code[mp->ncode + 1] | mp->code[mp->ncode + 2] << 8);
            c->hoist[c->nhoist][1] = (uint16_t) name_const(c, nm.s, nm.len);
            c->nhoist++;
            while (mp->nlines && (mp->lines[mp->nlines - 1] >> 12) >= mp->ncode) {
                mp->nlines--;
            }
            return;
        }
        emit16(c, OP_DEFG, name_const(c, nm.s, nm.len));
        return;
    }
    case T_RETURN:
        next(c);
        if (c->fs->top) {
            cerror(c, "return outside a function");
        }
        if (c->lx.tok.t == T_SEMI || c->lx.tok.t == T_RC) {
            emit(c, OP_RETNULL);
        } else {
            expression(c);
            emit(c, OP_RET);
        }
        semicolon(c);
        return;
    case T_IF: {
        next(c);
        expect(c, T_LP, "'('");
        expression(c);
        expect(c, T_RP, "')'");
        const int jf = emit_jump(c, OP_JF);
        statement(c);
        if (accept(c, T_ELSE)) {
            const int jend = emit_jump(c, OP_JMP);
            patch(c, jf);
            statement(c);
            patch(c, jend);
        } else {
            patch(c, jf);
        }
        return;
    }
    case T_WHILE: {
        next(c);
        const int start = here(c);
        expect(c, T_LP, "'('");
        expression(c);
        expect(c, T_RP, "')'");
        const int jf = emit_jump(c, OP_JF);
        loop_push(c, false);
        statement(c);
        emit_loop(c, start);
        patch(c, jf);
        loop_pop(c, start);
        return;
    }
    case T_DO: {
        next(c);
        const int start = here(c);
        loop_push(c, false);
        statement(c);
        const int cont = here(c);
        expect(c, T_WHILE, "'while'");
        expect(c, T_LP, "'('");
        expression(c);
        expect(c, T_RP, "')'");
        const int jt = emit_jump(c, OP_JT);
        patch_to(c, jt, start);
        loop_pop(c, cont);
        semicolon(c);
        return;
    }
    case T_FOR: {
        next(c);
        expect(c, T_LP, "'('");
        block_begin(c);
        /* for (let x of a) / for (let k in o) */
        if (c->lx.tok.t == T_LET || c->lx.tok.t == T_CONST || c->lx.tok.t == T_VAR || c->lx.tok.t == T_NAME) {
            lexer save = c->lx;
            if (c->lx.tok.t != T_NAME) {
                next(c);
            }
            const token nm = c->lx.tok;
            next(c);
            if (nm.t == T_NAME && (c->lx.tok.t == T_OF || c->lx.tok.t == T_IN)) {
                const bool keys = c->lx.tok.t == T_IN;
                next(c);
                const int arr = declare_local(c, "", 0), idx = declare_local(c, "", 0);
                expression(c);
                if (keys) {
                    emit(c, OP_KEYS);
                }
                emit(c, OP_SETL); emit(c, 0); emit(c, (uint8_t) arr); emit(c, OP_POP);
                emit_num(c, 0);
                emit(c, OP_SETL); emit(c, 0); emit(c, (uint8_t) idx); emit(c, OP_POP);
                expect(c, T_RP, "')'");
                const int var = declare_local(c, nm.s, nm.len);
                const int cond = here(c);
                emit(c, OP_GETL); emit(c, 0); emit(c, (uint8_t) idx);
                emit(c, OP_GETL); emit(c, 0); emit(c, (uint8_t) arr);
                emit(c, OP_LEN);
                emit(c, OP_LT);
                const int jf = emit_jump(c, OP_JF);
                emit(c, OP_GETL); emit(c, 0); emit(c, (uint8_t) arr);
                emit(c, OP_GETL); emit(c, 0); emit(c, (uint8_t) idx);
                emit(c, OP_GETI);
                emit(c, OP_SETL); emit(c, 0); emit(c, (uint8_t) var); emit(c, OP_POP);
                loop_push(c, false);
                statement(c);
                const int cont = here(c);
                emit(c, OP_GETL); emit(c, 0); emit(c, (uint8_t) idx);
                emit_num(c, 1);
                emit(c, OP_ADD);
                emit(c, OP_SETL); emit(c, 0); emit(c, (uint8_t) idx); emit(c, OP_POP);
                emit_loop(c, cond);
                patch(c, jf);
                loop_pop(c, cont);
                block_end(c);
                return;
            }
            c->lx = save;
        }
        /* for (init; cond; passo) */
        if (c->lx.tok.t == T_LET || c->lx.tok.t == T_CONST || c->lx.tok.t == T_VAR) {
            next(c);
            /* dentro un for le variabili sono del ciclo anche al primo livello */
            const bool top = c->fs->top;
            c->fs->top = false;
            var_decl(c);
            c->fs->top = top;
        } else if (c->lx.tok.t != T_SEMI) {
            expression(c);
            emit(c, OP_POP);
        }
        expect(c, T_SEMI, "';'");
        const int cond = here(c);
        int jf = -1;
        if (c->lx.tok.t != T_SEMI) {
            expression(c);
            jf = emit_jump(c, OP_JF);
        }
        expect(c, T_SEMI, "';'");
        const int jbody = emit_jump(c, OP_JMP);
        const int step = here(c);
        if (c->lx.tok.t != T_RP) {
            expression(c);
            emit(c, OP_POP);
        }
        emit_loop(c, cond);
        expect(c, T_RP, "')'");
        patch(c, jbody);
        loop_push(c, false);
        statement(c);
        emit_loop(c, step);
        if (jf >= 0) {
            patch(c, jf);
        }
        loop_pop(c, step);
        block_end(c);
        return;
    }
    case T_BREAK:
    case T_CONTINUE: {
        next(c);
        fstate *fs = c->fs;
        int i = fs->nloops - 1;
        if (t == T_CONTINUE) {
            while (i >= 0 && fs->loops[i].is_switch) {
                i--;
            }
        }
        if (i < 0) {
            cerror(c, t == T_BREAK ? "break outside a loop" : "continue outside a loop");
        }
        loop *l = &fs->loops[i];
        const int j = emit_jump(c, OP_JMP);
        if (t == T_BREAK) {
            if (l->nbrk >= PATCH_MAX) {
                cerror(c, "too many breaks");
            }
            l->brk[l->nbrk++] = j;
        } else {
            if (l->ncont >= PATCH_MAX) {
                cerror(c, "too many continues");
            }
            l->cont[l->ncont++] = j;
        }
        semicolon(c);
        return;
    }
    case T_SWITCH: {
        next(c);
        expect(c, T_LP, "'('");
        block_begin(c);
        const int tmp = declare_local(c, "", 0);
        expression(c);
        emit(c, OP_SETL); emit(c, 0); emit(c, (uint8_t) tmp); emit(c, OP_POP);
        expect(c, T_RP, "')'");
        expect(c, T_LC, "'{'");
        loop_push(c, true);
        int pending = -1, fall = -1, default_at = -1;
        bool any = false;
        while (c->lx.tok.t != T_RC && c->lx.tok.t != T_EOF) {
            if (accept(c, T_CASE)) {
                /* dal corpo di prima (se c'e'): si salta il confronto */
                fall = any ? emit_jump(c, OP_JMP) : -1;
                any = true;
                if (pending >= 0) {
                    patch(c, pending);
                }
                emit(c, OP_GETL); emit(c, 0); emit(c, (uint8_t) tmp);
                expression(c);
                emit(c, OP_EQ);
                pending = emit_jump(c, OP_JF);
                expect(c, T_COLON, "':'");
                if (fall >= 0) {
                    patch(c, fall);
                }
            } else if (accept(c, T_DEFAULT)) {
                expect(c, T_COLON, "':'");
                default_at = here(c);
                any = true;
            } else {
                statement(c);
            }
        }
        expect(c, T_RC, "'}'");
        /* nessun caso: il default, se c'e' */
        const int jend = emit_jump(c, OP_JMP);
        if (pending >= 0) {
            if (default_at >= 0) {
                patch_to(c, pending, default_at);
            } else {
                patch(c, pending);
            }
        }
        patch(c, jend);
        loop_pop(c, here(c));
        block_end(c);
        return;
    }
    default:
        expression(c);
        emit(c, OP_POP);
        semicolon(c);
        return;
    }
}

/*
 * Finita la compilazione i nomi non cambiano piu': si copiano tutti in un blocco solo, segnati come statici
 * (la raccolta non li tocca), e le copie singole se ne vanno alla prossima raccolta. Un blocco invece di uno
 * per nome: 8 byte in meno ciascuno, e meno pezzi nella zona.
 */
#define NAME_SLOT(len) ((sizeof(nstr) + (len) + 1 + _Alignof(nstr) - 1) & ~(size_t) (_Alignof(nstr) - 1))

static void pack_names(ns_vm *vm)
{
    if (!vm->nnames || vm->name_arena) {
        return;
    }
    size_t size = 0;
    for (uint16_t i = 0; i < vm->nnames; i++) {
        size += NAME_SLOT(vm->names[i]->len);
    }
    uint8_t *a = raw_alloc(vm, size);
    vm->name_arena = a;
    for (uint16_t i = 0; i < vm->nnames; i++) {
        const nstr *o = vm->names[i];
        nstr *n = (nstr *) a;
        memcpy(n, o, sizeof(nstr) + o->len + 1);
        n->h.next = NULL;
        n->h.mark = MARK_STATIC;
        vm->names[i] = n;
        a += NAME_SLOT(o->len);
    }
    gc(vm);
}

static proto *compile(ns_vm *vm, const char *src, size_t len, char *err, size_t errn)
{
    comp *c = scratch(vm, sizeof(comp));
    memset(c, 0, sizeof(*c));
    c->vm = vm;
    c->err = err;
    c->errn = errn;
    c->lx.src = c->lx.p = src;
    c->lx.end = src + len;
    c->lx.line = 1;
    err[0] = 0;
    proto *volatile p = NULL;           /* dopo un longjmp si rilegge dalla memoria */
    const int sp = vm->sp;
    /* anche gli errori della macchina (memoria finita) tornano qui: la memoria del compilatore si rende */
    jmp_buf *outer = vm->jb;
    vm->jb = &c->jb;
    if (setjmp(c->jb) == 0) {
        fstate *top = scratch(vm, sizeof(fstate));
        memset(top, 0, sizeof(*top));
        top->top = true;
        c->fs = top;
        top->p = new_proto(c);
        next(c);
        while (c->lx.tok.t != T_EOF) {
            statement(c);
        }
        emit(c, OP_RETNULL);
        proto *m = top->p;
        if (c->nhoist) {
            /* il preludio: le funzioni del primo livello, poi il resto (i salti sono relativi) */
            const uint32_t pre = (uint32_t) c->nhoist * 6;
            uint8_t *code = scratch(vm, m->ncode + pre);
            for (int i = 0; i < c->nhoist; i++) {
                uint8_t *q = code + i * 6;
                q[0] = OP_CLOSURE;
                q[1] = (uint8_t) (c->hoist[i][0] & 0xFF);
                q[2] = (uint8_t) (c->hoist[i][0] >> 8);
                q[3] = OP_DEFG;
                q[4] = (uint8_t) (c->hoist[i][1] & 0xFF);
                q[5] = (uint8_t) (c->hoist[i][1] >> 8);
            }
            memcpy(code + pre, m->code, m->ncode);
            scratch_free(vm, m->code);
            m->code = code;
            m->ncode += pre;
            m->capcode = m->ncode;
            for (uint16_t i = 0; i < m->nlines; i++) {
                m->lines[i] += pre << 12;
            }
        }
        p = proto_finish(c, m);
        top->p = NULL;
    } else {
        if (!err[0]) {
            snprintf(err, errn, "%s", vm->err[0] ? vm->err : "out of memory");
        }
        vm->err[0] = 0;
        vm->sp = sp;
    }
    vm->jb = outer;
    /* le funzioni a meta' (dopo un errore) e il primo livello */
    for (fstate *fs = c->fs; fs;) {
        fstate *up = fs->up;
        proto_drop(vm, fs->p);
        scratch_free(vm, fs);
        fs = up;
    }
    if (p) {
        pack_names(vm);
    }
    /* la tabella dei nomi della misura giusta (non cresce piu': la compilazione e' una) */
    if (vm->capnames > vm->nnames && vm->nnames) {
        vm->names = raw_realloc(vm, vm->names, vm->nnames * sizeof(nstr *), vm->nnames * sizeof(nstr *));
        vm->capnames = vm->nnames;
    }
    scratch_free(vm, c);
    return p;
}

/* ---------------------------------------------------------------- funzioni del linguaggio */

static ns_val arr_method(ns_vm *vm, narr *a, ns_val self, const nstr *name, ns_val *argv, int argc);
static ns_val f_string(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_array(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_number(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_from_char_code(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_is_array(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_is_nan(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_parse_float(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val f_parse_int(ns_vm *vm, ns_val self, ns_val *argv, int argc);
static ns_val str_method(ns_vm *vm, ns_val self, const nstr *name, ns_val *argv, int argc);
static ns_val call_value(ns_vm *vm, ns_val fn, ns_val self, ns_val *argv, int argc);

/* ---------------------------------------------------------------- nomi del sistema */

static const ns_builtin *std_table(int *n);

static ns_val builtin_val(const ns_builtin *b)
{
    if (b->fn) {
        return mkobj(NS_NAT, (void *) b->fn);
    }
    if (b->tab) {
        return mkobj(NS_OBJ, (void *) b->tab);
    }
    return ns_num(b->num);
}

static int tab_find(const ns_builtin *t, int n, const char *s, size_t len)
{
    for (int i = 0; i < n; i++) {
        if (!strncmp(t[i].name, s, len) && !t[i].name[len]) {
            return i;
        }
    }
    return -1;
}

static bool is_tab(ns_val v)
{
    return v.t == NS_OBJ && ((const gco *) v.u.o)->type == G_TAB;
}

static ns_val get_field(ns_vm *vm, ns_val o, ns_val key)
{
    const nstr *k = key.u.o;
    if (is_tab(o)) {
        const ns_tabobj *t = o.u.o;
        const int i = tab_find(t->tab, t->n, k->s, k->len);
        return i >= 0 ? builtin_val(&t->tab[i]) : ns_null();
    }
    if (o.t == NS_OBJ) {
        const int i = obj_find(o.u.o, k);
        return i >= 0 ? ((nobj *) o.u.o)->v[i] : ns_null();
    }
    if (o.t == NS_ARR && str_is(k, "length")) {
        return ns_num((float) ((narr *) o.u.o)->n);
    }
    if (o.t == NS_STR && str_is(k, "length")) {
        return ns_num((float) ((nstr *) o.u.o)->len);
    }
    if (o.t == NS_NULL) {
        vm_error(vm, "cannot read '%s' of null", k->s);
    }
    return ns_null();
}

static void set_field(ns_vm *vm, ns_val o, ns_val key, ns_val v)
{
    if (is_tab(o)) {
        vm_error(vm, "cannot change '%s' of a built-in object", ((nstr *) key.u.o)->s);
    }
    if (o.t == NS_OBJ) {
        obj_put(vm, o.u.o, key, v);
        return;
    }
    if (o.t == NS_ARR && str_is(key.u.o, "length")) {
        narr *a = o.u.o;
        const float n = ns_tonum(v);
        if (n >= 0 && n <= a->n) {
            a->n = (uint32_t) n;
        }
        return;
    }
    vm_error(vm, "cannot set '%s' on %s", ((nstr *) key.u.o)->s, type_name(o));
}

static ns_val get_index(ns_vm *vm, ns_val o, ns_val k)
{
    if (o.t == NS_ARR && k.t == NS_NUM) {
        const narr *a = o.u.o;
        const int i = (int) k.u.n;
        return i >= 0 && (uint32_t) i < a->n && (float) i == k.u.n ? a->v[i] : ns_null();
    }
    if (o.t == NS_STR && k.t == NS_NUM) {
        const nstr *s = o.u.o;
        const int i = (int) k.u.n;
        return i >= 0 && (uint32_t) i < s->len ? ns_str(vm, s->s + i, 1) : ns_null();
    }
    if (k.t != NS_STR) {
        k = to_str_val(vm, k);
    }
    return get_field(vm, o, k);
}

static void set_index(ns_vm *vm, ns_val o, ns_val k, ns_val v)
{
    if (o.t == NS_ARR && k.t == NS_NUM) {
        narr *a = o.u.o;
        const int i = (int) k.u.n;
        if (i < 0 || i > 100000) {
            vm_error(vm, "bad array index %d", i);
        }
        if ((uint32_t) i >= a->n) {
            vm->stack[vm->sp++] = v;
            arr_reserve(vm, a, (uint32_t) i + 1);
            vm->sp--;
            for (uint32_t j = a->n; j <= (uint32_t) i; j++) {
                a->v[j] = ns_null();
            }
            a->n = (uint32_t) i + 1;
        }
        a->v[i] = v;
        return;
    }
    if (k.t != NS_STR) {
        vm->stack[vm->sp++] = v;
        k = to_str_val(vm, k);
        vm->sp--;
    }
    set_field(vm, o, k, v);
}

static ns_val concat(ns_vm *vm, ns_val a, ns_val b)
{
    char ba[64], bb[64];
    const char *sa, *sb;
    size_t la, lb;
    if (a.t == NS_STR) {
        sa = ((nstr *) a.u.o)->s;
        la = ((nstr *) a.u.o)->len;
    } else {
        la = ns_tostring(a, ba, sizeof(ba));
        la = la < sizeof(ba) ? la : sizeof(ba) - 1;
        sa = ba;
    }
    if (b.t == NS_STR) {
        sb = ((nstr *) b.u.o)->s;
        lb = ((nstr *) b.u.o)->len;
    } else {
        lb = ns_tostring(b, bb, sizeof(bb));
        lb = lb < sizeof(bb) ? lb : sizeof(bb) - 1;
        sb = bb;
    }
    /* i due operandi restano sulla pila (vivi) durante l'allocazione */
    nstr *o = gc_new(vm, sizeof(nstr) + la + lb + 1, G_STR);
    memcpy(o->s, sa, la);
    memcpy(o->s + la, sb, lb);
    o->len = (uint32_t) (la + lb);
    o->s[o->len] = 0;
    o->hash = hash_bytes(o->s, o->len);
    return mkobj(NS_STR, o);
}

static int compare(ns_vm *vm, ns_val a, ns_val b)
{
    if (a.t == NS_STR && b.t == NS_STR) {
        return strcmp(((nstr *) a.u.o)->s, ((nstr *) b.u.o)->s);
    }
    (void) vm;
    const float x = ns_tonum(a), y = ns_tonum(b);
    if (x != x || y != y) {
        return 2;                       /* NaN: niente e' vero */
    }
    return x < y ? -1 : x > y ? 1 : 0;
}

/* ---------------------------------------------------------------- macchina */

static void push(ns_vm *vm, ns_val v)
{
    if (vm->sp >= STACK_MAX) {
        vm_error(vm, "stack overflow");
    }
    vm->stack[vm->sp++] = v;
}

/* prepara la chiamata della funzione in stack[sp-argc-1]; true se e' dello script (frame nuovo) */
static bool call_setup(ns_vm *vm, int argc, ns_val self)
{
    if (vm->cfg.budget && !vm->budget--) {
        vm_error(vm, "the script ran too long without stopping (endless recursion?)");
    }
    ns_val *base = &vm->stack[vm->sp - argc - 1];
    const ns_val f = base[0];
    if (f.t == NS_NAT) {
        const ns_val r = ((nnat *) f.u.o)->fn(vm, self, base + 1, argc);
        vm->sp -= argc + 1;
        vm->stack[vm->sp++] = r;
        return false;
    }
    if (f.t != NS_FUN) {
        vm_error(vm, "not a function");
    }
    nfun *fn = f.u.o;
    const proto *p = fn->p;
    if (vm->fp >= FRAMES_MAX) {
        vm_error(vm, "too much recursion");
    }
    nenv *e = gc_new(vm, sizeof(nenv) + p->nlocals * sizeof(ns_val), G_ENV);
    e->parent = fn->env;
    e->n = p->nlocals;
    for (int i = 0; i < p->nlocals; i++) {
        e->v[i] = i < argc && i < p->nparams ? base[1 + i] : ns_null();
    }
    vm->sp -= argc + 1;
    frame *fr = &vm->frames[vm->fp++];
    fr->fn = fn;
    fr->env = e;
    fr->pc = p->code;
    fr->sp = vm->sp;
    return true;
}

#define RD16(pc) ((int16_t) ((pc)[0] | ((pc)[1] << 8)))
#define NAME(i) mkobj(NS_STR, vm->names[i])
#define RU16(pc) ((uint16_t) ((pc)[0] | ((pc)[1] << 8)))

static void execute(ns_vm *vm, int stop_fp)
{
    frame *f = &vm->frames[vm->fp - 1];
    const uint8_t *pc = f->pc;
    ns_val *k = f->fn->p->k;
#define POP() (vm->stack[--vm->sp])
#define TOP() (vm->stack[vm->sp - 1])
#define SAVE() (f->pc = pc)
    for (;;) {
        const uint8_t op = *pc++;
        switch (op) {
        case OP_NULL:
            push(vm, ns_null());
            break;
        case OP_TRUE:
            push(vm, ns_bool(true));
            break;
        case OP_FALSE:
            push(vm, ns_bool(false));
            break;
        case OP_CONST:
            push(vm, k[RU16(pc)]);
            pc += 2;
            break;
        case OP_POP:
            vm->sp--;
            break;
        case OP_NAME:
            push(vm, NAME(RU16(pc)));
            pc += 2;
            break;
        case OP_DUP:
            push(vm, TOP());
            break;
        case OP_DUP2: {
            const ns_val a = vm->stack[vm->sp - 2], b = vm->stack[vm->sp - 1];
            push(vm, a);
            push(vm, b);
            break;
        }
        case OP_GETL:
        case OP_SETL: {
            nenv *e = f->env;
            for (int d = pc[0]; d > 0; d--) {
                e = e->parent;
            }
            if (op == OP_GETL) {
                push(vm, e->v[pc[1]]);
            } else {
                e->v[pc[1]] = TOP();
            }
            pc += 2;
            break;
        }
        case OP_GETG: {
            const ns_val name = NAME(RU16(pc));
            pc += 2;
            const int i = obj_find(vm->globals, name.u.o);
            if (i >= 0) {
                push(vm, vm->globals->v[i]);
                break;
            }
            /* un nome del sistema: l'istruzione diventa OP_GETB con il suo posto (la prossima volta e' diretta) */
            const nstr *ns = name.u.o;
            int n, b = vm->cfg.builtins ? tab_find(vm->cfg.builtins, vm->cfg.nbuiltins, ns->s, ns->len) : -1;
            const ns_builtin *t = vm->cfg.builtins;
            uint16_t sel = 0;
            if (b < 0) {
                t = std_table(&n);
                b = tab_find(t, n, ns->s, ns->len);
                sel = 0x8000;
            }
            if (b < 0) {
                SAVE();
                vm_error(vm, "'%s' is not defined", ns->s);
            }
            uint8_t *w = (uint8_t *) pc - 3;
            w[0] = OP_GETB;
            w[1] = (uint8_t) ((sel | b) & 0xFF);
            w[2] = (uint8_t) ((sel | b) >> 8);
            push(vm, builtin_val(&t[b]));
            break;
        }
        case OP_GETB: {
            const uint16_t b = RU16(pc);
            pc += 2;
            int n;
            const ns_builtin *t = b & 0x8000 ? std_table(&n) : vm->cfg.builtins;
            push(vm, builtin_val(&t[b & 0x7FFF]));
            break;
        }
        case OP_SETG: {
            const ns_val name = NAME(RU16(pc));
            pc += 2;
            const int i = obj_find(vm->globals, name.u.o);
            if (i < 0) {
                SAVE();
                vm_error(vm, "'%s' is not declared (use let)", ((nstr *) name.u.o)->s);
            }
            vm->globals->v[i] = TOP();
            break;
        }
        case OP_DEFG: {
            const ns_val name = NAME(RU16(pc));
            pc += 2;
            SAVE();
            obj_put(vm, vm->globals, name, TOP());
            vm->sp--;
            break;
        }
        case OP_GETF: {
            const ns_val name = NAME(RU16(pc));
            pc += 2;
            SAVE();
            TOP() = get_field(vm, TOP(), name);
            break;
        }
        case OP_SETF: {
            const ns_val name = NAME(RU16(pc));
            pc += 2;
            SAVE();
            const ns_val v = vm->stack[vm->sp - 1], o = vm->stack[vm->sp - 2];
            set_field(vm, o, name, v);
            vm->sp -= 2;
            push(vm, v);
            break;
        }
        case OP_GETI: {
            SAVE();
            const ns_val key = vm->stack[vm->sp - 1], o = vm->stack[vm->sp - 2];
            const ns_val v = get_index(vm, o, key);
            vm->sp -= 2;
            push(vm, v);
            break;
        }
        case OP_SETI: {
            SAVE();
            const ns_val v = vm->stack[vm->sp - 1], key = vm->stack[vm->sp - 2], o = vm->stack[vm->sp - 3];
            set_index(vm, o, key, v);
            vm->sp -= 3;
            push(vm, v);
            break;
        }
        case OP_CALL: {
            const int argc = *pc++;
            SAVE();
            if (call_setup(vm, argc, ns_null())) {
                f = &vm->frames[vm->fp - 1];
                pc = f->pc;
                k = f->fn->p->k;
            }
            break;
        }
        case OP_CALLM: {
            const ns_val name = NAME(RU16(pc));
            const int argc = pc[2];
            pc += 3;
            SAVE();
            ns_val *base = &vm->stack[vm->sp - argc - 1];
            const ns_val self = base[0];
            ns_val r;
            if (self.t == NS_ARR) {
                r = arr_method(vm, self.u.o, self, name.u.o, base + 1, argc);
            } else if (self.t == NS_STR || self.t == NS_NUM) {
                r = str_method(vm, self, name.u.o, base + 1, argc);
            } else if (self.t == NS_NAT) {
                /* String.fromCharCode, Array.isArray, Number.isNaN / isInteger */
                const ns_native nf = ((nnat *) self.u.o)->fn;
                const nstr *nm = name.u.o;
                if (nf == f_string && str_is(nm, "fromCharCode")) {
                    r = f_from_char_code(vm, ns_null(), base + 1, argc);
                } else if (nf == f_array && str_is(nm, "isArray")) {
                    r = f_is_array(vm, ns_null(), base + 1, argc);
                } else if (nf == f_number && str_is(nm, "isNaN")) {
                    r = f_is_nan(vm, ns_null(), base + 1, argc);
                } else if (nf == f_number && str_is(nm, "isInteger")) {
                    const float x = argc ? ns_tonum(base[1]) : NAN;
                    r = ns_bool(x == x && x == floorf(x));
                } else if (nf == f_number && (str_is(nm, "parseFloat") || str_is(nm, "parseInt"))) {
                    r = str_is(nm, "parseFloat") ? f_parse_float(vm, ns_null(), base + 1, argc)
                                                 : f_parse_int(vm, ns_null(), base + 1, argc);
                } else {
                    vm_error(vm, "'%s' is not a function", nm->s);
                }
            } else if (self.t == NS_OBJ) {
                const ns_val fn = get_field(vm, self, name);
                if (fn.t == NS_FUN) {
                    base[0] = fn;
                    if (call_setup(vm, argc, self)) {
                        f = &vm->frames[vm->fp - 1];
                        pc = f->pc;
                        k = f->fn->p->k;
                    }
                    break;
                }
                if (fn.t != NS_NAT) {
                    vm_error(vm, "'%s' is not a function", ((nstr *) name.u.o)->s);
                }
                r = ((nnat *) fn.u.o)->fn(vm, self, base + 1, argc);
            } else {
                vm_error(vm, "cannot call '%s' on %s", ((nstr *) name.u.o)->s, type_name(self));
            }
            vm->sp -= argc + 1;
            push(vm, r);
            break;
        }
        case OP_RET:
        case OP_RETNULL: {
            const ns_val r = op == OP_RET ? POP() : ns_null();
            vm->sp = f->sp;
            vm->fp--;
            push(vm, r);
            if (vm->fp <= stop_fp) {
                return;
            }
            f = &vm->frames[vm->fp - 1];
            pc = f->pc;
            k = f->fn->p->k;
            break;
        }
        case OP_JMP: {
            const int off = RD16(pc);
            if (off < 0 && vm->cfg.budget && !vm->budget--) {
                SAVE();
                vm_error(vm, "the script ran too long without stopping (an endless loop?)");
            }
            pc += 2 + off;
            break;
        }
        case OP_JF: {
            const ns_val v = POP();
            pc += ns_truthy(v) ? 2 : 2 + RD16(pc);
            break;
        }
        case OP_JT: {
            const ns_val v = POP();
            if (ns_truthy(v) && vm->cfg.budget && !vm->budget--) {
                SAVE();
                vm_error(vm, "the script ran too long without stopping (an endless loop?)");
            }
            pc += ns_truthy(v) ? 2 + RD16(pc) : 2;
            break;
        }
        case OP_JFK:
            if (!ns_truthy(TOP())) {
                pc += 2 + RD16(pc);
            } else {
                vm->sp--;
                pc += 2;
            }
            break;
        case OP_JTK:
            if (ns_truthy(TOP())) {
                pc += 2 + RD16(pc);
            } else {
                vm->sp--;
                pc += 2;
            }
            break;
        case OP_ADD: {
            const ns_val b = vm->stack[vm->sp - 1], a = vm->stack[vm->sp - 2];
            if (a.t == NS_NUM && b.t == NS_NUM) {
                vm->sp--;
                TOP() = ns_num(a.u.n + b.u.n);
            } else if (a.t == NS_STR || b.t == NS_STR) {
                SAVE();
                const ns_val r = concat(vm, a, b);
                vm->sp -= 2;
                push(vm, r);
            } else {
                vm->sp--;
                TOP() = ns_num(ns_tonum(a) + ns_tonum(b));
            }
            break;
        }
        case OP_SUB:
        case OP_MUL:
        case OP_DIV:
        case OP_MOD:
        case OP_POW: {
            const float b = ns_tonum(POP()), a = ns_tonum(TOP());
            float r;
            switch (op) {
            case OP_SUB: r = a - b; break;
            case OP_MUL: r = a * b; break;
            case OP_DIV: r = a / b; break;
            case OP_MOD: r = fmodf(a, b); break;
            default: r = powf(a, b); break;
            }
            TOP() = ns_num(r);
            break;
        }
        case OP_NEG:
            TOP() = ns_num(-ns_tonum(TOP()));
            break;
        case OP_NOT:
            TOP() = ns_bool(!ns_truthy(TOP()));
            break;
        case OP_TYPEOF:
            SAVE();
            TOP() = ns_cstr(vm, type_name(TOP()));
            break;
        case OP_EQ:
        case OP_NE: {
            const ns_val b = POP();
            const bool e = vals_eq(TOP(), b);
            TOP() = ns_bool(op == OP_EQ ? e : !e);
            break;
        }
        case OP_LT:
        case OP_LE:
        case OP_GT:
        case OP_GE: {
            const ns_val b = POP();
            const int r = compare(vm, TOP(), b);
            bool v = false;
            if (r != 2) {
                v = op == OP_LT ? r < 0 : op == OP_LE ? r <= 0 : op == OP_GT ? r > 0 : r >= 0;
            }
            TOP() = ns_bool(v);
            break;
        }
        case OP_ARRAY: {
            const int n = RU16(pc);
            pc += 2;
            SAVE();
            const ns_val a = new_array_n(vm, (uint32_t) n);
            push(vm, a);
            narr *ar = a.u.o;
            memcpy(ar->v, &vm->stack[vm->sp - 1 - n], n * sizeof(ns_val));
            ar->n = (uint32_t) n;
            vm->sp -= n + 1;
            push(vm, a);
            break;
        }
        case OP_OBJECT: {
            const int n = RU16(pc);
            pc += 2;
            SAVE();
            const ns_val o = new_object_n(vm, (uint32_t) n);   /* un letterale di solito non cresce */
            push(vm, o);
            for (int i = 0; i < n; i++) {
                const ns_val key = vm->stack[vm->sp - 1 - 2 * n + 2 * i];
                const ns_val v = vm->stack[vm->sp - 1 - 2 * n + 2 * i + 1];
                obj_put(vm, o.u.o, key, v);
            }
            vm->sp -= 2 * n + 1;
            push(vm, o);
            break;
        }
        case OP_CLOSURE: {
            proto *p = k[RU16(pc)].u.o;
            pc += 2;
            SAVE();
            nfun *fn = gc_new(vm, sizeof(nfun), G_FUN);
            fn->p = p;
            fn->env = f->env;
            push(vm, mkobj(NS_FUN, fn));
            break;
        }
        case OP_LEN: {
            const ns_val o = TOP();
            TOP() = ns_num(o.t == NS_ARR ? (float) ((narr *) o.u.o)->n : o.t == NS_STR ? (float) ((nstr *) o.u.o)->len : 0);
            break;
        }
        case OP_KEYS: {
            SAVE();
            const ns_val o = TOP();
            const ns_val a = ns_new_array(vm);
            push(vm, a);
            if (is_tab(o)) {
                const ns_tabobj *t = o.u.o;
                for (int i = 0; i < t->n; i++) {
                    ns_arr_push(vm, a, ns_cstr(vm, t->tab[i].name));
                }
            } else if (o.t == NS_OBJ) {
                const nobj *b = o.u.o;
                for (uint32_t i = 0; i < b->n; i++) {
                    ns_arr_push(vm, a, b->k[i]);
                }
            } else if (o.t == NS_ARR) {
                for (uint32_t i = 0; i < ((narr *) o.u.o)->n; i++) {
                    char nb[12];
                    snprintf(nb, sizeof(nb), "%u", (unsigned) i);
                    ns_arr_push(vm, a, ns_cstr(vm, nb));
                }
            }
            vm->sp -= 2;
            push(vm, a);
            break;
        }
        case OP_STR:
            SAVE();
            TOP() = to_str_val(vm, TOP());
            break;
        case OP_IN: {
            /* "k" in obj: il campo c'e' */
            SAVE();
            const ns_val o = vm->stack[vm->sp - 1], key = vm->stack[vm->sp - 2];
            bool has = false;
            if (is_tab(o)) {
                const ns_val ks = to_str_val(vm, key);
                const ns_tabobj *t = o.u.o;
                has = tab_find(t->tab, t->n, ((nstr *) ks.u.o)->s, ((nstr *) ks.u.o)->len) >= 0;
            } else if (o.t == NS_OBJ) {
                const ns_val ks = to_str_val(vm, key);
                has = obj_find(o.u.o, ks.u.o) >= 0;
            } else if (o.t == NS_ARR && key.t == NS_NUM) {
                has = key.u.n >= 0 && key.u.n < ((narr *) o.u.o)->n;
            }
            vm->sp -= 2;
            push(vm, ns_bool(has));
            break;
        }
        default:
            SAVE();
            vm_error(vm, "bad opcode %d", op);
        }
    }
#undef POP
#undef TOP
#undef SAVE
}

static ns_val call_value(ns_vm *vm, ns_val fn, ns_val self, ns_val *argv, int argc)
{
    if (stack_deep(vm)) {
        vm_error(vm, "callbacks nested too deeply");
    }
    const int sp0 = vm->sp;
    push(vm, fn);
    for (int i = 0; i < argc; i++) {
        push(vm, argv[i]);
    }
    if (call_setup(vm, argc, self)) {
        execute(vm, vm->fp - 1);
    }
    const ns_val r = vm->stack[--vm->sp];
    vm->sp = sp0;
    return r;
}

/* ---------------------------------------------------------------- metodi */

static bool name_is(const nstr *n, const char *s)
{
    return str_is(n, s);
}

static int arg_int(ns_val *argv, int argc, int i, int def)
{
    return i < argc && argv[i].t != NS_NULL ? (int) ns_tonum(argv[i]) : def;
}

static int sort_cmp_default(ns_vm *vm, ns_val a, ns_val b)
{
    if (a.t == NS_NUM && b.t == NS_NUM) {
        return a.u.n < b.u.n ? -1 : a.u.n > b.u.n;
    }
    char x[64], y[64];
    ns_tostring(a, x, sizeof(x));
    ns_tostring(b, y, sizeof(y));
    (void) vm;
    return strcmp(x, y);
}

static ns_val arr_method(ns_vm *vm, narr *a, ns_val self, const nstr *m, ns_val *argv, int argc)
{
    if (name_is(m, "push")) {
        for (int i = 0; i < argc; i++) {
            ns_arr_push(vm, self, argv[i]);
        }
        return ns_num((float) a->n);
    }
    if (name_is(m, "pop")) {
        return a->n ? a->v[--a->n] : ns_null();
    }
    if (name_is(m, "shift")) {
        if (!a->n) {
            return ns_null();
        }
        const ns_val v = a->v[0];
        memmove(a->v, a->v + 1, (a->n - 1) * sizeof(ns_val));
        a->n--;
        return v;
    }
    if (name_is(m, "unshift")) {
        for (int i = argc - 1; i >= 0; i--) {
            arr_reserve(vm, a, a->n + 1);
            memmove(a->v + 1, a->v, a->n * sizeof(ns_val));
            a->v[0] = argv[i];
            a->n++;
        }
        return ns_num((float) a->n);
    }
    if (name_is(m, "indexOf") || name_is(m, "includes")) {
        int found = -1;
        for (uint32_t i = 0; argc && i < a->n && found < 0; i++) {
            if (vals_eq(a->v[i], argv[0])) {
                found = (int) i;
            }
        }
        return name_is(m, "includes") ? ns_bool(found >= 0) : ns_num((float) found);
    }
    if (name_is(m, "join")) {
        const char *sep = argc && argv[0].t == NS_STR ? ((nstr *) argv[0].u.o)->s : ",";
        ns_val r = ns_cstr(vm, "");
        push(vm, r);
        for (uint32_t i = 0; i < a->n; i++) {
            if (i) {
                vm->stack[vm->sp - 1] = r = concat(vm, r, ns_cstr(vm, sep));
            }
            const ns_val item = a->v[i].t == NS_NULL ? ns_cstr(vm, "") : a->v[i];
            vm->stack[vm->sp - 1] = r = concat(vm, r, item);
        }
        vm->sp--;
        return r;
    }
    if (name_is(m, "slice")) {
        int s = arg_int(argv, argc, 0, 0), e = arg_int(argv, argc, 1, (int) a->n);
        s = s < 0 ? (int) a->n + s : s;
        e = e < 0 ? (int) a->n + e : e;
        s = s < 0 ? 0 : s > (int) a->n ? (int) a->n : s;
        e = e < s ? s : e > (int) a->n ? (int) a->n : e;
        const ns_val r = ns_new_array(vm);
        push(vm, r);
        for (int i = s; i < e; i++) {
            ns_arr_push(vm, r, a->v[i]);
        }
        vm->sp--;
        return r;
    }
    if (name_is(m, "splice")) {
        int s = arg_int(argv, argc, 0, 0);
        s = s < 0 ? (int) a->n + s : s;
        s = s < 0 ? 0 : s > (int) a->n ? (int) a->n : s;
        int cnt = arg_int(argv, argc, 1, (int) a->n - s);
        cnt = cnt < 0 ? 0 : cnt > (int) a->n - s ? (int) a->n - s : cnt;
        const ns_val r = ns_new_array(vm);
        push(vm, r);
        for (int i = 0; i < cnt; i++) {
            ns_arr_push(vm, r, a->v[s + i]);
        }
        memmove(a->v + s, a->v + s + cnt, (a->n - s - cnt) * sizeof(ns_val));
        a->n -= (uint32_t) cnt;
        const int add = argc > 2 ? argc - 2 : 0;
        if (add) {
            arr_reserve(vm, a, a->n + (uint32_t) add);
            memmove(a->v + s + add, a->v + s, (a->n - s) * sizeof(ns_val));
            for (int i = 0; i < add; i++) {
                a->v[s + i] = argv[2 + i];
            }
            a->n += (uint32_t) add;
        }
        vm->sp--;
        return r;
    }
    if (name_is(m, "reverse")) {
        for (uint32_t i = 0; i < a->n / 2; i++) {
            const ns_val t = a->v[i];
            a->v[i] = a->v[a->n - 1 - i];
            a->v[a->n - 1 - i] = t;
        }
        return self;
    }
    if (name_is(m, "concat")) {
        const ns_val r = ns_new_array(vm);
        push(vm, r);
        for (uint32_t i = 0; i < a->n; i++) {
            ns_arr_push(vm, r, a->v[i]);
        }
        for (int j = 0; j < argc; j++) {
            if (argv[j].t == NS_ARR) {
                const narr *b = argv[j].u.o;
                for (uint32_t i = 0; i < b->n; i++) {
                    ns_arr_push(vm, r, b->v[i]);
                }
            } else {
                ns_arr_push(vm, r, argv[j]);
            }
        }
        vm->sp--;
        return r;
    }
    if (name_is(m, "fill")) {
        const ns_val v = argc ? argv[0] : ns_null();
        for (uint32_t i = 0; i < a->n; i++) {
            a->v[i] = v;
        }
        return self;
    }
    const bool map = name_is(m, "map"), filter = name_is(m, "filter"), each = name_is(m, "forEach"),
               find = name_is(m, "find"), findi = name_is(m, "findIndex"), some = name_is(m, "some"),
               every = name_is(m, "every"), reduce = name_is(m, "reduce");
    if (map || filter || each || find || findi || some || every || reduce) {
        if (!argc || (argv[0].t != NS_FUN && argv[0].t != NS_NAT)) {
            vm_error(vm, "%s needs a function", m->s);
        }
        const ns_val fn = argv[0];
        ns_val acc = reduce ? (argc > 1 ? argv[1] : (a->n ? a->v[0] : ns_null())) : ns_null();
        const ns_val r = map || filter ? ns_new_array(vm) : ns_null();
        push(vm, r);
        push(vm, acc);
        for (uint32_t i = reduce && argc < 2 ? 1 : 0; i < a->n; i++) {
            ns_val args[3];
            if (reduce) {
                args[0] = vm->stack[vm->sp - 1];
                args[1] = a->v[i];
                args[2] = ns_num((float) i);
                vm->stack[vm->sp - 1] = call_value(vm, fn, ns_null(), args, 3);
                continue;
            }
            args[0] = a->v[i];
            args[1] = ns_num((float) i);
            args[2] = self;
            const ns_val v = call_value(vm, fn, ns_null(), args, 3);
            if (map) {
                ns_arr_push(vm, r, v);
            } else if (filter) {
                if (ns_truthy(v)) {
                    ns_arr_push(vm, r, a->v[i]);
                }
            } else if (find && ns_truthy(v)) {
                vm->sp -= 2;
                return a->v[i];
            } else if (findi && ns_truthy(v)) {
                vm->sp -= 2;
                return ns_num((float) i);
            } else if (some && ns_truthy(v)) {
                vm->sp -= 2;
                return ns_bool(true);
            } else if (every && !ns_truthy(v)) {
                vm->sp -= 2;
                return ns_bool(false);
            }
        }
        acc = vm->stack[vm->sp - 1];
        vm->sp -= 2;
        if (reduce) {
            return acc;
        }
        if (findi) {
            return ns_num(-1);
        }
        if (some) {
            return ns_bool(false);
        }
        if (every) {
            return ns_bool(true);
        }
        return map || filter ? r : ns_null();
    }
    if (name_is(m, "sort")) {
        /* inserzione (gli array delle app sono piccoli), con il confronto dello script se c'e' */
        const bool fn = argc && (argv[0].t == NS_FUN || argv[0].t == NS_NAT);
        for (uint32_t i = 1; i < a->n; i++) {
            const ns_val x = a->v[i];
            int j = (int) i - 1;
            while (j >= 0) {
                int cmp;
                if (fn) {
                    ns_val args[2] = { a->v[j], x };
                    push(vm, x);
                    cmp = (int) ns_tonum(call_value(vm, argv[0], ns_null(), args, 2));
                    vm->sp--;
                } else {
                    cmp = sort_cmp_default(vm, a->v[j], x);
                }
                if (cmp <= 0) {
                    break;
                }
                a->v[j + 1] = a->v[j];
                j--;
            }
            a->v[j + 1] = x;
        }
        return self;
    }
    vm_error(vm, "arrays have no method '%s'", m->s);
}

static ns_val str_method(ns_vm *vm, ns_val self, const nstr *m, ns_val *argv, int argc)
{
    if (self.t == NS_NUM) {
        if (name_is(m, "toFixed")) {
            char b[40];
            const int d = arg_int(argv, argc, 0, 0);
            snprintf(b, sizeof(b), "%.*f", d < 0 ? 0 : d > 8 ? 8 : d, (double) self.u.n);
            return ns_cstr(vm, b);
        }
        if (name_is(m, "toString")) {
            return to_str_val(vm, self);
        }
        vm_error(vm, "numbers have no method '%s'", m->s);
    }
    const nstr *s = self.u.o;
    const int n = (int) s->len;
    if (name_is(m, "toUpperCase") || name_is(m, "toLowerCase")) {
        const bool up = m->s[2] == 'U';
        ns_val r = ns_str(vm, s->s, s->len);
        nstr *o = r.u.o;
        for (uint32_t i = 0; i < o->len; i++) {
            const char ch = o->s[i];
            if (up && ch >= 'a' && ch <= 'z') {
                o->s[i] = (char) (ch - 32);
            } else if (!up && ch >= 'A' && ch <= 'Z') {
                o->s[i] = (char) (ch + 32);
            }
        }
        o->hash = hash_bytes(o->s, o->len);
        return r;
    }
    if (name_is(m, "charAt")) {
        const int i = arg_int(argv, argc, 0, 0);
        return i >= 0 && i < n ? ns_str(vm, s->s + i, 1) : ns_cstr(vm, "");
    }
    if (name_is(m, "charCodeAt")) {
        const int i = arg_int(argv, argc, 0, 0);
        return i >= 0 && i < n ? ns_num((uint8_t) s->s[i]) : ns_num(NAN);
    }
    if (name_is(m, "indexOf") || name_is(m, "includes") || name_is(m, "lastIndexOf") || name_is(m, "startsWith") ||
        name_is(m, "endsWith")) {
        char nb[64];
        const char *needle = argc && argv[0].t == NS_STR ? ((nstr *) argv[0].u.o)->s : (ns_tostring(argc ? argv[0] : ns_null(), nb, sizeof(nb)), nb);
        const int nl = (int) strlen(needle);
        if (name_is(m, "startsWith")) {
            return ns_bool(nl <= n && !memcmp(s->s, needle, (size_t) nl));
        }
        if (name_is(m, "endsWith")) {
            return ns_bool(nl <= n && !memcmp(s->s + n - nl, needle, (size_t) nl));
        }
        int pos = -1;
        if (name_is(m, "lastIndexOf")) {
            for (int i = n - nl; i >= 0 && pos < 0; i--) {
                if (!memcmp(s->s + i, needle, (size_t) nl)) {
                    pos = i;
                }
            }
        } else {
            const char *f = strstr(s->s + (argc > 1 ? arg_int(argv, argc, 1, 0) : 0), needle);
            pos = f ? (int) (f - s->s) : -1;
        }
        return name_is(m, "includes") ? ns_bool(pos >= 0) : ns_num((float) pos);
    }
    if (name_is(m, "slice") || name_is(m, "substring") || name_is(m, "substr")) {
        int a = arg_int(argv, argc, 0, 0), b;
        if (name_is(m, "substr")) {
            a = a < 0 ? n + a : a;
            b = a + arg_int(argv, argc, 1, n);
        } else {
            b = arg_int(argv, argc, 1, n);
            if (name_is(m, "slice")) {
                a = a < 0 ? n + a : a;
                b = b < 0 ? n + b : b;
            } else if (a > b) {
                const int t = a;
                a = b;
                b = t;
            }
        }
        a = a < 0 ? 0 : a > n ? n : a;
        b = b < a ? a : b > n ? n : b;
        return ns_str(vm, s->s + a, (size_t) (b - a));
    }
    if (name_is(m, "trim")) {
        int a = 0, b = n;
        while (a < b && (s->s[a] == ' ' || s->s[a] == '\n' || s->s[a] == '\t' || s->s[a] == '\r')) {
            a++;
        }
        while (b > a && (s->s[b - 1] == ' ' || s->s[b - 1] == '\n' || s->s[b - 1] == '\t' || s->s[b - 1] == '\r')) {
            b--;
        }
        return ns_str(vm, s->s + a, (size_t) (b - a));
    }
    if (name_is(m, "split")) {
        const ns_val r = ns_new_array(vm);
        push(vm, r);
        const char *sep = argc && argv[0].t == NS_STR ? ((nstr *) argv[0].u.o)->s : NULL;
        const int sl = sep ? (int) strlen(sep) : 0;
        if (!sep) {
            ns_arr_push(vm, r, self);
        } else if (!sl) {
            for (int i = 0; i < n; i++) {
                ns_arr_push(vm, r, ns_str(vm, s->s + i, 1));
            }
        } else {
            int start = 0;
            for (int i = 0; i + sl <= n;) {
                if (!memcmp(s->s + i, sep, (size_t) sl)) {
                    ns_arr_push(vm, r, ns_str(vm, s->s + start, (size_t) (i - start)));
                    i += sl;
                    start = i;
                } else {
                    i++;
                }
            }
            ns_arr_push(vm, r, ns_str(vm, s->s + start, (size_t) (n - start)));
        }
        vm->sp--;
        return r;
    }
    if (name_is(m, "replace") || name_is(m, "replaceAll")) {
        if (argc < 2 || argv[0].t != NS_STR) {
            return self;
        }
        const bool all = name_is(m, "replaceAll");
        const nstr *from = argv[0].u.o;
        const ns_val to = to_str_val(vm, argv[1]);
        push(vm, to);
        ns_val r = ns_cstr(vm, "");
        push(vm, r);
        int i = 0, last = 0;
        bool done = false;
        while (from->len && i + (int) from->len <= n && !done) {
            if (!memcmp(s->s + i, from->s, from->len)) {
                vm->stack[vm->sp - 1] = r = concat(vm, r, ns_str(vm, s->s + last, (size_t) (i - last)));
                vm->stack[vm->sp - 1] = r = concat(vm, r, to);
                i += (int) from->len;
                last = i;
                done = !all;
            } else {
                i++;
            }
        }
        vm->stack[vm->sp - 1] = r = concat(vm, r, ns_str(vm, s->s + last, (size_t) (n - last)));
        vm->sp -= 2;
        return r;
    }
    if (name_is(m, "repeat")) {
        const int times = arg_int(argv, argc, 0, 0);
        if (times < 0 || (long) times * n > 4096) {
            vm_error(vm, "repeat count too large");
        }
        ns_val r = ns_str(vm, "", 0);
        push(vm, r);
        for (int i = 0; i < times; i++) {
            vm->stack[vm->sp - 1] = r = concat(vm, r, self);
        }
        vm->sp--;
        return r;
    }
    if (name_is(m, "padStart") || name_is(m, "padEnd")) {
        const int w = arg_int(argv, argc, 0, 0);
        const char *pad = argc > 1 && argv[1].t == NS_STR ? ((nstr *) argv[1].u.o)->s : " ";
        if (n >= w || !pad[0] || w > 512) {
            return self;
        }
        char b[520];
        const int padn = w - n, pl = (int) strlen(pad);
        int o = 0;
        if (name_is(m, "padEnd")) {
            memcpy(b, s->s, (size_t) n);
            o = n;
        }
        for (int i = 0; i < padn; i++) {
            b[o++] = pad[i % pl];
        }
        if (name_is(m, "padStart")) {
            memcpy(b + o, s->s, (size_t) n);
            o += n;
        }
        return ns_str(vm, b, (size_t) o);
    }
    if (name_is(m, "toString")) {
        return self;
    }
    vm_error(vm, "strings have no method '%s'", m->s);
}

/* ---------------------------------------------------------------- funzioni globali */

static ns_val f_print(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    char b[200];
    size_t o = 0;
    for (int i = 0; i < argc && o < sizeof(b) - 2; i++) {
        if (i) {
            b[o++] = ' ';
        }
        o += ns_tostring(argv[i], b + o, sizeof(b) - o);
    }
    b[o < sizeof(b) ? o : sizeof(b) - 1] = 0;
    printf("%s\n", b);
    return ns_null();
}

static float arg_num(ns_val *argv, int argc, int i)
{
    return i < argc ? ns_tonum(argv[i]) : NAN;
}

#define MATH1(name, expr) \
    static ns_val name(ns_vm *vm, ns_val self, ns_val *argv, int argc) { (void) vm; (void) self; const float x = arg_num(argv, argc, 0); return ns_num(expr); }
MATH1(m_floor, floorf(x))
MATH1(m_ceil, ceilf(x))
MATH1(m_round, floorf(x + 0.5f))
MATH1(m_abs, fabsf(x))
MATH1(m_sqrt, sqrtf(x))
MATH1(m_sin, sinf(x))
MATH1(m_cos, cosf(x))
MATH1(m_tan, tanf(x))
MATH1(m_asin, asinf(x))
MATH1(m_acos, acosf(x))
MATH1(m_atan, atanf(x))
MATH1(m_exp, expf(x))
MATH1(m_log, logf(x))
MATH1(m_trunc, truncf(x))
MATH1(m_sign, x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f)

static ns_val m_pow(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    return ns_num(powf(arg_num(argv, argc, 0), arg_num(argv, argc, 1)));
}

static ns_val m_atan2(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    return ns_num(atan2f(arg_num(argv, argc, 0), arg_num(argv, argc, 1)));
}

static ns_val m_hypot(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    float s = 0;
    for (int i = 0; i < argc; i++) {
        const float x = ns_tonum(argv[i]);
        s += x * x;
    }
    return ns_num(sqrtf(s));
}

static ns_val m_minmax(ns_vm *vm, ns_val *argv, int argc, bool max)
{
    (void) vm;
    float r = max ? -INFINITY : INFINITY;
    for (int i = 0; i < argc; i++) {
        const float x = ns_tonum(argv[i]);
        if (x != x) {
            return ns_num(NAN);
        }
        r = max ? (x > r ? x : r) : (x < r ? x : r);
    }
    return ns_num(r);
}

static ns_val m_min(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    return m_minmax(vm, argv, argc, false);
}

static ns_val m_max(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    return m_minmax(vm, argv, argc, true);
}

static ns_val m_random(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    (void) argv;
    (void) argc;
    /* xorshift: niente da allocare */
    uint32_t x = vm->seed ? vm->seed : 2463534242u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    vm->seed = x;
    return ns_num((float) (x >> 8) / 16777216.0f);
}

static ns_val f_parse_int(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    char b[64];
    if (!argc) {
        return ns_num(NAN);
    }
    ns_tostring(argv[0], b, sizeof(b));
    char *e;
    const long v = strtol(b, &e, argc > 1 ? arg_int(argv, argc, 1, 10) : 10);
    return e == b ? ns_num(NAN) : ns_num((float) v);
}

static ns_val f_parse_float(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    char b[64];
    if (!argc) {
        return ns_num(NAN);
    }
    ns_tostring(argv[0], b, sizeof(b));
    char *e;
    const double v = strtod(b, &e);
    return e == b ? ns_num(NAN) : ns_num((float) v);
}

static ns_val f_is_nan(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    const float x = arg_num(argv, argc, 0);
    return ns_bool(x != x);
}

static ns_val f_number(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    return ns_num(argc ? ns_tonum(argv[0]) : 0);
}

static ns_val f_string(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    return argc ? to_str_val(vm, argv[0]) : ns_cstr(vm, "");
}

static ns_val f_boolean(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    return ns_bool(argc && ns_truthy(argv[0]));
}

static ns_val f_array(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    const ns_val a = ns_new_array(vm);
    if (argc == 1 && argv[0].t == NS_NUM) {
        const int n = (int) argv[0].u.n;
        if (n < 0 || n > 10000) {
            vm_error(vm, "bad array length");
        }
        push(vm, a);
        arr_reserve(vm, a.u.o, (uint32_t) n);
        for (int i = 0; i < n; i++) {
            ((narr *) a.u.o)->v[i] = ns_null();
        }
        ((narr *) a.u.o)->n = (uint32_t) n;
        vm->sp--;
        return a;
    }
    push(vm, a);
    for (int i = 0; i < argc; i++) {
        ns_arr_push(vm, a, argv[i]);
    }
    vm->sp--;
    return a;
}

static ns_val f_is_array(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    return ns_bool(argc && argv[0].t == NS_ARR);
}

static ns_val f_keys(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    const ns_val a = ns_new_array(vm);
    push(vm, a);
    if (argc && argv[0].t == NS_OBJ && !is_tab(argv[0])) {
        const nobj *o = argv[0].u.o;
        for (uint32_t i = 0; i < o->n; i++) {
            ns_arr_push(vm, a, o->k[i]);
        }
    }
    vm->sp--;
    return a;
}

static ns_val f_values(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    const ns_val a = ns_new_array(vm);
    push(vm, a);
    if (argc && argv[0].t == NS_OBJ && !is_tab(argv[0])) {
        const nobj *o = argv[0].u.o;
        for (uint32_t i = 0; i < o->n; i++) {
            ns_arr_push(vm, a, o->v[i]);
        }
    }
    vm->sp--;
    return a;
}

static ns_val f_from_char_code(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    char b[64];
    int n = 0;
    for (int i = 0; i < argc && n < (int) sizeof(b) - 1; i++) {
        b[n++] = (char) (int) ns_tonum(argv[i]);
    }
    return ns_str(vm, b, (size_t) n);
}

/* ---------------------------------------------------------------- JSON */

typedef struct {
    char *b;
    size_t n, o;
    bool full;
} sbuf;

static void sb_put(sbuf *s, const char *p, size_t n)
{
    if (s->o + n >= s->n) {
        s->full = true;
        return;
    }
    memcpy(s->b + s->o, p, n);
    s->o += n;
    s->b[s->o] = 0;
}

static void json_out(ns_vm *vm, sbuf *s, ns_val v, int depth)
{
    if (depth > 16) {
        s->full = true;
        return;
    }
    char t[40];
    switch (v.t) {
    case NS_STR: {
        const nstr *x = v.u.o;
        sb_put(s, "\"", 1);
        for (uint32_t i = 0; i < x->len; i++) {
            const unsigned char ch = (unsigned char) x->s[i];
            if (ch == '"' || ch == '\\') {
                t[0] = '\\';
                t[1] = (char) ch;
                sb_put(s, t, 2);
            } else if (ch == '\n') {
                sb_put(s, "\\n", 2);
            } else if (ch < 0x20) {
                snprintf(t, sizeof(t), "\\u%04x", ch);
                sb_put(s, t, 6);
            } else {
                sb_put(s, (const char *) &x->s[i], 1);
            }
        }
        sb_put(s, "\"", 1);
        return;
    }
    case NS_ARR: {
        const narr *a = v.u.o;
        sb_put(s, "[", 1);
        for (uint32_t i = 0; i < a->n; i++) {
            if (i) {
                sb_put(s, ",", 1);
            }
            json_out(vm, s, a->v[i], depth + 1);
        }
        sb_put(s, "]", 1);
        return;
    }
    case NS_OBJ: {
        if (is_tab(v)) {
            sb_put(s, "{}", 2);
            return;
        }
        const nobj *o = v.u.o;
        sb_put(s, "{", 1);
        for (uint32_t i = 0; i < o->n; i++) {
            if (i) {
                sb_put(s, ",", 1);
            }
            json_out(vm, s, o->k[i], depth + 1);
            sb_put(s, ":", 1);
            json_out(vm, s, o->v[i], depth + 1);
        }
        sb_put(s, "}", 1);
        return;
    }
    case NS_FUN:
    case NS_NAT:
        sb_put(s, "null", 4);
        return;
    default: {
        const size_t n = ns_tostring(v, t, sizeof(t));
        sb_put(s, t, n);
        return;
    }
    }
}

size_t ns_json_stringify(ns_vm *vm, ns_val v, char *buf, size_t n)
{
    sbuf s = { buf, n, 0, false };
    if (n) {
        buf[0] = 0;
    }
    json_out(vm, &s, v, 0);
    return s.full ? 0 : s.o;
}

typedef struct {
    ns_vm *vm;
    const char *p, *e;
    bool bad;
} jparse;

static void j_ws(jparse *j)
{
    while (j->p < j->e && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t')) {
        j->p++;
    }
}

static ns_val j_value(jparse *j, int depth);

static ns_val j_string(jparse *j)
{
    char b[512];
    size_t o = 0;
    j->p++;
    while (j->p < j->e && *j->p != '"') {
        char ch = *j->p++;
        if (ch == '\\' && j->p < j->e) {
            ch = *j->p++;
            if (ch == 'n') {
                ch = '\n';
            } else if (ch == 't') {
                ch = '\t';
            } else if (ch == 'r') {
                ch = '\r';
            } else if (ch == 'u') {
                unsigned cp = 0;
                for (int i = 0; i < 4 && j->p < j->e; i++) {
                    const char h = *j->p++;
                    cp = cp * 16 + (unsigned) (h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                }
                if (cp >= 0x80 && o + 3 < sizeof(b)) {
                    if (cp < 0x800) {
                        b[o++] = (char) (0xC0 | cp >> 6);
                    } else {
                        b[o++] = (char) (0xE0 | cp >> 12);
                        b[o++] = (char) (0x80 | ((cp >> 6) & 0x3F));
                    }
                    ch = (char) (0x80 | (cp & 0x3F));
                } else {
                    ch = (char) cp;
                }
            }
        }
        if (o + 1 < sizeof(b)) {
            b[o++] = ch;
        }
    }
    if (j->p >= j->e) {
        j->bad = true;
    }
    j->p++;
    return ns_str(j->vm, b, o);
}

static ns_val j_value(jparse *j, int depth)
{
    j_ws(j);
    if (j->p >= j->e || depth > 16) {
        j->bad = true;
        return ns_null();
    }
    ns_vm *vm = j->vm;
    const char ch = *j->p;
    if (ch == '"') {
        return j_string(j);
    }
    if (ch == '[') {
        j->p++;
        const ns_val a = ns_new_array(vm);
        push(vm, a);
        j_ws(j);
        if (j->p < j->e && *j->p == ']') {
            j->p++;
        } else {
            for (;;) {
                const ns_val v = j_value(j, depth + 1);
                ns_arr_push(vm, a, v);
                j_ws(j);
                if (j->p < j->e && *j->p == ',') {
                    j->p++;
                    continue;
                }
                if (j->p < j->e && *j->p == ']') {
                    j->p++;
                } else {
                    j->bad = true;
                }
                break;
            }
        }
        vm->sp--;
        return a;
    }
    if (ch == '{') {
        j->p++;
        const ns_val o = ns_new_object(vm);
        push(vm, o);
        j_ws(j);
        if (j->p < j->e && *j->p == '}') {
            j->p++;
        } else {
            for (;;) {
                j_ws(j);
                if (j->p >= j->e || *j->p != '"') {
                    j->bad = true;
                    break;
                }
                const ns_val k = j_string(j);
                push(vm, k);
                j_ws(j);
                if (j->p >= j->e || *j->p != ':') {
                    j->bad = true;
                    vm->sp--;
                    break;
                }
                j->p++;
                const ns_val v = j_value(j, depth + 1);
                push(vm, v);
                obj_put(vm, o.u.o, k, v);
                vm->sp -= 2;
                j_ws(j);
                if (j->p < j->e && *j->p == ',') {
                    j->p++;
                    continue;
                }
                if (j->p < j->e && *j->p == '}') {
                    j->p++;
                } else {
                    j->bad = true;
                }
                break;
            }
        }
        vm->sp--;
        return o;
    }
    if (!strncmp(j->p, "true", 4)) {
        j->p += 4;
        return ns_bool(true);
    }
    if (!strncmp(j->p, "false", 5)) {
        j->p += 5;
        return ns_bool(false);
    }
    if (!strncmp(j->p, "null", 4)) {
        j->p += 4;
        return ns_null();
    }
    char *end;
    const double d = strtod(j->p, &end);
    if (end == j->p) {
        j->bad = true;
        return ns_null();
    }
    j->p = end;
    return ns_num((float) d);
}

ns_val ns_json_parse(ns_vm *vm, const char *s, size_t n, bool *ok)
{
    jparse j = { vm, s, s + n, false };
    const ns_val v = j_value(&j, 0);
    if (ok) {
        *ok = !j.bad;
    }
    return v;
}

static ns_val f_json_stringify(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    char *b = raw_alloc(vm, 4096);
    const size_t n = ns_json_stringify(vm, argc ? argv[0] : ns_null(), b, 4096);
    if (!n) {
        raw_free(vm, b);
        vm_error(vm, "JSON.stringify: value too large");
    }
    const ns_val r = ns_str(vm, b, n);
    raw_free(vm, b);
    return r;
}

static ns_val f_json_parse(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    if (!argc || argv[0].t != NS_STR) {
        vm_error(vm, "JSON.parse needs a string");
    }
    bool ok;
    const ns_val v = ns_json_parse(vm, ((nstr *) argv[0].u.o)->s, ((nstr *) argv[0].u.o)->len, &ok);
    if (!ok) {
        vm_error(vm, "JSON.parse: bad JSON");
    }
    return v;
}

/* ---------------------------------------------------------------- vm */

void ns_def(ns_vm *vm, const char *name, ns_native fn)
{
    ns_set(vm, name, ns_native_val(vm, fn));
}

void ns_set(ns_vm *vm, const char *name, ns_val v)
{
    ns_obj_set(vm, mkobj(NS_OBJ, vm->globals), name, v);
}

ns_val ns_get(ns_vm *vm, const char *name)
{
    return ns_obj_get(vm, mkobj(NS_OBJ, vm->globals), name);
}

bool ns_has(ns_vm *vm, const char *name)
{
    return obj_find_c(vm->globals, name) >= 0;
}

/* il linguaggio: in flash, nessuna memoria dello script */
static const ns_fnobj F_print = NS_FN(f_print), F_parse_int = NS_FN(f_parse_int), F_parse_float = NS_FN(f_parse_float),
                      F_is_nan = NS_FN(f_is_nan), F_number = NS_FN(f_number), F_string = NS_FN(f_string),
                      F_boolean = NS_FN(f_boolean), F_array = NS_FN(f_array), F_floor = NS_FN(m_floor),
                      F_ceil = NS_FN(m_ceil), F_round = NS_FN(m_round), F_abs = NS_FN(m_abs), F_sqrt = NS_FN(m_sqrt),
                      F_sin = NS_FN(m_sin), F_cos = NS_FN(m_cos), F_tan = NS_FN(m_tan), F_asin = NS_FN(m_asin),
                      F_acos = NS_FN(m_acos), F_atan = NS_FN(m_atan), F_atan2 = NS_FN(m_atan2), F_exp = NS_FN(m_exp),
                      F_log = NS_FN(m_log), F_pow = NS_FN(m_pow), F_min = NS_FN(m_min), F_max = NS_FN(m_max),
                      F_random = NS_FN(m_random), F_trunc = NS_FN(m_trunc), F_sign = NS_FN(m_sign),
                      F_hypot = NS_FN(m_hypot), F_stringify = NS_FN(f_json_stringify), F_parse = NS_FN(f_json_parse),
                      F_keys = NS_FN(f_keys), F_values = NS_FN(f_values);

static const ns_builtin MATH[] = {
    { "floor", &F_floor, NULL, 0 }, { "ceil", &F_ceil, NULL, 0 }, { "round", &F_round, NULL, 0 },
    { "abs", &F_abs, NULL, 0 }, { "sqrt", &F_sqrt, NULL, 0 }, { "sin", &F_sin, NULL, 0 }, { "cos", &F_cos, NULL, 0 },
    { "tan", &F_tan, NULL, 0 }, { "asin", &F_asin, NULL, 0 }, { "acos", &F_acos, NULL, 0 },
    { "atan", &F_atan, NULL, 0 }, { "atan2", &F_atan2, NULL, 0 }, { "exp", &F_exp, NULL, 0 },
    { "log", &F_log, NULL, 0 }, { "pow", &F_pow, NULL, 0 }, { "min", &F_min, NULL, 0 }, { "max", &F_max, NULL, 0 },
    { "random", &F_random, NULL, 0 }, { "trunc", &F_trunc, NULL, 0 }, { "sign", &F_sign, NULL, 0 },
    { "hypot", &F_hypot, NULL, 0 }, { "PI", NULL, NULL, 3.14159265f }, { "E", NULL, NULL, 2.7182818f },
};
static const ns_builtin JSONT[] = { { "stringify", &F_stringify, NULL, 0 }, { "parse", &F_parse, NULL, 0 } };
static const ns_builtin OBJECTT[] = { { "keys", &F_keys, NULL, 0 }, { "values", &F_values, NULL, 0 } };
static const ns_builtin CONSOLE[] = { { "log", &F_print, NULL, 0 } };
static const ns_tabobj T_MATH = NS_TAB(MATH), T_JSON = NS_TAB(JSONT), T_OBJECT = NS_TAB(OBJECTT),
                       T_CONSOLE = NS_TAB(CONSOLE);

static const ns_builtin STD[] = {
    { "print", &F_print, NULL, 0 }, { "parseInt", &F_parse_int, NULL, 0 }, { "parseFloat", &F_parse_float, NULL, 0 },
    { "isNaN", &F_is_nan, NULL, 0 }, { "Number", &F_number, NULL, 0 }, { "String", &F_string, NULL, 0 },
    { "Boolean", &F_boolean, NULL, 0 }, { "Array", &F_array, NULL, 0 }, { "Math", NULL, &T_MATH, 0 },
    { "JSON", NULL, &T_JSON, 0 }, { "Object", NULL, &T_OBJECT, 0 }, { "console", NULL, &T_CONSOLE, 0 },
    { "NaN", NULL, NULL, NAN }, { "Infinity", NULL, NULL, INFINITY },
};

static const ns_builtin *std_table(int *n)
{
    *n = (int) (sizeof(STD) / sizeof(STD[0]));
    return STD;
}

_Static_assert(sizeof(ns_fnobj) == sizeof(nnat) && offsetof(ns_fnobj, fn) == offsetof(nnat, fn), "ns_fnobj");
_Static_assert(offsetof(ns_fnobj, gc_type) == offsetof(gco, type) && offsetof(ns_fnobj, gc_mark) == offsetof(gco, mark),
               "ns_fnobj");

ns_vm *ns_new(const ns_config *cfg)
{
    ns_vm *vm = cfg->alloc(sizeof(ns_vm));
    if (!vm) {
        return NULL;
    }
    memset(vm, 0, sizeof(*vm));
    vm->cfg = *cfg;
    if (!vm->cfg.heap_limit) {
        vm->cfg.heap_limit = 16 * 1024;
    }
    vm->gc_next = vm->cfg.heap_limit / 2;
    vm->seed = 2463534242u;
    jmp_buf jb;
    vm->jb = &jb;
    if (setjmp(jb)) {
        vm->jb = NULL;
        return vm;                      /* niente memoria: l'errore resta, ns_run lo dice */
    }
    vm->in_gc = true;                   /* niente raccolta prima che le globali ci siano */
    vm->globals = gc_new(vm, sizeof(nobj), G_OBJ);
    vm->globals->n = vm->globals->cap = 0;
    vm->globals->k = vm->globals->v = NULL;
    vm->in_gc = false;
    vm->jb = NULL;
    return vm;
}

void ns_free(ns_vm *vm)
{
    if (!vm) {
        return;
    }
    for (gco *o = vm->objs, *n; o; o = n) {
        n = o->next;
        free_obj(vm, o);
    }
    for (proto *p = vm->protos, *n; p; p = n) {
        n = p->next;
        raw_free(vm, p);                /* un blocco solo (proto_finish) */
    }
    raw_free(vm, vm->names);
    raw_free(vm, vm->name_arena);
    vm->cfg.free(vm);
}

bool ns_run(ns_vm *vm, const char *src, size_t len)
{
    if (vm->err[0]) {
        return false;
    }
    char base;
    const char *prev_base = vm->stack_base;
    enter(vm, &base);
    jmp_buf jb;
    jmp_buf *prev = vm->jb;
    vm->jb = &jb;
    const int sp = vm->sp, fp = vm->fp;
    if (setjmp(jb)) {
        vm->sp = sp;
        vm->fp = fp;
        vm->jb = prev;
        vm->stack_base = prev_base;
        return false;
    }
    char err[160] = "";
    proto *p = compile(vm, src, len, err, sizeof(err));
    if (!p) {
        snprintf(vm->err, sizeof(vm->err), "%s", err);
        vm->jb = prev;
        vm->stack_base = prev_base;
        return false;
    }
    nfun *fn = gc_new(vm, sizeof(nfun), G_FUN);
    fn->p = p;
    fn->env = NULL;
    push(vm, mkobj(NS_FUN, fn));
    if (call_setup(vm, 0, ns_null())) {
        execute(vm, vm->fp - 1);
    }
    vm->sp = sp;
    vm->jb = prev;
    vm->stack_base = prev_base;
    return true;
}

bool ns_call_value(ns_vm *vm, ns_val fn, ns_val *argv, int argc, ns_val *ret)
{
    if (vm->err[0]) {
        return false;
    }
    char base;
    const char *prev_base = vm->stack_base;
    if (!prev_base) {
        enter(vm, &base);               /* da fuori: un budget nuovo; da una funzione del sistema: lo stesso */
    }
    jmp_buf jb;
    jmp_buf *prev = vm->jb;
    vm->jb = &jb;
    const int sp = vm->sp, fp = vm->fp;
    if (setjmp(jb)) {
        vm->sp = sp;
        vm->fp = fp;
        vm->jb = prev;
        vm->stack_base = prev_base;
        return false;
    }
    const ns_val r = call_value(vm, fn, ns_null(), argv, argc);
    if (ret) {
        *ret = r;
    }
    vm->sp = sp;
    vm->jb = prev;
    vm->stack_base = prev_base;
    return true;
}

bool ns_call(ns_vm *vm, const char *name, ns_val *argv, int argc, ns_val *ret)
{
    const int i = obj_find_c(vm->globals, name);
    if (i < 0) {
        return false;
    }
    const ns_val fn = vm->globals->v[i];
    if (fn.t != NS_FUN && fn.t != NS_NAT) {
        return false;
    }
    return ns_call_value(vm, fn, argv, argc, ret);
}

bool ns_check(const ns_config *cfg, const char *src, size_t len, char *err, size_t errn)
{
    ns_vm *vm = ns_new(cfg);
    if (!vm) {
        snprintf(err, errn, "out of memory");
        return false;
    }
    bool ok = false;
    char base;
    enter(vm, &base);
    jmp_buf jb;
    vm->jb = &jb;
    if (setjmp(jb) == 0) {
        ok = compile(vm, src, len, err, errn) != NULL;
    } else {
        snprintf(err, errn, "%s", vm->err[0] ? vm->err : "out of memory");
    }
    vm->jb = NULL;
    ns_free(vm);
    return ok;
}
