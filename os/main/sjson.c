/*
 * Nucleo - lettore JSON a flusso (vedi sjson.h)
 */
#include <string.h>
#include "sjson.h"

enum { ST_VALUE, ST_STR, ST_ESC, ST_UNI, ST_PRIM, ST_AFTER, ST_COLON };

void sjson_init(sjson_t *j, sjson_cb cb, void *ctx)
{
    memset(j, 0, sizeof(*j));
    j->cb = cb;
    j->ctx = ctx;
}

int sjson_index(const sjson_t *j, int level)
{
    return level >= 0 && level < SJSON_DEPTH ? j->idx[level] : 0;
}

static void put(sjson_t *j, char c)
{
    if (j->vlen < SJSON_VAL - 1) {
        j->val[j->vlen++] = c;
    }
}

static void put_utf8(sjson_t *j, uint32_t cp)
{
    if (cp >= 0xD800 && cp <= 0xDFFF) {
        put(j, '?');                /* meta' di una coppia surrogata: fuori dai font comunque */
    } else if (cp < 0x80) {
        put(j, (char) cp);
    } else if (cp < 0x800) {
        put(j, (char) (0xC0 | (cp >> 6)));
        put(j, (char) (0x80 | (cp & 0x3F)));
    } else {
        put(j, (char) (0xE0 | (cp >> 12)));
        put(j, (char) (0x80 | ((cp >> 6) & 0x3F)));
        put(j, (char) (0x80 | (cp & 0x3F)));
    }
}

/* percorso del valore che sta per chiudersi: quello del contenitore, piu' la chiave negli oggetti */
static void value_path(sjson_t *j)
{
    int n = j->base[j->depth];
    if (j->depth > 0 && !j->arr[j->depth]) {
        const int kl = (int) strlen(j->key);
        if (n && n < SJSON_PATH - 1) {
            j->path[n++] = '.';
        }
        const int k = kl < SJSON_PATH - 1 - n ? kl : SJSON_PATH - 1 - n;
        memcpy(j->path + n, j->key, k);
        n += k;
    }
    j->path[n] = 0;
}

static void emit(sjson_t *j, int type)
{
    j->val[j->vlen] = 0;
    value_path(j);
    if (j->cb) {
        j->cb(j, j->path, j->val, type);
    }
    j->st = ST_AFTER;
}

static void sj_open(sjson_t *j, bool is_arr)
{
    value_path(j);
    if (j->depth + 1 >= SJSON_DEPTH) {
        j->error = true;
        return;
    }
    int n = (int) strlen(j->path);
    if (is_arr && n < SJSON_PATH - 3) {
        j->path[n++] = '[';
        j->path[n++] = ']';
        j->path[n] = 0;
    }
    j->depth++;
    j->base[j->depth] = (uint8_t) n;
    j->arr[j->depth] = is_arr;
    j->idx[j->depth] = 0;
    j->key_next = !is_arr;
    j->key[0] = 0;
    j->st = ST_VALUE;
}

static void sj_close(sjson_t *j)
{
    if (j->depth > 0) {
        j->depth--;
    }
    j->path[j->base[j->depth]] = 0;
    j->key_next = false;
    j->st = ST_AFTER;
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0));
}

void sjson_feed(sjson_t *j, const char *data, int n)
{
    for (int i = 0; i < n && !j->error; i++) {
        const char c = data[i];
        switch (j->st) {
        case ST_STR:
            if (c == '\\') {
                j->st = ST_ESC;
            } else if (c == '"') {
                if (j->key_next) {
                    j->val[j->vlen] = 0;
                    memcpy(j->key, j->val, j->vlen < (int) sizeof(j->key) - 1 ? j->vlen + 1 : sizeof(j->key) - 1);
                    j->key[sizeof(j->key) - 1] = 0;
                    j->key_next = false;
                    j->st = ST_COLON;
                } else {
                    emit(j, SJ_STR);
                }
            } else {
                put(j, c);
            }
            continue;
        case ST_ESC:
            j->st = ST_STR;
            switch (c) {
            case 'n': put(j, '\n'); break;
            case 't': put(j, '\t'); break;
            case 'r': put(j, '\r'); break;
            case 'b': case 'f': break;
            case 'u': j->st = ST_UNI; j->uni = 0; j->uni_n = 0; break;
            default: put(j, c); break;
            }
            continue;
        case ST_UNI:
            j->uni = (j->uni << 4) | (uint32_t) hexval(c);
            if (++j->uni_n == 4) {
                put_utf8(j, j->uni);
                j->st = ST_STR;
            }
            continue;
        case ST_PRIM:
            if (c != ',' && c != '}' && c != ']' && c != ' ' && c != '\n' && c != '\r' && c != '\t') {
                put(j, c);
                continue;
            }
            emit(j, j->val[0] == 't' ? SJ_TRUE : j->val[0] == 'f' ? SJ_FALSE : j->val[0] == 'n' ? SJ_NULL : SJ_NUM);
            break;                  /* il carattere che l'ha chiuso si guarda qui sotto */
        default:
            break;
        }
        switch (c) {
        case ' ': case '\n': case '\r': case '\t':
            break;
        case '{':
            sj_open(j, false);
            break;
        case '[':
            sj_open(j, true);
            break;
        case '}':
        case ']':
            sj_close(j);
            break;
        case ',':
            if (j->arr[j->depth]) {
                j->idx[j->depth]++;
            } else {
                j->key_next = true;
            }
            j->st = ST_VALUE;
            break;
        case ':':
            j->st = ST_VALUE;
            break;
        case '"':
            j->vlen = 0;
            j->st = ST_STR;
            break;
        default:
            j->vlen = 0;
            put(j, c);
            j->st = ST_PRIM;
            break;
        }
    }
}
