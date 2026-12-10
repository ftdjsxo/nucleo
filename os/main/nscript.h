/*
 * NucleoScript - il linguaggio delle app generate da Claude (un sottoinsieme di JavaScript)
 *
 * Numeri (float), stringhe, true/false/null, array, oggetti, funzioni con chiusure (function e =>).
 * let/const/var, if/else, while, for (;;), for (x of a), break/continue/return, operatori di JavaScript
 * (=== e == sono uguali), ?:, &&/||, template `a ${b}`. Niente classi, this, eccezioni, regex.
 *
 * Il sorgente si compila in bytecode (una passata), poi gira su una macchina a pila. La memoria viene
 * dalle funzioni passate a ns_new (nella zona del processo, per un'app): un mark-and-sweep la recupera.
 * Le dichiarazioni al primo livello sono globali (per nome, risolte quando servono: l'ordine non conta).
 * Portabile: nessuna dipendenza da ESP-IDF (si prova sul Mac: tools/nscript/run.sh).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ns_vm ns_vm;

enum { NS_NULL, NS_BOOL, NS_NUM, NS_STR, NS_ARR, NS_OBJ, NS_FUN, NS_NAT };

typedef struct {
    uint8_t t;
    union {
        float n;
        bool b;
        void *o;
    } u;
} ns_val;

/* una funzione del sistema: argomenti in argv (argc), self = l'oggetto prima del punto (o null) */
typedef ns_val (*ns_native)(ns_vm *vm, ns_val self, ns_val *argv, int argc);

/*
 * Nomi del sistema in flash, senza memoria dello script: una tabella di ns_builtin (funzioni, numeri, oggetti
 * con le loro tabelle, come Math). Lo script li trova quando un nome non e' tra le sue globali (le sue
 * dichiarazioni hanno la precedenza). Le funzioni e gli oggetti si dichiarano con NS_FN e NS_TAB:
 *   static const ns_fnobj F_rect = NS_FN(n_rect);
 *   static const ns_builtin APP[] = { { "rect", &F_rect }, { "W", NULL, NULL, 240 } };
 */
typedef struct ns_builtin ns_builtin;
typedef struct {
    void *gc_next;
    uint8_t gc_type, gc_mark;           /* come gli oggetti della macchina: segnato per sempre */
    ns_native fn;
} ns_fnobj;
typedef struct {
    void *gc_next;
    uint8_t gc_type, gc_mark;
    uint16_t n;
    const ns_builtin *tab;
} ns_tabobj;
struct ns_builtin {
    const char *name;
    const ns_fnobj *fn;                 /* una funzione, o */
    const ns_tabobj *tab;               /* un oggetto, o (tutti e due NULL) */
    float num;                          /* un numero */
};
#define NS_FN(f) { NULL, 5, 2, (f) }
#define NS_TAB(t) { NULL, 7, 2, (uint16_t) (sizeof(t) / sizeof((t)[0])), (t) }

typedef struct {
    void *(*alloc)(size_t n);
    void (*free)(void *p);
    size_t heap_limit;                  /* oltre, si raccoglie prima di allocare */
    size_t stack_limit;                 /* byte di pila C per il compilatore e le chiamate annidate (0: senza) */
    uint32_t budget;                    /* salti indietro e chiamate per ogni ns_run/ns_call (0: senza): i cicli
                                           infiniti diventano un errore invece di fermare il sistema */
    /* la memoria del compilatore (sparisce alla fine della compilazione): NULL, quella di alloc */
    void *(*scratch_alloc)(size_t n);
    void (*scratch_free)(void *p);
    /* i nomi di chi usa la macchina (prima di quelli del linguaggio) */
    const ns_builtin *builtins;
    int nbuiltins;
} ns_config;

ns_vm *ns_new(const ns_config *cfg);
void ns_set_user(ns_vm *vm, void *user);        /* un puntatore per le funzioni del sistema */
void *ns_user(ns_vm *vm);
void ns_free(ns_vm *vm);
/* compila ed esegue il primo livello; false con l'errore in ns_error (riga compresa) */
bool ns_run(ns_vm *vm, const char *src, size_t len);
/* solo la compilazione (per controllare uno script): false con l'errore in err */
bool ns_check(const ns_config *cfg, const char *src, size_t len, char *err, size_t errn);
/* chiama la funzione globale name se c'e' (true); un errore a meta' resta in ns_error */
bool ns_call(ns_vm *vm, const char *name, ns_val *argv, int argc, ns_val *ret);
/* chiama un valore funzione (callback salvata) */
bool ns_call_value(ns_vm *vm, ns_val fn, ns_val *argv, int argc, ns_val *ret);
bool ns_has(ns_vm *vm, const char *name);
const char *ns_error(ns_vm *vm);
void ns_clear_error(ns_vm *vm);

void ns_def(ns_vm *vm, const char *name, ns_native fn);
void ns_set(ns_vm *vm, const char *name, ns_val v);
ns_val ns_get(ns_vm *vm, const char *name);
/* un oggetto globale con funzioni (Math, JSON...) */
ns_val ns_new_object(ns_vm *vm);
void ns_obj_set(ns_vm *vm, ns_val obj, const char *key, ns_val v);
ns_val ns_obj_get(ns_vm *vm, ns_val obj, const char *key);
ns_val ns_native_val(ns_vm *vm, ns_native fn);
ns_val ns_new_array(ns_vm *vm);
void ns_arr_push(ns_vm *vm, ns_val arr, ns_val v);
int ns_arr_len(ns_val arr);
ns_val ns_arr_get(ns_val arr, int i);

ns_val ns_num(float n);
ns_val ns_bool(bool b);
ns_val ns_null(void);
ns_val ns_str(ns_vm *vm, const char *s, size_t n);
ns_val ns_cstr(ns_vm *vm, const char *s);
const char *ns_str_ptr(ns_val v);       /* NULL se non e' una stringa */
size_t ns_str_len(ns_val v);
bool ns_truthy(ns_val v);
float ns_tonum(ns_val v);
/* testo di un valore (String(x)) in buf */
size_t ns_tostring(ns_val v, char *buf, size_t n);
/* un valore tenuto vivo durante un'allocazione in una funzione del sistema (sulla pila della macchina) */
void ns_push(ns_vm *vm, ns_val v);
void ns_pop(ns_vm *vm, int n);
/* errore dalla funzione del sistema: interrompe lo script */
ns_val ns_throw(ns_vm *vm, const char *msg);

/* un valore da tenere vivo fuori dallo script (callback): fino a ns_unroot */
void ns_root(ns_vm *vm, ns_val v);
void ns_unroot(ns_vm *vm, ns_val v);
/* JSON */
size_t ns_json_stringify(ns_vm *vm, ns_val v, char *buf, size_t n);   /* 0 se non entra */
ns_val ns_json_parse(ns_vm *vm, const char *s, size_t n, bool *ok);
size_t ns_heap_used(ns_vm *vm);
void ns_seed(ns_vm *vm, uint32_t seed);          /* Math.random */
/* per misurare la memoria: oggetti per tipo (indice G_*: 1 stringhe, 2 array, 3 oggetti, 4 funzioni, 6 ambienti) e
   quanto contengono (caratteri, posti), funzioni compilate e il loro codice, costanti e righe */
typedef struct {
    uint32_t count[8], items[8];
    uint32_t protos, code, consts, lines, names, name_chars;
} ns_stats_t;
void ns_stats(ns_vm *vm, ns_stats_t *st);
