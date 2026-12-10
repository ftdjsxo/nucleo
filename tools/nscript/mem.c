/* Quanta memoria occupa uno script sulla scheda (puntatori a 32 bit): tools/nscript/mem.sh FILE.js
   Compila ed esegue il primo livello e start() con funzioni dell'app finte, poi conta gli oggetti per tipo e
   stima i byte come nella zona di un'app (ogni blocco: 4 byte di misura + 4 dell'allocatore). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../os/main/nscript.h"

static ns_val stub(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm; (void) self; (void) argv; (void) argc;
    return ns_num(0);
}

static ns_val stub_load(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm; (void) self;
    return argc > 1 ? argv[1] : ns_null();
}

static const ns_fnobj F_stub = NS_FN(stub), F_load = NS_FN(stub_load);
static const ns_builtin APP[] = {
    { "clear", &F_stub, NULL, 0 }, { "rect", &F_stub, NULL, 0 }, { "circle", &F_stub, NULL, 0 },
    { "line", &F_stub, NULL, 0 }, { "text", &F_stub, NULL, 0 }, { "textWidth", &F_stub, NULL, 0 },
    { "paragraph", &F_stub, NULL, 0 }, { "button", &F_stub, NULL, 0 }, { "tapped", &F_stub, NULL, 0 },
    { "rgb", &F_stub, NULL, 0 }, { "now", &F_stub, NULL, 0 }, { "date", &F_stub, NULL, 0 },
    { "save", &F_stub, NULL, 0 }, { "load", &F_load, NULL, 0 }, { "print", &F_stub, NULL, 0 },
    { "quit", &F_stub, NULL, 0 }, { "ask", &F_stub, NULL, 0 }, { "menu", &F_stub, NULL, 0 },
    { "alert", &F_stub, NULL, 0 }, { "confirm", &F_stub, NULL, 0 }, { "fetch", &F_stub, NULL, 0 },
    { "W", NULL, NULL, 240 }, { "H", NULL, NULL, 320 }, { "BG", NULL, NULL, 0 }, { "CARD", NULL, NULL, 0 },
    { "FILL", NULL, NULL, 0 }, { "TEXT", NULL, NULL, 0 }, { "DIM", NULL, NULL, 0 }, { "FAINT", NULL, NULL, 0 },
    { "RED", NULL, NULL, 0 }, { "GREEN", NULL, NULL, 0 }, { "BLUE", NULL, NULL, 0 }, { "YELLOW", NULL, NULL, 0 },
    { "ORANGE", NULL, NULL, 0 }, { "PURPLE", NULL, NULL, 0 }, { "PINK", NULL, NULL, 0 }, { "TEAL", NULL, NULL, 0 },
    { "WHITE", NULL, NULL, 0 }, { "BLACK", NULL, NULL, 0 }, { "GRAY", NULL, NULL, 0 }, { "ACCENT", NULL, NULL, 0 },
};

#define BLK(n) ((((n) + 8) + 3) & ~3u)

int main(int argc, char **argv)
{
    if (argc < 2) {
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    static char src[32768];
    const size_t n = f ? fread(src, 1, sizeof(src) - 1, f) : 0;
    if (f) {
        fclose(f);
    }
    ns_config cfg = { malloc, free, 12 * 1024, 0, 0, NULL, NULL, APP, (int) (sizeof(APP) / sizeof(APP[0])) };
    ns_vm *vm = ns_new(&cfg);
    if (!ns_run(vm, src, n)) {
        printf("errore: %s\n", ns_error(vm));
        return 1;
    }
    ns_call(vm, "start", NULL, 0, NULL);
    ns_val dt = ns_num(0.03f);
    ns_call(vm, "update", &dt, 1, NULL);
    ns_call(vm, "draw", NULL, 0, NULL);
    if (ns_error(vm)) {
        printf("errore: %s\n", ns_error(vm));
    }
    ns_stats_t st;
    ns_stats(vm, &st);
    /* misure a 32 bit (os/main/nscript.c): intestazione 8, stringa +8, array/oggetto +12, ambiente +8 */
    const unsigned s_str = st.count[1] * BLK(16) + st.items[1], s_arr = st.count[2] * BLK(20) + st.items[2] * 8,
                   s_obj = st.count[3] * BLK(20) + st.items[3] * 16, s_fun = st.count[4] * BLK(16),
                   s_env = st.count[6] * BLK(16) + st.items[6] * 8, s_pro = st.protos * BLK(40),
                   s_code = st.code, s_k = st.consts * 8 + st.names * 4 + 8, s_lines = st.lines,
                   s_names = st.names * 16 + st.name_chars + st.names * 2 + 8;
    printf("%s: %zu byte di sorgente\n", argv[1], n);
    printf("  nomi       %4u (%u, %u caratteri, in un blocco)\n", s_names, st.names, st.name_chars);
    printf("  stringhe   %4u (%u, %u caratteri)\n", s_str, st.count[1], st.items[1]);
    printf("  array      %4u (%u, %u posti)\n", s_arr, st.count[2], st.items[2]);
    printf("  oggetti    %4u (%u, %u posti)\n", s_obj, st.count[3], st.items[3]);
    printf("  funzioni   %4u (%u chiusure)\n", s_fun, st.count[4]);
    printf("  ambienti   %4u (%u, %u posti)\n", s_env, st.count[6], st.items[6]);
    printf("  prototipi  %4u (%u)\n", s_pro, st.protos);
    printf("  codice     %4u\n", s_code);
    printf("  costanti   %4u (%u, piu' %u nomi)\n", s_k, st.consts, st.names);
    printf("  righe      %4u (%u)\n", s_lines, st.lines);
    printf("  totale     %4u (piu' la macchina, circa 2 KB)\n",
           s_names + s_str + s_arr + s_obj + s_fun + s_env + s_pro + s_code + s_k + s_lines);
    ns_free(vm);
    return 0;
}
