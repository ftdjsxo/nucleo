/* Prove di NucleoScript sul Mac: tools/nscript/run.sh (clang con AddressSanitizer). Ogni caso e' uno
   script e l'uscita attesa di print(); il mucchio e' piccolo (16 KB) per far lavorare spesso la raccolta. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../os/main/nscript.h"

static char out[8192];
static size_t outn;

static ns_val t_print(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    for (int i = 0; i < argc; i++) {
        char b[512];
        ns_tostring(argv[i], b, sizeof(b));
        outn += (size_t) snprintf(out + outn, sizeof(out) - outn, "%s%s", i ? " " : "", b);
    }
    outn += (size_t) snprintf(out + outn, sizeof(out) - outn, "\n");
    return ns_null();
}

static int fails;

static void check(const char *name, const char *src, const char *want)
{
    ns_config cfg = { malloc, free, 16 * 1024, 64 * 1024, 200000, NULL, NULL, NULL, 0 };
    ns_vm *vm = ns_new(&cfg);
    ns_def(vm, "print", t_print);
    outn = 0;
    out[0] = 0;
    const bool ok = ns_run(vm, src, strlen(src));
    if (ok && ns_has(vm, "main")) {
        ns_call(vm, "main", NULL, 0, NULL);
    }
    const char *err = ns_error(vm);
    if (err) {
        outn += (size_t) snprintf(out + outn, sizeof(out) - outn, "ERROR %s\n", err);
    }
    if (strcmp(out, want)) {
        printf("FAIL %s\n--- got:\n%s--- want:\n%s\n", name, out, want);
        fails++;
    } else {
        printf("ok   %s\n", name);
    }
    ns_free(vm);
}

int main(void)
{
    check("arith", "print(1+2*3, 7/2, 7%3, 2**10, -5+1, (1+2)*3);", "7 3.5 1 1024 -4 9\n");
    check("strings", "let s='ab'+'cd'; print(s, s.length, s.toUpperCase(), s.slice(1,3), s.indexOf('c'), 'x'+1+2);",
          "abcd 4 ABCD bc 2 x12\n");
    check("template", "let n=3; print(`n=${n} sq=${n*n}!`);", "n=3 sq=9!\n");
    check("vars", "let a=1; var b=2; const c=3; a+=b*c; a++; print(a, typeof a, typeof 'x', typeof null);",
          "8 number string undefined\n");
    check("if", "let x=5; if (x>3) print('big'); else print('small'); print(x>3 ? 'y':'n');", "big\ny\n");
    check("loops", "let s=0; for (let i=0;i<10;i++) { if (i==5) continue; if (i==8) break; s+=i; } print(s);"
                   "let j=0; while (j<3) j++; print(j); let k=0; do { k+=2; } while (k<5); print(k);",
          "23\n3\n6\n");
    check("arrays", "let a=[3,1,2]; a.push(5); print(a.length, a[0], a.join('-'));"
                    "a.sort(); print(a.join(',')); print(a.map(x=>x*2).join(','), a.filter(x=>x>2).length);"
                    "print(a.reduce((s,x)=>s+x, 0), a.indexOf(5), a.includes(9)); a.length=0; print(a.length);",
          "4 3 3-1-2-5\n1,2,3,5\n2,4,6,10 2\n11 3 false\n0\n");
    check("objects", "let o={a:1, b:'x', 'c d':[1,2]}; o.e=5; o['f']=6; print(o.a, o.b, o['c d'][1], o.e+o.f);"
                     "print(Object.keys(o).join(',')); let a=7; let p={a, n:2}; print(p.a+p.n); print('a' in o, 'z' in o);",
          "1 x 2 11\na,b,c d,e,f\n9\ntrue false\n");
    check("functions", "function f(x){ return x*2; } const g=(a,b)=>a+b; const h=x=>{ let y=x+1; return y; };"
                       "print(f(4), g(2,3), h(9), (function(){ return 'anon'; })());",
          "8 5 10 anon\n");
    check("closures", "function counter(){ let n=0; return ()=>{ n++; return n; }; }"
                      "const c=counter(); c(); c(); print(c()); const d=counter(); print(d());",
          "3\n1\n");
    check("recursion", "function fib(n){ return n<2 ? n : fib(n-1)+fib(n-2); } print(fib(15));", "610\n");
    check("hoisting", "function main(){ print(helper(2)); } function helper(x){ return x+1; }", "3\n");
    check("for-of", "let s=''; for (const x of ['a','b','c']) s+=x; print(s); let n=0; for (let k in {p:1,q:2}) n++; print(n);",
          "abc\n2\n");
    check("switch", "function f(x){ switch(x){ case 1: return 'one'; case 2: case 3: return 'few'; default: return 'many'; } }"
                    "print(f(1), f(3), f(9)); let r=''; switch('b'){ case 'a': r+='a'; case 'b': r+='b'; case 'c': r+='c'; break; case 'd': r+='d'; } print(r);",
          "one few many\nbc\n");
    check("math", "print(Math.floor(2.7), Math.max(1,5,3), Math.abs(-3), Math.round(2.5), Math.sqrt(16), Math.PI>3);",
          "2 5 3 3 4 true\n");
    check("json", "let o=JSON.parse('{\"a\":[1,2,{\"b\":\"x\"}],\"c\":true}'); print(o.a[2].b, o.c, JSON.stringify(o));",
          "x true {\"a\":[1,2,{\"b\":\"x\"}],\"c\":true}\n");
    check("number-fmt", "print(0.1+0.2, 1/3, 100, -2.5, 1e6, (3.14159).toFixed(2));", "0.3 0.333333 100 -2.5 1000000 3.14\n");
    check("logic", "print(null || 'd', 0 && 5, 1 && 2, !0, '' || 'e', 3 == 3, 3 === 3, 'a' != 'b');",
          "d 0 2 true e true true true\n");
    check("str-methods", "let s='  Hello World  '; print(s.trim(), s.trim().split(' ').length, 'a,b,c'.split(',')[1],"
                         "'abc'.replace('b','X'), '5'.padStart(3,'0'), 'ab'.repeat(3), 'Hi'.charAt(1), 'abc'.startsWith('ab'));",
          "Hello World 2 b aXc 005 ababab i true\n");
    check("errors-undefined", "print(nope);", "ERROR line 1: 'nope' is not defined\n");
    check("errors-null", "let o=null;\nprint(o.x);", "ERROR line 2: cannot read 'x' of null\n");
    check("compile-error", "let x = ;", "ERROR line 1: unexpected ';'\n");
    check("gc-stress", "let a=[]; for (let i=0;i<2000;i++){ a.push('s'+i); if (a.length>50) a.shift(); } print(a.length, a[49]);"
                       "let o={}; for (let i=0;i<300;i++){ o={v:i, t:[i,i+1]}; } print(o.v, o.t[1]);",
          "50 s1999\n299 300\n");
    check("nested-closure-loop", "let fs=[]; for (let i=0;i<3;i++){ fs.push(()=>i); } print(fs.length);"
                                 "function mk(a){ return function(b){ return function(c){ return a+b+c; }; }; } print(mk(1)(2)(3));",
          "3\n6\n");
    check("static", "print(String.fromCharCode(72,105), Array.isArray([1]), Number.isInteger(3), +'5'+1);", "Hi true true 6\n");
    check("arrow-paren", "const f=(x)=>(x+1)*2; print(f(1), ((2)+3));", "4 5\n");
    check("array-methods2", "let a=[1,2,3,4]; print(a.slice(1,3).join(''), a.find(x=>x>2), a.findIndex(x=>x>2), a.some(x=>x>3), a.every(x=>x>0));"
                            "a.splice(1,2); print(a.join(',')); a.unshift(0); print(a.join(','), a.reverse().join(','));",
          "23 3 2 true true\n1,4\n0,1,4 4,1,0\n");
    check("new-array", "let g = new Array(3).fill(0); g[1]=5; print(g.join(','), Array(2).length);", "0,5,0 2\n");
    check("compound-member", "let o={n:1, a:[1,2]}; o.n+=4; o.a[1]*=10; o.n++; print(o.n, o.a[1]);", "6 20\n");
    check("hoist-top", "let v = twice(4); print(v); function twice(x) { return x * 2; }", "8\n");
    check("shadow-builtin", "let Math = 3; print(Math + 1); function f() { return String(7); } print(f());", "4\n7\n");
    check("builtin-readonly", "Math.PI = 3;", "ERROR line 1: cannot change 'PI' of a built-in object\n");
    check("builtin-cache", "let s = 0; for (let i = 0; i < 5; i++) s += Math.floor(i / 2); print(s, Math.max(1, 2));", "4 2\n");
    check("inline-grow", "let p=[1,2]; for (let i=3;i<40;i++) p.push(i); let o={a:1}; for (let i=0;i<20;i++) o['k'+i]=i;"
                         "p.splice(0,30); print(p.join(','), Object.keys(o).length, o.k19, o.a);", "31,32,33,34,35,36,37,38,39 21 19 1\n");
    check("endless-loop", "let i=0; while (true) { i++; }", "ERROR line 1: the script ran too long without stopping (an endless loop?)\n");
    check("endless-recursion", "function f(n){ return f(n+1); } f(0);", "ERROR line 1: too much recursion\n");
    {
        /* annidamento profondo: un errore del compilatore, non un crash */
        static char deep[4000];
        size_t o = 0;
        o += (size_t) snprintf(deep + o, sizeof(deep) - o, "let x = ");
        for (int i = 0; i < 600; i++) {
            deep[o++] = '(';
        }
        deep[o++] = '1';
        for (int i = 0; i < 600; i++) {
            deep[o++] = ')';
        }
        deep[o++] = ';';
        deep[o] = 0;
        check("deep-nesting", deep, "ERROR line 1: code nested too deeply\n");
    }
    printf(fails ? "\n%d FALLITE\n" : "\ntutte ok\n", fails);
    return fails != 0;
}
