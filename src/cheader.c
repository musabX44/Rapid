/* C header okuyucusu: `header "x.h";` direktifinin karsiligi.
   Bir C header'indaki fonksiyon prototiplerini okur ve her biri icin Rapid'in
   `extern fn` bildirimine esdeger bir Function dugumu uretir. Boylece C
   kutuphanesini cagirmak icin ayri bir C-yardimci dosyasina gerek kalmaz; kutuphane
   `link "..."` ile baglanir.

   Kapsam (bilerek dar): duz prototipler, temel C tipleri ve typedef'lenmis
   stdint/size_t tipleri, T* (tek seviye) ve opak yapi isaretcileri. Fonksiyon
   isaretcileri, yapi degeri ile donus, T** ve gövdeli fonksiyonlar desteklenmez;
   bunlar sessizce atlanir (cagri yapilirsa derleyici "tanimsiz fonksiyon" der). */
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include <ctype.h>

typedef struct { char text[64]; char kind; int line; } CTok; /* kind: 'i' ident, 'p' punct, 'n' number */
typedef struct { CTok *v; int n, cap; } CToks;

static void ct_push(CToks *t, const char *text, char kind, int line) {
    if (t->n >= t->cap) {
        t->cap = t->cap ? t->cap * 2 : 256;
        t->v = realloc(t->v, sizeof(CTok) * (size_t)t->cap);
    }
    snprintf(t->v[t->n].text, sizeof(t->v[t->n].text), "%s", text);
    t->v[t->n].kind = kind;
    t->v[t->n].line = line;
    t->n++;
}

/* Yorumlari ve preprocessor satirlarini (\ ile devam edenler dahil) atar,
   sonra belirtecleri cikarir. */
static CToks ct_tokenize(const char *src) {
    CToks t = {0};
    size_t n = strlen(src);
    char *clean = malloc(n + 1);
    size_t w = 0;
    int bol = 1;                 /* satir basi (yalnizca bosluk gordu) */
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) i++;
            i++;
            clean[w++] = ' ';
            continue;
        }
        if (src[i] == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') i++;
            i--;
            continue;
        }
        if (bol && src[i] == '#') {        /* preprocessor satiri: sonuna kadar (\ devamli) atla */
            while (i < n && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') i++;
                i++;
            }
            clean[w++] = '\n';
            bol = 1;
            continue;
        }
        if (src[i] == '\n') bol = 1;
        else if (!isspace((unsigned char)src[i])) bol = 0;
        clean[w++] = src[i];
    }
    clean[w] = 0;
    size_t i = 0;
    int line = 1;
    while (i < w) {
        unsigned char c = (unsigned char)clean[i];
        if (isspace(c)) { if (c == '\n') line++; i++; continue; }
        if (isalpha(c) || c == '_') {
            char buf[64]; size_t k = 0;
            while (i < w && (isalnum((unsigned char)clean[i]) || clean[i] == '_')) {
                if (k < sizeof(buf) - 1) buf[k++] = clean[i];
                i++;
            }
            buf[k] = 0;
            ct_push(&t, buf, 'i', line);
            continue;
        }
        if (isdigit(c)) {
            while (i < w && (isalnum((unsigned char)clean[i]) || clean[i] == '.')) i++;
            ct_push(&t, "0", 'n', line);
            continue;
        }
        if (c == '.' && i + 2 < w && clean[i + 1] == '.' && clean[i + 2] == '.') {
            ct_push(&t, "...", 'p', line);
            i += 3;
            continue;
        }
        char p[2] = { (char)c, 0 };
        ct_push(&t, p, 'p', line);
        i++;
    }
    free(clean);
    return t;
}

/* __attribute__((...)) ve __extension__ gibi GCC/clang uzantilarini ve bunlarin
   parantez gruplarini cikarir; extern/static/inline/restrict gibi bildirim
   belirtecleri de burada atilir. */
static int ct_is_noise(const char *s) {
    return !strcmp(s, "extern") || !strcmp(s, "static") || !strcmp(s, "inline") ||
           !strcmp(s, "restrict") || !strcmp(s, "volatile") || !strcmp(s, "register") ||
           !strcmp(s, "_Noreturn") || !strcmp(s, "__inline") || !strcmp(s, "__restrict") ||
           !strcmp(s, "__extension__");
}

static CToks ct_strip(CToks in) {
    CToks out = {0};
    for (int i = 0; i < in.n; i++) {
        if (in.v[i].kind == 'i' && (strncmp(in.v[i].text, "__", 2) == 0) &&
            !ct_is_noise(in.v[i].text)) {
            /* __attribute__((...)) gibi: ardindan gelen parantez grubunu da at */
            if (i + 1 < in.n && !strcmp(in.v[i + 1].text, "(")) {
                int depth = 0;
                i++;
                do {
                    if (!strcmp(in.v[i].text, "(")) depth++;
                    else if (!strcmp(in.v[i].text, ")")) depth--;
                    i++;
                } while (i < in.n && depth > 0);
                i--;
            }
            continue;
        }
        if (in.v[i].kind == 'i' && ct_is_noise(in.v[i].text)) continue;
        ct_push(&out, in.v[i].text, in.v[i].kind, in.v[i].line);
        out.v[out.n - 1].kind = in.v[i].kind;
    }
    free(in.v);
    return out;
}

/* C tip belirtecleri -> Rapid tipi. Tek seviye isaretci (ptr) desteklenir. */
typedef struct { TypeKind t; TypeKind elem; int ok; } CMap;

static int is_type_word(const char *s) {
    return !strcmp(s, "void") || !strcmp(s, "char") || !strcmp(s, "short") || !strcmp(s, "int") ||
           !strcmp(s, "long") || !strcmp(s, "float") || !strcmp(s, "double") || !strcmp(s, "signed") ||
           !strcmp(s, "unsigned") || !strcmp(s, "const") || !strcmp(s, "_Bool") || !strcmp(s, "bool");
}

/* Tip belirtec dizisini (isaretciler ve ad haric) Rapid tipine cevirir. */
static CMap map_ctype(int ntok, char **w, int ptr) {
    CMap m = {TYPE_VOID, TYPE_VOID, 0};
    int is_unsigned = 0, is_signed = 0, longs = 0, shorts = 0, is_char = 0, is_int = 0;
    int is_void = 0, is_float = 0, is_double = 0, is_bool = 0, is_const = 0;
    const char *named = NULL;
    for (int i = 0; i < ntok; i++) {
        const char *s = w[i];
        if (!strcmp(s, "unsigned")) is_unsigned = 1;
        else if (!strcmp(s, "signed")) is_signed = 1;
        else if (!strcmp(s, "long")) longs++;
        else if (!strcmp(s, "short")) shorts = 1;
        else if (!strcmp(s, "char")) is_char = 1;
        else if (!strcmp(s, "int")) is_int = 1;
        else if (!strcmp(s, "void")) is_void = 1;
        else if (!strcmp(s, "float")) is_float = 1;
        else if (!strcmp(s, "double")) is_double = 1;
        else if (!strcmp(s, "_Bool") || !strcmp(s, "bool")) is_bool = 1;
        else if (!strcmp(s, "const")) is_const = 1;
        else if (!strcmp(s, "struct") || !strcmp(s, "union") || !strcmp(s, "enum")) return m;
        else named = s;
    }
    TypeKind base = TYPE_VOID;
    int known = 1;
    if (is_void) base = TYPE_VOID;
    else if (is_bool) base = TYPE_BOOL;
    else if (is_float) base = TYPE_FLOAT;
    else if (is_double) base = TYPE_DOUBLE;
    else if (is_char) base = is_unsigned ? TYPE_UINT8 : TYPE_INT8;
    else if (shorts) base = is_unsigned ? TYPE_UINT16 : TYPE_INT16;
    else if (longs) base = is_unsigned ? TYPE_UINT64 : TYPE_INT;
    else if (is_int) base = is_unsigned ? TYPE_UINT32 : TYPE_INT32;
    else if (is_unsigned) base = TYPE_UINT32;
    else if (is_signed) base = TYPE_INT32;
    else if (named) {
        /* stdint / sys tipleri; bilinmeyen adlar opak yapi isaretcisi olabilir */
        struct { const char *n; TypeKind k; } tab[] = {
            {"int8_t", TYPE_INT8}, {"uint8_t", TYPE_UINT8}, {"int16_t", TYPE_INT16},
            {"uint16_t", TYPE_UINT16}, {"int32_t", TYPE_INT32}, {"uint32_t", TYPE_UINT32},
            {"int64_t", TYPE_INT}, {"uint64_t", TYPE_UINT64}, {"size_t", TYPE_UINT64},
            {"uintptr_t", TYPE_UINT64}, {"ssize_t", TYPE_INT}, {"ptrdiff_t", TYPE_INT},
            {"intptr_t", TYPE_INT}, {"time_t", TYPE_INT}, {"off_t", TYPE_INT},
            {NULL, TYPE_VOID}
        };
        known = 0;
        for (int i = 0; tab[i].n; i++)
            if (!strcmp(named, tab[i].n)) { base = tab[i].k; known = 1; break; }
        if (!known) {
            if (ptr == 1) { m.t = TYPE_PTR; m.elem = TYPE_BYTE; m.ok = 1; } /* opak: FILE*, sqlite3* ... */
            return m;
        }
    } else {
        known = 0;
    }
    (void)is_const; (void)is_int;
    if (!known) return m;
    if (ptr == 0) {
        m.t = base; m.ok = (base != TYPE_VOID) || is_void;
        return m;
    }
    if (ptr == 1) {
        if (is_char && !is_unsigned) { m.t = TYPE_STRING; m.ok = 1; return m; }   /* char* == Rapid string */
        if (is_void) { m.t = TYPE_PTR; m.elem = TYPE_BYTE; m.ok = 1; return m; }  /* void* */
        m.t = TYPE_PTR; m.elem = base == TYPE_VOID ? TYPE_BYTE : base; m.ok = 1;
        return m;
    }
    return m; /* T** ve daha derin: desteklenmiyor */
}

static int is_rapid_reserved(const char *s) {
    static const char *words[] = {
        "fn", "efn", "var", "const", "return", "void", "null", "sizeof", "int", "bool", "string",
        "byte", "char", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64",
        "float", "double", "struct", "enum", "list", "if", "else", "while", "do", "for", "in",
        "break", "continue", "switch", "case", "default", "io", "use", "as", "private", "extern",
        "link", "header", "try", "catch", "fail", "error", "true", "false", NULL
    };
    /* yerlesik fonksiyonlar: bunlarla ayni adli C prototipi atlanir */
    static const char *builtins[] = {
        "free", "alloc", "push", "len", "toInt", "toFloat", "toDouble", "errname", NULL
    };
    for (int i = 0; words[i]; i++) if (!strcmp(s, words[i])) return 1;
    for (int i = 0; builtins[i]; i++) if (!strcmp(s, builtins[i])) return 1;
    return 0;
}

/* Bir bildirim (toklar [a,b)) bir fonksiyon prototipiyse Function uretir. */
static Function *parse_prototype(CToks *t, int a, int b) {
    int p = -1;
    for (int i = a; i < b; i++)
        if (!strcmp(t->v[i].text, "(") && t->v[i].kind == 'p') { p = i; break; }
    if (p <= a || t->v[p - 1].kind != 'i') return NULL;
    char name[64];
    snprintf(name, sizeof(name), "%s", t->v[p - 1].text);
    if (is_rapid_reserved(name)) return NULL;
    /* parametre listesinin kapanisi */
    int q = -1, depth = 0;
    for (int i = p; i < b; i++) {
        if (!strcmp(t->v[i].text, "(")) depth++;
        else if (!strcmp(t->v[i].text, ")")) { depth--; if (depth == 0) { q = i; break; } }
    }
    if (q < 0) return NULL;
    /* donus tipi: [a, p-1) */
    char *rw[32]; int rn = 0;
    for (int i = a; i < p - 1 && rn < 32; i++) {
        if (t->v[i].kind == 'i') rw[rn++] = t->v[i].text;
        else if (!strcmp(t->v[i].text, "*")) rw[rn++] = "*";
    }
    int rptr = 0, rbase_n = 0; char *rbase[32];
    for (int i = 0; i < rn; i++) { if (!strcmp(rw[i], "*")) rptr++; else rbase[rbase_n++] = rw[i]; }
    CMap rm = map_ctype(rbase_n, rbase, rptr);
    if (!rm.ok) return NULL;
    /* parametreler */
    Param *head = NULL, *tail = NULL;
    int variadic = 0, pi = 0;
    int start = p + 1;
    for (int i = p + 1; i <= q; i++) {
        int at_end = (i == q), at_comma = !at_end && !strcmp(t->v[i].text, ",") && t->v[i].kind == 'p';
        if (!at_end && !at_comma) {
            if (!strcmp(t->v[i].text, "(")) return NULL;   /* fonksiyon isaretcisi parametresi: desteklenmiyor */
            continue;
        }
        int lo = start, hi = i;
        start = i + 1;
        if (hi <= lo) continue;
        if (hi - lo == 1 && !strcmp(t->v[lo].text, "void")) continue;      /* (void) */
        if (hi - lo == 1 && !strcmp(t->v[lo].text, "...")) { variadic = 1; continue; }
        if (!strcmp(t->v[lo].text, "...") ) { variadic = 1; continue; }
        /* ad: son belirtec, tip kelimesi degilse ve tek basina tip degilse */
        int tend = hi;
        if (hi - lo >= 2 && t->v[hi - 1].kind == 'i' && !is_type_word(t->v[hi - 1].text)) tend = hi - 1;
        char *pw[32]; int pn = 0, pptr = 0; char *pb[32]; int pbn = 0;
        for (int k = lo; k < tend && pn < 32; k++) {
            if (!strcmp(t->v[k].text, "*") && t->v[k].kind == 'p') { pptr++; continue; }
            if (!strcmp(t->v[k].text, "[") && t->v[k].kind == 'p') { pptr++; while (k < tend && strcmp(t->v[k].text, "]")) k++; continue; }
            if (t->v[k].kind == 'i') pb[pbn++] = t->v[k].text;
        }
        (void)pw; (void)pn;
        if (pptr > 1) return NULL;
        CMap pm = map_ctype(pbn, pb, pptr);
        if (!pm.ok || pm.t == TYPE_VOID) return NULL;
        char pname[16];
        snprintf(pname, sizeof(pname), "p%d", pi++);
        Param *pr = param_new(strdup(pname), pm.t, NULL);
        pr->elem_type = pm.elem;
        pr->elem_elem_type = TYPE_VOID;
        pr->struct_name = NULL;
        if (tail) tail->next = pr; else head = pr;
        tail = pr;
    }
    Function *f = function_new_extern(strdup(name), rm.t, head, variadic);
    f->ret_elem_type = rm.elem;
    f->ret_elem_elem_type = TYPE_VOID;
    f->ret_struct_name = NULL;
    return f;
}

/* Header'i okur; bulunan prototipleri Function listesi olarak dondurur. */
static Function *cheader_parse_text(const char *src, const char *path) {
    CToks t = ct_tokenize(src);
    t = ct_strip(t);
    Function *head = NULL, *tail = NULL;
    int depth = 0, start = 0;
    for (int i = 0; i <= t.n; i++) {
        int end_stmt = 0;
        if (i < t.n && t.v[i].kind == 'p') {
            if (!strcmp(t.v[i].text, "{")) depth++;
            else if (!strcmp(t.v[i].text, "}")) {
                depth--;
                if (depth == 0) { start = i + 1; }  /* govde/yapi bitti: bildirimi at */
            }
            else if (!strcmp(t.v[i].text, ";") && depth == 0) end_stmt = 1;
        }
        if (i == t.n) end_stmt = 1;
        if (!end_stmt) continue;
        if (start < i && !(i - start >= 1 && !strcmp(t.v[start].text, "typedef"))) {
            int has_assign = 0;
            for (int k = start; k < i; k++) if (!strcmp(t.v[k].text, "=")) has_assign = 1;
            if (!has_assign) {
                Function *f = parse_prototype(&t, start, i);
                if (f) {
                    if (tail) tail->next = f; else head = f;
                    tail = f;
                } else {
                    /* prototip benzeri bildirim atlandiysa uyar */
                    int has_paren = 0;
                    for (int k = start; k < i; k++) if (!strcmp(t.v[k].text, "(")) { has_paren = 1; break; }
                    if (has_paren) {
                        int ln = (start < t.n) ? t.v[start].line : 0;
                        fprintf(stderr, "warning: skipped prototype at %s:%d\n",
                                path ? path : "<header>", ln);
                    }
                }
            }
        }
        start = i + 1;
    }
    free(t.v);
    return head;
}

/* `header "x.h";` icin: yolu, kaynak dosyasinin dizinine gore cozer. */
Function *cheader_load(const char *path, const char *source_file, char *err, size_t errsz) {
    char full[4096];
    if (path[0] == '/' || !source_file) {
        snprintf(full, sizeof(full), "%s", path);
    } else {
        const char *slash = strrchr(source_file, '/');
        if (slash) snprintf(full, sizeof(full), "%.*s/%s", (int)(slash - source_file), source_file, path);
        else snprintf(full, sizeof(full), "%s", path);
    }
    FILE *f = fopen(full, "rb");
    /* Bulunamazsa standart include dizinlerine de bak (sistem header'lari icin). */
    if (!f && path[0] != '/') {
        static const char *sysdirs[] = { "/usr/include/", "/usr/local/include/", NULL };
        for (int d = 0; !f && sysdirs[d]; d++) {
            snprintf(full, sizeof(full), "%s%s", sysdirs[d], path);
            f = fopen(full, "rb");
        }
    }
    if (!f) {
        snprintf(err, errsz, "header dosyasi bulunamadi: %s", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1);
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = 0;
    fclose(f);
    Function *list = cheader_parse_text(buf, full);
    free(buf);
    return list;
}

/* Iki Function listesini birlestirir (header'in ciktisi + geri kalan program). */
Function *cheader_append(Function *a, Function *b) {
    if (!a) return b;
    Function *t = a;
    while (t->next) t = t->next;
    t->next = b;
    return a;
}
