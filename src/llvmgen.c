/* llvmgen.c - Direct LLVM IR emitter for rapidc --llvm.
   Receives structured codegen operations from codegen_llvm.c and builds
   LLVM IR directly. Emission helpers are adapted from the earlier backend;
   no QBE IL program is generated or parsed here. */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include "rc_types.h"
#include <sys/types.h>

/* ------------------------------------------------------------------ */
/* small dynamic string buffer                                        */
/* ------------------------------------------------------------------ */
typedef struct { char *buf; size_t len, cap; } SB;

static void sb_need(SB *s, size_t extra) {
    if (s->len + extra + 1 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 1024;
        while (nc < s->len + extra + 1) nc *= 2;
        s->buf = realloc(s->buf, nc);
        if (!s->buf) { perror("llvmgen"); exit(1); }
        s->cap = nc;
    }
}
static void sb_puts(SB *s, const char *t) {
    size_t n = strlen(t);
    sb_need(s, n);
    memcpy(s->buf + s->len, t, n);
    s->len += n;
    s->buf[s->len] = 0;
}
static void sb_printf(SB *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[1024];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) { sb_puts(s, tmp); return; }
    char *big = malloc((size_t)n + 1);
    if (!big) { perror("llvmgen"); exit(1); }
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_puts(s, big);
    free(big);
}

/* ------------------------------------------------------------------ */
/* name sets / external declarations                                  */
/* ------------------------------------------------------------------ */
typedef struct { char **v; int n, cap; } NameSet;
static int ns_has(NameSet *s, const char *name) {
    for (int i = 0; i < s->n; i++) if (strcmp(s->v[i], name) == 0) return 1;
    return 0;
}
static void ns_add(NameSet *s, const char *name) {
    if (ns_has(s, name)) return;
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 32; s->v = realloc(s->v, (size_t)s->cap * sizeof(char *)); }
    s->v[s->n++] = strdup(name);
}

typedef struct {
    char name[128];
    char retcls;         /* 0 = void, else l/w/s/d */
    char argcls[24];
    int nargs;
    int variadic;
} ExtFn;

/* Function signature parsed from the runtime LLVM IR (define/declare).
   retty/paramty are LLVM type strings: void, ptr, i64, i32, double, ... */
typedef struct {
    char name[160];
    char retty[16];
    char paramty[24][16];
    int nparams;
    int variadic;
    int defined;   /* defined in the runtime IR */
    int used;      /* referenced by the program IR */
} SigFn;

/* Pointer-type inference over QBE IL ('l' temporaries): union-find nodes. */
typedef struct { int parent; int ptr; } INode;
typedef struct {
    char name[128];
    char cls;
    int node;      /* -1 for non-'l' variables */
} IVar;
typedef struct {
    char name[256];
    char retcls;
    int nparams;
    char pcls[24];
    char pnames[24][128];
    int start, end;   /* body line range */
    int ret_node;
    IVar *vars;
    int nvars, cvars;
} GFunc;

typedef struct {
    char name[256];
    char retcls;
    int nparams;
    char pcls[24];
    int retptr;
    char paramptr[24];
} FnPtrInfo;
static FnPtrInfo *g_fpi = NULL;
static int g_nfpi = 0, g_cfpi = 0;
static FnPtrInfo *fpi_find(const char *name) {
    for (int i = 0; i < g_nfpi; i++)
        if (strcmp(g_fpi[i].name, name) == 0) return &g_fpi[i];
    return NULL;
}

typedef struct {
    NameSet defined_funcs;
    NameSet data_names;
    NameSet ext_globals;
    NameSet rt_def_funcs;
    NameSet rt_def_globals;
    NameSet prog_syms;
    ExtFn *ext_fns;
    int next_fns, cext_fns;
    SigFn *sigs;
    int nsigs, csigs;
    int have_rt;
    GFunc *funcs;
    int nfuncs, cfuncs;
    INode *nodes;
    int nnodes, cnodes;
} Ctx;

static ExtFn *ext_fn_find(Ctx *c, const char *name) {
    for (int i = 0; i < c->next_fns; i++)
        if (strcmp(c->ext_fns[i].name, name) == 0) return &c->ext_fns[i];
    return NULL;
}
static ExtFn *ext_fn_get(Ctx *c, const char *name) {
    ExtFn *f = ext_fn_find(c, name);
    if (f) return f;
    if (c->next_fns == c->cext_fns) {
        c->cext_fns = c->cext_fns ? c->cext_fns * 2 : 16;
        c->ext_fns = realloc(c->ext_fns, (size_t)c->cext_fns * sizeof(ExtFn));
    }
    f = &c->ext_fns[c->next_fns++];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", name);
    return f;
}

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */
static const char *llty(char c) {
    switch (c) {
        case 'l': return "i64";
        case 'w': return "i32";
        case 's': return "float";
        case 'd': return "double";
        case 'A': return "<8 x float>";
        case 'B': return "<4 x double>";
        case 'G': return "<8 x double>";
        case 'H': return "<8 x i64>";
        case 'C': return "<8 x i32>";
        case 'D': return "<4 x i64>";
        case 'E': return "<8 x i32>";
        case 'F': return "<32 x i8>";
    }
    return "i64";
}
static int align_of(char c) { return c == 's' ? 4 : ((c >= 'A' && c <= 'H') ? (c <= 'F' ? 32 : 64) : 8); }

static char *trim_inplace(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    return s;
}

static int sym_is_simple(const char *s) {
    if (!s || !*s) return 0;
    if (isdigit((unsigned char)s[0])) return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '.' || c == '$')) return 0;
    }
    return 1;
}

/* prints an LLVM global symbol reference (with @) into buf */
static void sym_ref(char *buf, size_t n, const char *name) {
    if (sym_is_simple(name)) snprintf(buf, n, "@%s", name);
    else {
        char esc[256];
        size_t j = 0;
        for (const char *p = name; *p && j + 2 < sizeof(esc); p++) {
            if (*p == '"' || *p == '\\') esc[j++] = '\\';
            esc[j++] = *p;
        }
        esc[j] = 0;
        snprintf(buf, n, "@\"%s\"", esc);
    }
}

/* Floating point literal -> LLVM exact hex constant (required by LLVM IR). */
static void fp_const(char cls, double d, char *out, size_t n) {
    if (cls == 's') {
        float f = (float)d;
        double dd = (double)f;
        uint64_t u;
        memcpy(&u, &dd, sizeof(u));
        snprintf(out, n, "0x%016llX", (unsigned long long)u);
    } else {
        uint64_t u;
        memcpy(&u, &d, sizeof(u));
        snprintf(out, n, "0x%016llX", (unsigned long long)u);
    }
}

/* ------------------------------------------------------------------ */
/* per-function state                                                 */
/* ------------------------------------------------------------------ */
typedef struct { char name[128]; char cls; rc_i64 alloc; int isptr; } Var;
typedef struct {
    char dest[128];
    char cls;
    int n;
    char from[24][64];
    char val[24][160];
} Phi;
typedef struct {
    char label[64];
    Phi *phis;
    int nphis, cap;
} Block;

typedef struct {
    Ctx *ctx;
    char fname[256];
    char retcls;
    Var *vars;
    int nvars, cvar;
    int tmpn;
    Block *blocks;
    int nblocks, cblock;
    int edge_n;
    char **lines;
    int lineoff; /* index of first body line in lines[] */
} Fn;

static Var *var_find(Fn *fn, const char *name) {
    for (int i = 0; i < fn->nvars; i++)
        if (strcmp(fn->vars[i].name, name) == 0) return &fn->vars[i];
    return NULL;
}
static Var *var_get(Fn *fn, const char *name, char cls) {
    Var *v = var_find(fn, name);
    if (v) return v;
    if (fn->nvars == fn->cvar) {
        fn->cvar = fn->cvar ? fn->cvar * 2 : 32;
        fn->vars = realloc(fn->vars, (size_t)fn->cvar * sizeof(Var));
    }
    v = &fn->vars[fn->nvars++];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->cls = cls;
    return v;
}
static Block *block_find(Fn *fn, const char *label) {
    for (int i = 0; i < fn->nblocks; i++)
        if (strcmp(fn->blocks[i].label, label) == 0) return &fn->blocks[i];
    return NULL;
}
static __attribute__((unused)) Block *block_get(Fn *fn, const char *label) {
    Block *b = block_find(fn, label);
    if (b) return b;
    if (fn->nblocks == fn->cblock) {
        fn->cblock = fn->cblock ? fn->cblock * 2 : 16;
        fn->blocks = realloc(fn->blocks, (size_t)fn->cblock * sizeof(Block));
    }
    b = &fn->blocks[fn->nblocks++];
    memset(b, 0, sizeof(*b));
    snprintf(b->label, sizeof(b->label), "%s", label);
    return b;
}
static __attribute__((unused)) Phi *block_add_phi(Block *b) {
    if (b->nphis == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 4;
        b->phis = realloc(b->phis, (size_t)b->cap * sizeof(Phi));
    }
    Phi *p = &b->phis[b->nphis++];
    memset(p, 0, sizeof(*p));
    return p;
}

/* Is this a bare floating literal (d_... / s_...)? */
static int is_fp_literal(const char *t) {
    return (t[0] == 'd' || t[0] == 's') && t[1] == '_';
}

static void strip_percent(const char *op, char *out, size_t n) {
    snprintf(out, n, "%s", op[0] == '%' ? op + 1 : op);
}

/* Forward declarations for emitters that need operand loads. */
static void ensure_global_ref(Fn *fn, const char *name);
static void load_op_int(SB *out, Fn *fn, char cls, const char *op, char *res, size_t rsz);
static void load_op_fp(SB *out, Fn *fn, char cls, const char *op, char *res, size_t rsz);
static void load_l_ptr(SB *out, Fn *fn, const char *op, char *res, size_t rsz);
static char **read_lines(const char *path, int *count);

static SigFn *sig_find(Ctx *c, const char *name) {
    for (int i = 0; i < c->nsigs; i++)
        if (strcmp(c->sigs[i].name, name) == 0) return &c->sigs[i];
    return NULL;
}
static SigFn *sig_get(Ctx *c, const char *name) {
    SigFn *s = sig_find(c, name);
    if (s) return s;
    if (c->nsigs == c->csigs) {
        c->csigs = c->csigs ? c->csigs * 2 : 32;
        c->sigs = realloc(c->sigs, (size_t)c->csigs * sizeof(SigFn));
    }
    s = &c->sigs[c->nsigs++];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    return s;
}

static void ensure_global_ref(Fn *fn, const char *name) {
    Ctx *c = fn->ctx;
    if (ns_has(&c->defined_funcs, name)) return;
    if (ns_has(&c->data_names, name)) return;
    if (ns_has(&c->rt_def_globals, name)) return; /* defined in merged runtime IR */
    ns_add(&c->ext_globals, name);
}

/* loads operand `op` as integer class cls (l or w); writes LLVM SSA name */
static void load_op_int(SB *out, Fn *fn, char cls, const char *op, char *res, size_t rsz) {
    char t[256];
    snprintf(t, sizeof(t), "%s", op);
    size_t n = strlen(t);
    while (n > 0 && isspace((unsigned char)t[n - 1])) t[--n] = 0;
    if (t[0] == '%') {
        char name[128];
        strip_percent(t, name, sizeof(name));
        Var *v = var_find(fn, name);
        char vc = v ? v->cls : cls;
        if (v && v->alloc) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = ptrtoint ptr %%A_%s to i64\n", u, name);
            if (cls == 'w') {
                int u2 = fn->tmpn++;
                sb_printf(out, "  %%u%d = trunc i64 %%u%d to i32\n", u2, u);
                snprintf(res, rsz, "%%u%d", u2);
            } else snprintf(res, rsz, "%%u%d", u);
            return;
        }
        if (v && v->isptr) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = load ptr, ptr %%A_%s, align 8\n", u, name);
            int u2 = fn->tmpn++;
            sb_printf(out, "  %%u%d = ptrtoint ptr %%u%d to i64\n", u2, u);
            if (cls == 'w') {
                int u3 = fn->tmpn++;
                sb_printf(out, "  %%u%d = trunc i64 %%u%d to i32\n", u3, u2);
                snprintf(res, rsz, "%%u%d", u3);
            } else snprintf(res, rsz, "%%u%d", u2);
            return;
        }
        if (vc == 's' || vc == 'd') {
            /* integer read of a float slot never happens in Rapid IL; but
               keep the IR well-typed if it ever does: load the float and
               bitcast to the integer class. */
            int u = fn->tmpn++;
            if (vc == 's') {
                sb_printf(out, "  %%u%d = load float, ptr %%A_%s, align 4\n", u, name);
                int u2 = fn->tmpn++;
                sb_printf(out, "  %%u%d = bitcast float %%u%d to i32\n", u2, u);
                if (cls == 'l') {
                    int u3 = fn->tmpn++;
                    sb_printf(out, "  %%u%d = zext i32 %%u%d to i64\n", u3, u2);
                    snprintf(res, rsz, "%%u%d", u3);
                } else snprintf(res, rsz, "%%u%d", u2);
            } else {
                sb_printf(out, "  %%u%d = load double, ptr %%A_%s, align 8\n", u, name);
                int u2 = fn->tmpn++;
                sb_printf(out, "  %%u%d = bitcast double %%u%d to i64\n", u2, u);
                if (cls == 'w') {
                    int u3 = fn->tmpn++;
                    sb_printf(out, "  %%u%d = trunc i64 %%u%d to i32\n", u3, u2);
                    snprintf(res, rsz, "%%u%d", u3);
                } else snprintf(res, rsz, "%%u%d", u2);
            }
            return;
        }
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = load %s, ptr %%A_%s, align %d\n", u, llty(vc), name, align_of(vc));
        if (vc == cls) {
            snprintf(res, rsz, "%%u%d", u);
        } else if (vc == 'w' && cls == 'l') {
            int u2 = fn->tmpn++;
            sb_printf(out, "  %%u%d = sext i32 %%u%d to i64\n", u2, u);
            snprintf(res, rsz, "%%u%d", u2);
        } else if (vc == 'l' && cls == 'w') {
            int u2 = fn->tmpn++;
            sb_printf(out, "  %%u%d = trunc i64 %%u%d to i32\n", u2, u);
            snprintf(res, rsz, "%%u%d", u2);
        } else {
            snprintf(res, rsz, "%%u%d", u);
        }
        return;
    }
    if (t[0] == '$') {
        ensure_global_ref(fn, t + 1);
        char sref[300];
        sym_ref(sref, sizeof(sref), t + 1);
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = ptrtoint ptr %s to i64\n", u, sref);
        if (cls == 'w') {
            int u2 = fn->tmpn++;
            sb_printf(out, "  %%u%d = trunc i64 %%u%d to i32\n", u2, u);
            snprintf(res, rsz, "%%u%d", u2);
        } else snprintf(res, rsz, "%%u%d", u);
        return;
    }
    if (is_fp_literal(t)) {
        /* unexpected in integer context; convert numerically */
        double d = strtod(t + 2, NULL);
        if (cls == 'w') snprintf(res, rsz, "%d", (int)d);
        else snprintf(res, rsz, "%lld", (long long)d);
        return;
    }
    /* integer literal */
    if (cls == 'w') {
        long long v = strtoll(t, NULL, 10);
        snprintf(res, rsz, "%d", (int)v);
    } else {
        snprintf(res, rsz, "%s", t);
    }
}

/* loads operand `op` as an LLVM pointer value (used for addresses, pointer
   arguments and pointer-typed slots).  Integer slots / constants / symbols
   are converted with inttoptr; symbols are used directly as @sym. */
static void load_l_ptr(SB *out, Fn *fn, const char *op, char *res, size_t rsz) {
    char t[256];
    snprintf(t, sizeof(t), "%s", op);
    char *s = trim_inplace(t);
    if (s[0] == '%') {
        char name[128];
        strip_percent(s, name, sizeof(name));
        Var *v = var_find(fn, name);
        if (v && v->alloc) {
            snprintf(res, rsz, "%%A_%s", name);
            return;
        }
        if (v && v->isptr) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = load ptr, ptr %%A_%s, align 8\n", u, name);
            snprintf(res, rsz, "%%u%d", u);
            return;
        }
        char iv[64];
        load_op_int(out, fn, 'l', s, iv, sizeof(iv));
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = inttoptr i64 %s to ptr\n", u, iv);
        snprintf(res, rsz, "%%u%d", u);
        return;
    }
    if (s[0] == '$') {
        ensure_global_ref(fn, s + 1);
        sym_ref(res, rsz, s + 1);
        return;
    }
    /* literal */
    if (strtoll(s, NULL, 10) == 0) {
        snprintf(res, rsz, "null");
    } else {
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = inttoptr i64 %s to ptr\n", u, s);
        snprintf(res, rsz, "%%u%d", u);
    }
}

/* loads operand `op` as float class cls (s or d) */
static void load_op_fp(SB *out, Fn *fn, char cls, const char *op, char *res, size_t rsz) {
    char t[256];
    snprintf(t, sizeof(t), "%s", op);
    size_t n = strlen(t);
    while (n > 0 && isspace((unsigned char)t[n - 1])) t[--n] = 0;
    if (t[0] == '%') {
        char name[128];
        strip_percent(t, name, sizeof(name));
        Var *v = var_find(fn, name);
        char vc = v ? v->cls : cls;
        if (vc == 's' || vc == 'd') {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = load %s, ptr %%A_%s, align %d\n", u, llty(vc), name, align_of(vc));
            if (vc == cls) snprintf(res, rsz, "%%u%d", u);
            else if (vc == 's' && cls == 'd') {
                int u2 = fn->tmpn++;
                sb_printf(out, "  %%u%d = fpext float %%u%d to double\n", u2, u);
                snprintf(res, rsz, "%%u%d", u2);
            } else {
                int u2 = fn->tmpn++;
                sb_printf(out, "  %%u%d = fptrunc double %%u%d to float\n", u2, u);
                snprintf(res, rsz, "%%u%d", u2);
            }
            return;
        }
        /* integer value used in fp context */
        char iv[64];
        load_op_int(out, fn, 'l', t, iv, sizeof(iv));
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = sitofp i64 %s to %s\n", u, iv, llty(cls));
        snprintf(res, rsz, "%%u%d", u);
        return;
    }
    const char *num = is_fp_literal(t) ? t + 2 : t;
    double d = strtod(num, NULL);
    char hx[32];
    fp_const(cls, d, hx, sizeof(hx));
    snprintf(res, rsz, "%s", hx);
}

/* Determine the QBE class of an operand for branch conditions. */
static char operand_int_cls(Fn *fn, const char *op) {
    if (op[0] == '%') {
        char name[128];
        strip_percent(op, name, sizeof(name));
        Var *v = var_find(fn, name);
        if (v) return v->cls;
        return 'l';
    }
    if (op[0] == '$') return 'l';
    if (is_fp_literal(op)) return op[0];
    /* integer literal: use l when it does not fit a word */
    long long v = strtoll(op, NULL, 10);
    if (v > 2147483647LL || v < -2147483648LL) return 'l';
    return 'w';
}

/* ------------------------------------------------------------------ */
/* parsing function header / body prepass                             */
/* ------------------------------------------------------------------ */
/* header: [export ]function [cls ]$name(params) { */
static int llvm_type_token(const char *frag, char *out, size_t osz) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", frag);
    char *save = NULL;
    for (char *tok = strtok_r(buf, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
        if (strcmp(tok, "ptr") == 0 || strcmp(tok, "void") == 0 ||
            strcmp(tok, "double") == 0 || strcmp(tok, "float") == 0 ||
            strcmp(tok, "half") == 0 || strcmp(tok, "x86_fp80") == 0 ||
            (tok[0] == 'i' && isdigit((unsigned char)tok[1]))) {
            snprintf(out, osz, "%s", tok);
            return 1;
        }
    }
    return 0;
}

/* parse one `define`/`declare` line of the runtime IR into SigFn */
static void parse_fn_sig_line(Ctx *ctx, const char *L, int defined) {
    const char *rest = L;
    if (strncmp(rest, "define", 6) == 0 || strncmp(rest, "declare", 7) == 0) {
        const char *sp = strchr(rest, ' ');
        if (!sp) return;
        rest = sp + 1;
    } else return;
    const char *at = strchr(rest, '@');
    if (!at) return;
    char name[160]; int j = 0; const char *p = at + 1;
    while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '$') && j < 159) name[j++] = *p++;
    name[j] = 0;
    if (!*name) return;
    char frag[256];
    size_t rl = (size_t)(at - rest);
    if (rl >= sizeof(frag)) rl = sizeof(frag) - 1;
    memcpy(frag, rest, rl); frag[rl] = 0;
    char rty[16];
    if (!llvm_type_token(frag, rty, sizeof(rty))) snprintf(rty, sizeof(rty), "i64");
    SigFn *s = sig_get(ctx, name);
    snprintf(s->retty, sizeof(s->retty), "%s", rty);
    s->nparams = 0; s->variadic = 0;
    const char *lp = strchr(p, '(');
    if (lp) {
        const char *q = lp + 1; int depth = 0;
        const char *start = q; int pt = 0;
        while (*q) {
            if (*q == '(') depth++;
            else if (*q == ')' && depth > 0) depth--;
            else if ((*q == ',' && depth == 0) || *q == ')' ) {
                char part[256];
                size_t pl = (size_t)(q - start);
                if (pl >= sizeof(part)) pl = sizeof(part) - 1;
                memcpy(part, start, pl); part[pl] = 0;
                char *ptrim = trim_inplace(part);
                if (strncmp(ptrim, "...", 3) == 0) s->variadic = 1;
                else if (*ptrim && pt < 24) {
                    char ty[16];
                    if (!llvm_type_token(ptrim, ty, sizeof(ty))) snprintf(ty, sizeof(ty), "i64");
                    snprintf(s->paramty[pt], sizeof(s->paramty[pt]), "%s", ty);
                    pt++;
                }
                if (*q == ')' ) break;
                start = q + 1;
            }
            q++;
        }
        s->nparams = pt;
    }
    if (defined) {
        s->defined = 1;
        ns_add(&ctx->rt_def_funcs, name);
    }
}

static void parse_runtime_ir(Ctx *ctx, const char *path) {
    int nlines = 0;
    char **lines = read_lines(path, &nlines);
    if (!lines) return;
    for (int i = 0; i < nlines; i++) {
        char *raw = strdup(lines[i]);
        char *L = trim_inplace(raw);
        if (strncmp(L, "define ", 7) == 0) {
            parse_fn_sig_line(ctx, L, 1);
        } else if (strncmp(L, "declare ", 8) == 0) {
            parse_fn_sig_line(ctx, L, 0);
        } else if (L[0] == '@') {
            char nm[160]; int j = 0; const char *p = L + 1;
            while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '$') && j < 159) nm[j++] = *p++;
            nm[j] = 0;
            if (*nm && strstr(L, " = ") && !strstr(L, " external ") &&
                !strstr(L, " extern_weak ") && !strstr(L, " available_externally "))
                ns_add(&ctx->rt_def_globals, nm);
        }
        free(raw);
    }
    for (int i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
    ctx->have_rt = 1;
}


/* internal function ABIs use i64/float/double */
static int func_param_isptr(Ctx *c, const char *f, int i) {
    (void)c;
    FnPtrInfo *fi = fpi_find(f);
    return fi && i >= 0 && i < fi->nparams && fi->paramptr[i];
}
static int func_ret_ptr(Ctx *c, const char *f) {
    (void)c;
    FnPtrInfo *fi = fpi_find(f);
    return fi ? fi->retptr : 0;
}
static GFunc *gfunc_find(Ctx *c, const char *name){(void)c;(void)name;return NULL;}

static void emit_store_slot(SB *out, Fn *fn, const char *dest, char cls,
                            const char *val, const char *valty) {
    Var *v = var_find(fn, dest);
    char v2[256];
    snprintf(v2, sizeof(v2), "%s", val);
    const char *vt = valty;
    if (cls == 'l') {
        int wantptr = v && v->isptr;
        if (wantptr && strcmp(vt, "ptr") != 0) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = inttoptr i64 %s to ptr\n", u, v2);
            snprintf(v2, sizeof(v2), "%%u%d", u);
            vt = "ptr";
        } else if (!wantptr && strcmp(vt, "ptr") == 0) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = ptrtoint ptr %s to i64\n", u, v2);
            snprintf(v2, sizeof(v2), "%%u%d", u);
            vt = "i64";
        }
        sb_printf(out, "  store %s %s, ptr %%A_%s, align 8\n", vt, v2, dest);
        return;
    }
    sb_printf(out, "  store %s %s, ptr %%A_%s, align %d\n", vt, v2, dest, align_of(cls));
}
static void emit_store_dest(SB *out, Fn *fn, const char *dest, char cls, const char *val) {
    emit_store_slot(out, fn, dest, cls, val, llty(cls));
}

/* Emits `%dest =cls op a, b` style arithmetic / comparisons / casts.
   Returns 1 if handled. */
static int emit_assign_op(SB *out, Fn *fn, const char *dest, char cls, const char *rest) {
    /* split first token (mnemonic) and operand list */
    char mnem[32];
    const char *p = rest;
    int mi = 0;
    while (*p && !isspace((unsigned char)*p) && mi < 31) mnem[mi++] = *p++;
    mnem[mi] = 0;
    while (*p == ' ' || *p == '\t') p++;

    /* ---- phi handled elsewhere ---- */
    if (strcmp(mnem, "phi") == 0) return 1;

    /* ---- copy ---- */
    if (strcmp(mnem, "copy") == 0) {
        char op[256];
        snprintf(op, sizeof(op), "%s", p);
        char *t = trim_inplace(op);
        char val[256];
        if (cls == 's' || cls == 'd') {
            load_op_fp(out, fn, cls, t, val, sizeof(val));
            emit_store_dest(out, fn, dest, cls, val);
        } else if (cls == 'l') {
            Var *dv = var_find(fn, dest);
            if (dv && dv->isptr) {
                load_l_ptr(out, fn, t, val, sizeof(val));
                emit_store_slot(out, fn, dest, cls, val, "ptr");
            } else {
                load_op_int(out, fn, cls, t, val, sizeof(val));
                emit_store_dest(out, fn, dest, cls, val);
            }
        } else {
            load_op_int(out, fn, cls, t, val, sizeof(val));
            emit_store_dest(out, fn, dest, cls, val);
        }
        return 1;
    }

    /* ---- calls ---- */
    if (strcmp(mnem, "call") == 0) {
        /* p points at callee or args; handled by caller? not here */
        return 0;
    }

    /* ---- comparisons: c<kind><suffix> ---- */
    if (mnem[0] == 'c' && strlen(mnem) >= 3) {
        size_t len = strlen(mnem);
        char suf = mnem[len - 1];
        if (suf == 'w' || suf == 'l' || suf == 's' || suf == 'd') {
            char base[32];
            snprintf(base, sizeof(base), "%.*s", (int)(len - 2), mnem + 1);
            /* split operands */
            char a[256], b[256];
            const char *comma = strchr(p, ',');
            if (!comma) return 0;
            size_t al = (size_t)(comma - p);
            if (al > 255) al = 255;
            memcpy(a, p, al); a[al] = 0;
            snprintf(b, sizeof(b), "%s", comma + 1);
            char *ta = trim_inplace(a), *tb = trim_inplace(b);
            int u = fn->tmpn++;
            if (suf == 'w' || suf == 'l') {
                char va[256], vb[256];
                load_op_int(out, fn, suf, ta, va, sizeof(va));
                load_op_int(out, fn, suf, tb, vb, sizeof(vb));
                const char *kind = NULL;
                if (strcmp(base, "eq") == 0) kind = "eq";
                else if (strcmp(base, "ne") == 0) kind = "ne";
                else if (strcmp(base, "slt") == 0) kind = "slt";
                else if (strcmp(base, "sle") == 0) kind = "sle";
                else if (strcmp(base, "sgt") == 0) kind = "sgt";
                else if (strcmp(base, "sge") == 0) kind = "sge";
                else if (strcmp(base, "ult") == 0) kind = "ult";
                else if (strcmp(base, "ule") == 0) kind = "ule";
                else if (strcmp(base, "ugt") == 0) kind = "ugt";
                else if (strcmp(base, "uge") == 0) kind = "uge";
                if (!kind) return 0;
                sb_printf(out, "  %%u%d = icmp %s %s %s, %s\n", u, kind, llty(suf), va, vb);
            } else {
                char va[256], vb[256];
                load_op_fp(out, fn, suf, ta, va, sizeof(va));
                load_op_fp(out, fn, suf, tb, vb, sizeof(vb));
                const char *kind = NULL;
                if (strcmp(base, "eq") == 0) kind = "oeq";
                else if (strcmp(base, "ne") == 0) kind = "une";
                else if (strcmp(base, "lt") == 0) kind = "olt";
                else if (strcmp(base, "le") == 0) kind = "ole";
                else if (strcmp(base, "gt") == 0) kind = "ogt";
                else if (strcmp(base, "ge") == 0) kind = "oge";
                else if (strcmp(base, "o") == 0) kind = "ord";
                else if (strcmp(base, "uo") == 0) kind = "uno";
                if (!kind) return 0;
                sb_printf(out, "  %%u%d = fcmp %s %s %s, %s\n", u, kind, llty(suf), va, vb);
            }
            char res[64];
            char dcls = (cls == 's' || cls == 'd') ? 'w' : cls;
            if (dcls == 'w') sb_printf(out, "  %%u%d = zext i1 %%u%d to i32\n", fn->tmpn, u);
            else sb_printf(out, "  %%u%d = zext i1 %%u%d to i64\n", fn->tmpn, u);
            int u2 = fn->tmpn++;
            snprintf(res, sizeof(res), "%%u%d", u2);
            emit_store_dest(out, fn, dest, cls, res);
            return 1;
        }
    }

    /* ---- arithmetic / bitwise ---- */
    {
        const char *intop = NULL;
        const char *fpop = NULL;
        if (strcmp(mnem, "add") == 0) { intop = "add"; fpop = "fadd"; }
        else if (strcmp(mnem, "sub") == 0) { intop = "sub"; fpop = "fsub"; }
        else if (strcmp(mnem, "mul") == 0) { intop = "mul"; fpop = "fmul"; }
        else if (strcmp(mnem, "div") == 0) { intop = "sdiv"; fpop = "fdiv"; }
        else if (strcmp(mnem, "rem") == 0) { intop = "srem"; fpop = "frem"; }
        else if (strcmp(mnem, "udiv") == 0) { intop = "udiv"; }
        else if (strcmp(mnem, "urem") == 0) { intop = "urem"; }
        else if (strcmp(mnem, "and") == 0) { intop = "and"; }
        else if (strcmp(mnem, "or") == 0) { intop = "or"; }
        else if (strcmp(mnem, "xor") == 0) { intop = "xor"; }
        else if (strcmp(mnem, "sar") == 0) { intop = "ashr"; }
        else if (strcmp(mnem, "shr") == 0) { intop = "lshr"; }
        else if (strcmp(mnem, "shl") == 0) { intop = "shl"; }
        else if (strcmp(mnem, "neg") == 0) {
            char op[256];
            snprintf(op, sizeof(op), "%s", p);
            char *t = trim_inplace(op);
            char val[256], res[64];
            int u = fn->tmpn++;
            if (cls == 's' || cls == 'd') {
                load_op_fp(out, fn, cls, t, val, sizeof(val));
                sb_printf(out, "  %%u%d = fneg %s %s\n", u, llty(cls), val);
            } else {
                load_op_int(out, fn, cls, t, val, sizeof(val));
                sb_printf(out, "  %%u%d = sub %s 0, %s\n", u, llty(cls), val);
            }
            snprintf(res, sizeof(res), "%%u%d", u);
            emit_store_dest(out, fn, dest, cls, res);
            return 1;
        }
        if (intop || fpop) {
            char a[256], b[256];
            const char *comma = strchr(p, ',');
            if (!comma) return 0;
            size_t al = (size_t)(comma - p);
            if (al > 255) al = 255;
            memcpy(a, p, al); a[al] = 0;
            snprintf(b, sizeof(b), "%s", comma + 1);
            char *ta = trim_inplace(a), *tb = trim_inplace(b);
            char va[256], vb[256], res[64];
            int u = fn->tmpn++;
            if (cls == 's' || cls == 'd') {
                if (!fpop) return 0;
                load_op_fp(out, fn, cls, ta, va, sizeof(va));
                load_op_fp(out, fn, cls, tb, vb, sizeof(vb));
                sb_printf(out, "  %%u%d = %s %s %s, %s\n", u, fpop, llty(cls), va, vb);
                snprintf(res, sizeof(res), "%%u%d", u);
                emit_store_dest(out, fn, dest, cls, res);
            } else {
                if (!intop) return 0;
                Var *dv = cls == 'l' ? var_find(fn, dest) : NULL;
                if (dv && dv->isptr && (strcmp(intop, "add") == 0 || strcmp(intop, "sub") == 0)) {
                    /* pointer arithmetic: GEP on byte offsets keeps the value
                       as ptr so LLVM's alias analysis sees real addresses */
                    load_l_ptr(out, fn, ta, va, sizeof(va));
                    load_op_int(out, fn, 'l', tb, vb, sizeof(vb));
                    if (strcmp(intop, "sub") == 0) {
                        int un = fn->tmpn++;
                        sb_printf(out, "  %%u%d = sub i64 0, %s\n", un, vb);
                        snprintf(vb, sizeof(vb), "%%u%d", un);
                    }
                    sb_printf(out, "  %%u%d = getelementptr i8, ptr %s, i64 %s\n", u, va, vb);
                    snprintf(res, sizeof(res), "%%u%d", u);
                    emit_store_slot(out, fn, dest, cls, res, "ptr");
                } else {
                    load_op_int(out, fn, cls, ta, va, sizeof(va));
                    load_op_int(out, fn, cls, tb, vb, sizeof(vb));
                    sb_printf(out, "  %%u%d = %s %s %s, %s\n", u, intop, llty(cls), va, vb);
                    snprintf(res, sizeof(res), "%%u%d", u);
                    emit_store_dest(out, fn, dest, cls, res);
                }
            }
            return 1;
        }
    }

    return 0;
}

/* conversion instruction, cleaner second implementation used by dispatcher */
static int emit_conversion(SB *out, Fn *fn, const char *dest, char cls, const char *mnem, const char *p) {
    char op[256];
    snprintf(op, sizeof(op), "%s", p);
    char *t = trim_inplace(op);
    char val[256], res[64];
    int u = fn->tmpn++;

    if (strcmp(mnem, "extsb") == 0 || strcmp(mnem, "extsh") == 0 ||
        strcmp(mnem, "extsw") == 0 || strcmp(mnem, "extub") == 0 ||
        strcmp(mnem, "extuh") == 0 || strcmp(mnem, "extuw") == 0) {
        int is_signed = mnem[3] == 's';
        int bits = mnem[4] == 'b' ? 8 : mnem[4] == 'h' ? 16 : 32;
        load_op_int(out, fn, cls, t, val, sizeof(val));
        sb_printf(out, "  %%u%d = trunc %s %s to i%d\n", u, llty(cls), val, bits);
        int u2 = fn->tmpn++;
        sb_printf(out, "  %%u%d = %s i%d %%u%d to %s\n", u2, is_signed ? "sext" : "zext", bits, u, llty(cls));
        snprintf(res, sizeof(res), "%%u%d", u2);
        emit_store_dest(out, fn, dest, cls, res);
        return 1;
    }
    if (strcmp(mnem, "exts") == 0) {
        load_op_fp(out, fn, 's', t, val, sizeof(val));
        sb_printf(out, "  %%u%d = fpext float %s to double\n", u, val);
        snprintf(res, sizeof(res), "%%u%d", u);
        emit_store_dest(out, fn, dest, cls, res);
        return 1;
    }
    if (strcmp(mnem, "truncd") == 0) {
        load_op_fp(out, fn, 'd', t, val, sizeof(val));
        sb_printf(out, "  %%u%d = fptrunc double %s to float\n", u, val);
        snprintf(res, sizeof(res), "%%u%d", u);
        emit_store_dest(out, fn, dest, cls, res);
        return 1;
    }
    if (strcmp(mnem, "stosi") == 0 || strcmp(mnem, "stoui") == 0 ||
        strcmp(mnem, "dtosi") == 0 || strcmp(mnem, "dtoui") == 0) {
        char srcc = mnem[0] == 's' ? 's' : 'd';
        int uns = mnem[3] == 'u';
        load_op_fp(out, fn, srcc, t, val, sizeof(val));
        sb_printf(out, "  %%u%d = %s %s %s to %s\n", u, uns ? "fptoui" : "fptosi",
                  llty(srcc), val, llty(cls));
        snprintf(res, sizeof(res), "%%u%d", u);
        emit_store_dest(out, fn, dest, cls, res);
        return 1;
    }
    if (strcmp(mnem, "swtof") == 0 || strcmp(mnem, "uwtof") == 0 ||
        strcmp(mnem, "sltof") == 0 || strcmp(mnem, "ultof") == 0) {
        char srcc = (mnem[1] == 'w') ? 'w' : 'l';
        int uns = (mnem[0] == 'u') || (mnem[1] == 'l' && strcmp(mnem, "ultof") == 0);
        load_op_int(out, fn, srcc, t, val, sizeof(val));
        sb_printf(out, "  %%u%d = %s %s %s to %s\n", u, uns ? "uitofp" : "sitofp",
                  llty(srcc), val, llty(cls));
        snprintf(res, sizeof(res), "%%u%d", u);
        emit_store_dest(out, fn, dest, cls, res);
        return 1;
    }
    return 0;
}

/* loads / stores */
static int emit_load(SB *out, Fn *fn, const char *dest, char cls, const char *mnem, const char *p) {
    char op[256];
    snprintf(op, sizeof(op), "%s", p);
    char *t = trim_inplace(op);
    char addr[256];
    load_l_ptr(out, fn, t, addr, sizeof(addr));
    const char *suf = mnem + 4;
    char loadty[16];
    int bits = 0;
    int sign = 0;
    int isfp = 0;
    if (strcmp(suf, "l") == 0) { strcpy(loadty, "i64"); bits = 64; }
    else if (strcmp(suf, "w") == 0 || strcmp(suf, "sw") == 0) { strcpy(loadty, "i32"); bits = 32; sign = 1; }
    else if (strcmp(suf, "uw") == 0) { strcpy(loadty, "i32"); bits = 32; sign = 0; }
    else if (strcmp(suf, "h") == 0 || strcmp(suf, "sh") == 0) { strcpy(loadty, "i16"); bits = 16; sign = 1; }
    else if (strcmp(suf, "uh") == 0) { strcpy(loadty, "i16"); bits = 16; sign = 0; }
    else if (strcmp(suf, "b") == 0 || strcmp(suf, "sb") == 0) { strcpy(loadty, "i8"); bits = 8; sign = 1; }
    else if (strcmp(suf, "ub") == 0) { strcpy(loadty, "i8"); bits = 8; sign = 0; }
    else if (strcmp(suf, "s") == 0) { strcpy(loadty, "float"); isfp = 1; }
    else if (strcmp(suf, "d") == 0) { strcpy(loadty, "double"); isfp = 1; }
    else return 0;

    if (!isfp && strcmp(suf, "l") == 0) {
        Var *dv = var_find(fn, dest);
        if (dv && dv->isptr) {
            int up = fn->tmpn++;
            sb_printf(out, "  %%u%d = load ptr, ptr %s, align 1\n", up, addr);
            char pv[64];
            snprintf(pv, sizeof(pv), "%%u%d", up);
            emit_store_slot(out, fn, dest, cls, pv, "ptr");
            return 1;
        }
    }
    int u = fn->tmpn++;
    sb_printf(out, "  %%u%d = load %s, ptr %s, align 1\n", u, loadty, addr);
    char res[64];
    if (isfp) {
        if ((strcmp(loadty, "float") == 0 && cls == 'd') ||
            (strcmp(loadty, "double") == 0 && cls == 's')) {
            int u2 = fn->tmpn++;
            if (strcmp(loadty, "float") == 0)
                sb_printf(out, "  %%u%d = fpext float %%u%d to double\n", u2, u);
            else
                sb_printf(out, "  %%u%d = fptrunc double %%u%d to float\n", u2, u);
            snprintf(res, sizeof(res), "%%u%d", u2);
        } else {
            snprintf(res, sizeof(res), "%%u%d", u);
        }
        emit_store_dest(out, fn, dest, cls, res);
        return 1;
    }
    /* integer load: extend to dest class */
    int dbits = cls == 'w' ? 32 : 64;
    if (bits == dbits) {
        snprintf(res, sizeof(res), "%%u%d", u);
    } else {
        int u2 = fn->tmpn++;
        sb_printf(out, "  %%u%d = %s %s %%u%d to %s\n", u2,
                  (sign || strcmp(suf, "l") == 0) ? "sext" : "zext",
                  loadty, u, llty(cls));
        snprintf(res, sizeof(res), "%%u%d", u2);
    }
    emit_store_dest(out, fn, dest, cls, res);
    return 1;
}

static int emit_store(SB *out, Fn *fn, const char *mnem, const char *p) {
    char a[256], b[256];
    const char *comma = strchr(p, ',');
    if (!comma) return 0;
    size_t al = (size_t)(comma - p);
    if (al > 255) al = 255;
    memcpy(a, p, al); a[al] = 0;
    snprintf(b, sizeof(b), "%s", comma + 1);
    char *ta = trim_inplace(a), *tb = trim_inplace(b);
    const char *suf = mnem + 5;

    char addr[256];
    load_l_ptr(out, fn, tb, addr, sizeof(addr));

    /* storel: pointer-typed values are stored as ptr, integers as i64 */
    if (strcmp(suf, "l") == 0) {
        int isptr = (ta[0] == '$');
        if (ta[0] == '%') {
            char nm[128];
            strip_percent(ta, nm, sizeof(nm));
            Var *v = var_find(fn, nm);
            if (v && (v->isptr || v->alloc)) isptr = 1;
        }
        char val[256];
        if (isptr) {
            load_l_ptr(out, fn, ta, val, sizeof(val));
            sb_printf(out, "  store ptr %s, ptr %s, align 1\n", val, addr);
        } else {
            load_op_int(out, fn, 'l', ta, val, sizeof(val));
            sb_printf(out, "  store i64 %s, ptr %s, align 1\n", val, addr);
        }
        return 1;
    }

    char wantty[16];
    int wbits = 0, isfp = 0;
    if (strcmp(suf, "w") == 0) { strcpy(wantty, "i32"); wbits = 32; }
    else if (strcmp(suf, "h") == 0) { strcpy(wantty, "i16"); wbits = 16; }
    else if (strcmp(suf, "b") == 0) { strcpy(wantty, "i8"); wbits = 8; }
    else if (strcmp(suf, "s") == 0) { strcpy(wantty, "float"); isfp = 1; }
    else if (strcmp(suf, "d") == 0) { strcpy(wantty, "double"); isfp = 1; }
    else return 0;

    /* source class: from variable map or literal shape */
    char srcc = 'l';
    if (ta[0] == '%') {
        char nm[128];
        strip_percent(ta, nm, sizeof(nm));
        Var *v = var_find(fn, nm);
        if (v) srcc = v->cls;
    } else if (ta[0] == '$') srcc = 'l';
    else if (is_fp_literal(ta)) srcc = ta[0];
    else srcc = wbits <= 32 ? 'w' : 'l';

    char val[256];
    if (isfp || srcc == 's' || srcc == 'd') {
        char fcls = isfp ? (strcmp(wantty, "float") == 0 ? 's' : 'd') : srcc;
        load_op_fp(out, fn, fcls, ta, val, sizeof(val));
    } else {
        load_op_int(out, fn, srcc, ta, val, sizeof(val));
        if (wbits < (srcc == 'w' ? 32 : 64)) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = trunc %s %s to %s\n", u, llty(srcc), val, wantty);
            snprintf(val, sizeof(val), "%%u%d", u);
        } else if (wbits > (srcc == 'w' ? 32 : 64)) {
            int u = fn->tmpn++;
            sb_printf(out, "  %%u%d = sext %s %s to %s\n", u, llty(srcc), val, wantty);
            snprintf(val, sizeof(val), "%%u%d", u);
        }
    }
    sb_printf(out, "  store %s %s, ptr %s, align 1\n", wantty, val, addr);
    return 1;
}

/* Loads one call argument converted to the callee's LLVM parameter type. */
static void load_arg_typed(SB *out, Fn *fn, char qcls, const char *op, const char *want,
                           char *res, size_t rsz) {
    if (qcls >= 'A' && qcls <= 'H') {
        load_op_int(out, fn, qcls, op, res, rsz);
        return;
    }
    if (strcmp(want, "ptr") == 0) {
        if (qcls == 'l') { load_l_ptr(out, fn, op, res, rsz); return; }
        char iv[64];
        load_op_int(out, fn, qcls, op, iv, sizeof(iv));
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = inttoptr i64 %s to ptr\n", u, iv);
        snprintf(res, rsz, "%%u%d", u);
        return;
    }
    if (strcmp(want, "double") == 0 || strcmp(want, "float") == 0) {
        char wc = want[0] == 'd' ? 'd' : 's';
        load_op_fp(out, fn, wc, op, res, rsz);
        return;
    }
    int wbits = 64;
    if (want[0] == 'i' && isdigit((unsigned char)want[1])) wbits = atoi(want + 1);
    if (qcls == 's' || qcls == 'd') {
        char fv[64];
        load_op_fp(out, fn, qcls, op, fv, sizeof(fv));
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = fptosi %s %s to i%d\n", u, llty(qcls), fv, wbits);
        snprintf(res, rsz, "%%u%d", u);
        return;
    }
    char iv[64];
    if (qcls == 'w') load_op_int(out, fn, 'w', op, iv, sizeof(iv));
    else load_op_int(out, fn, 'l', op, iv, sizeof(iv));
    int have = (qcls == 'w') ? 32 : 64;
    if (have == 32 && wbits == 64) {
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = sext i32 %s to i64\n", u, iv);
        snprintf(res, rsz, "%%u%d", u);
    } else if (have == 64 && wbits == 32) {
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = trunc i64 %s to i32\n", u, iv);
        snprintf(res, rsz, "%%u%d", u);
    } else if (have > wbits) {
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = trunc i%d %s to i%d\n", u, have, iv, wbits);
        snprintf(res, rsz, "%%u%d", u);
    } else if (have < wbits) {
        int u = fn->tmpn++;
        sb_printf(out, "  %%u%d = sext i%d %s to i%d\n", u, have, iv, wbits);
        snprintf(res, rsz, "%%u%d", u);
    } else snprintf(res, rsz, "%s", iv);
}

static int ty_bits(const char *ty) {
    if (strcmp(ty, "ptr") == 0) return 64;
    if (ty[0] == 'i' && isdigit((unsigned char)ty[1])) return atoi(ty + 1);
    if (strcmp(ty, "float") == 0) return 32;
    if (strcmp(ty, "double") == 0) return 64;
    return 0;
}

/* calls (both `%r =c call ...` and bare `call ...`) */
static int emit_call(SB *out, Fn *fn, const char *dest, char retcls, const char *p, int asm_mods) {
    /* p: "$callee(args)" or "%callee(args)" */
    const char *lp = strchr(p, '(');
    if (!lp) return 0;
    char callee[256];
    size_t cl = (size_t)(lp - p);
    if (cl > 255) cl = 255;
    memcpy(callee, p, cl); callee[cl] = 0;
    char *cal = trim_inplace(callee);
    const char *rp = strrchr(lp, ')');
    if (!rp) return 0;
    char args[2048];
    size_t al = (size_t)(rp - (lp + 1));
    if (al > sizeof(args) - 1) al = sizeof(args) - 1;
    memcpy(args, lp + 1, al);
    args[al] = 0;

    char argops[24][160];
    char argcls[24];
    int nargs = 0;
    int qbe_variadic = 0;
    char *save = NULL;
    for (char *a = strtok_r(args, ",", &save); a; a = strtok_r(NULL, ",", &save)) {
        a = trim_inplace(a);
        if (!*a) continue;
        if (strncmp(a, "...", 3) == 0) { qbe_variadic = 1; continue; }
        char c = a[0];
        char *v = a + 1;
        while (*v && isspace((unsigned char)*v)) v++;
        if (nargs >= 24) break;
        argcls[nargs] = c;
        snprintf(argops[nargs], sizeof(argops[nargs]), "%s", v);
        nargs++;
    }

    Ctx *ctx = fn->ctx;
    const char *cname = (cal[0] == '$') ? cal + 1 : NULL;
    SigFn *sig = cname ? sig_find(ctx, cname) : NULL;
    GFunc *cgf = NULL;
    if (cname && !sig) cgf = gfunc_find(ctx, cname);
    FnPtrInfo *ufi = (!sig && cname) ? fpi_find(cname) : NULL;
    if (sig) sig->used = 1;

    char retty[16];
    if (retcls >= 'A' && retcls <= 'H') {
        snprintf(retty, sizeof(retty), "%s", llty(retcls));
    } else if (sig) {
        snprintf(retty, sizeof(retty), "%s", sig->retty);
    } else if (ufi) {
        if (ufi->retcls == 0) strcpy(retty, "void");
        else if (ufi->retcls == 'l' && ufi->retptr) strcpy(retty, "ptr");
        else snprintf(retty, sizeof(retty), "%s", llty(ufi->retcls));
    } else if (cgf) {
        if (cgf->retcls == 0) strcpy(retty, "void");
        else if (cgf->retcls == 'l' && func_ret_ptr(ctx, cname)) strcpy(retty, "ptr");
        else snprintf(retty, sizeof(retty), "%s", llty(cgf->retcls));
    } else {
        if (retcls == 0) strcpy(retty, "void");
        else snprintf(retty, sizeof(retty), "%s", llty(retcls));
    }

    /* expected LLVM type per argument */
    char ety[24][16];
    for (int i = 0; i < nargs; i++) {
        if (argcls[i] >= 'A' && argcls[i] <= 'H') snprintf(ety[i], sizeof(ety[i]), "%s", llty(argcls[i]));
        else if (sig && i < sig->nparams) snprintf(ety[i], sizeof(ety[i]), "%s", sig->paramty[i]);
        else if (ufi && i < ufi->nparams) {
            char pc = ufi->pcls[i];
            if (pc == 'l' && ufi->paramptr[i]) strcpy(ety[i], "ptr");
            else snprintf(ety[i], sizeof(ety[i]), "%s", llty(pc));
        } else if (cgf && i < cgf->nparams) {
            char pc = cgf->pcls[i];
            if (pc == 'l' && func_param_isptr(ctx, cname, i)) strcpy(ety[i], "ptr");
            else snprintf(ety[i], sizeof(ety[i]), "%s", llty(pc));
        } else snprintf(ety[i], sizeof(ety[i]), "%s", llty(argcls[i]));
    }

    char argvals[24][160];
    SB argtext = {0};
    for (int i = 0; i < nargs; i++) {
        load_arg_typed(out, fn, argcls[i], argops[i], ety[i], argvals[i], sizeof(argvals[i]));
        if (i) sb_puts(&argtext, ", ");
        sb_printf(&argtext, "%s %s", ety[i], argvals[i]);
    }

    int need_res = (dest != NULL && strcmp(retty, "void") != 0);
    int resul = need_res ? fn->tmpn++ : -1;

    SB calltext = {0};
    if (need_res) sb_printf(&calltext, "  %%u%d = call ", resul);
    else sb_puts(&calltext, "  call ");
    if (cal[0] == '$') {
        char sref[300];
        sym_ref(sref, sizeof(sref), cname);
        if (!sig && !cgf && !ns_has(&ctx->defined_funcs, cname)) {
            ExtFn *ef = ext_fn_get(ctx, cname);
            if (ef->nargs == 0 && ef->retcls == 0 && !ef->variadic) {
                ef->retcls = retcls;
                ef->nargs = nargs < 24 ? nargs : 24;
                for (int i = 0; i < ef->nargs; i++) ef->argcls[i] = argcls[i];
                ef->variadic = qbe_variadic;
            }
        }
        if (sig) {
            if (sig->variadic) {
                sb_printf(&calltext, "%s (", retty);
                for (int i = 0; i < sig->nparams; i++) {
                    if (i) sb_puts(&calltext, ", ");
                    sb_puts(&calltext, ety[i]);
                }
                sb_puts(&calltext, ", ...) ");
            } else {
                sb_printf(&calltext, "%s ", retty);
            }
            sb_printf(&calltext, "%s(", sref);
        } else if (cgf) {
            sb_printf(&calltext, "%s %s(", retty, sref);
        } else if (qbe_variadic) {
            sb_printf(&calltext, "%s (%s, ...) %s(", retty,
                      nargs > 0 ? llty(argcls[0]) : "i8", sref);
        } else {
            sb_printf(&calltext, "%s %s(", retty, sref);
        }
    } else {
        /* indirect call through a function pointer value */
        char fv[160];
        load_l_ptr(out, fn, cal, fv, sizeof(fv));
        if (qbe_variadic) {
            sb_printf(&calltext, "%s (%s, ...) %s(", retty,
                      nargs > 0 ? ety[0] : "i8", fv);
        } else {
            sb_printf(&calltext, "%s (", retty);
            for (int i = 0; i < nargs; i++) {
                if (i) sb_puts(&calltext, ", ");
                sb_puts(&calltext, ety[i]);
            }
            sb_printf(&calltext, ") %s(", fv);
        }
    }
    if (argtext.len) sb_puts(&calltext, argtext.buf);
    sb_puts(&calltext, ")");
    /* ASM modifiers as call-site attributes (after args) */
    if (asm_mods & 1) {
        if (asm_mods & 4) sb_puts(&calltext, " readonly");
        else sb_puts(&calltext, " readnone");
    } else if (asm_mods & 4) {
        sb_puts(&calltext, " memory(readwrite)");
    }
    if (asm_mods & 2) sb_puts(&calltext, " noinline");
    sb_puts(&calltext, "\n");
    sb_puts(out, calltext.buf);
    free(calltext.buf);
    free(argtext.buf);

    if (need_res) {
        char res[64];
        snprintf(res, sizeof(res), "%%u%d", resul);
        if (retcls >= 'A' && retcls <= 'H') {
            emit_store_dest(out, fn, dest, retcls, res);
        } else if (strcmp(retty, "ptr") == 0) {
            emit_store_slot(out, fn, dest, 'l', res, "ptr");
        } else if (strcmp(retty, "double") == 0 || strcmp(retty, "float") == 0) {
            char wantc = retty[0] == 'd' ? 'd' : 's';
            char rcls = (retcls == 's' || retcls == 'd') ? retcls : wantc;
            if (rcls != wantc) {
                int u = fn->tmpn++;
                if (wantc == 'd')
                    sb_printf(out, "  %%u%d = fptrunc double %s to float\n", u, res);
                else
                    sb_printf(out, "  %%u%d = fpext float %s to double\n", u, res);
                snprintf(res, sizeof(res), "%%u%d", u);
                emit_store_dest(out, fn, dest, rcls, res);
            } else emit_store_dest(out, fn, dest, rcls, res);
        } else if (retcls != 0) {
            int bits = ty_bits(retty);
            int wantbits = (retcls == 'w') ? 32 : 64;
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "%s", res);
            if (bits > 0 && bits < wantbits) {
                int u = fn->tmpn++;
                sb_printf(out, "  %%u%d = sext i%d %s to i%d\n", u, bits, tmp, wantbits);
                snprintf(tmp, sizeof(tmp), "%%u%d", u);
            } else if (bits > wantbits) {
                int u = fn->tmpn++;
                sb_printf(out, "  %%u%d = trunc i%d %s to i%d\n", u, bits, tmp, wantbits);
                snprintf(tmp, sizeof(tmp), "%%u%d", u);
            }
            emit_store_slot(out, fn, dest, retcls, tmp, wantbits == 32 ? "i32" : "i64");
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* global data                                                        */
/* ------------------------------------------------------------------ */
static char **read_lines(const char *path, int *count) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "rapidc: llvm backend: cannot open %s\n", path); return NULL; }
    char **v = NULL;
    int n = 0, cap = 0;
    size_t bufn = 512;
    char *buf = (char *)malloc(bufn);
    if (!buf) { fclose(f); return NULL; }
    while (fgets(buf, (int)bufn, f)) {
        size_t len = strlen(buf);
        /* Grow until a full line (ending in \n or EOF) is read. */
        while (len == bufn - 1 && buf[len - 1] != '\n' && !feof(f)) {
            size_t nbufn = bufn * 2;
            char *nb = (char *)realloc(buf, nbufn);
            if (!nb) break;
            buf = nb;
            bufn = nbufn;
            if (!fgets(buf + len, (int)(bufn - len), f)) break;
            len = strlen(buf);
        }
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = 0;
        if (n == cap) { cap = cap ? cap * 2 : 256; v = realloc(v, (size_t)cap * sizeof(char *)); }
        v[n++] = strdup(buf);
    }
    free(buf);
    fclose(f);
    *count = n;
    return v;
}

/* emit one function body */
static void parse_at_name(const char *line, char *nm, size_t nsz) {
    nm[0] = 0;
    const char *at = strchr(line, '@');
    if (!at) return;
    const char *p = at + 1;
    size_t j = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"' && j + 1 < nsz) nm[j++] = *p++;
    } else {
        while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '$') && j + 1 < nsz)
            nm[j++] = *p++;
    }
    nm[j] = 0;
}

/* remove LLVM attribute-group refs (` #12`) and metadata (` , !x !1`) */
static void strip_ir_suffix(char *s) {
    int inq = 0;
    char *r = s, *w = s;
    while (*r) {
        if (*r == '"') { inq = !inq; *w++ = *r++; continue; }
        if (!inq && r[0] == ',' && r[1] == ' ' && r[2] == '!') break;
        if (!inq && r[0] == ' ' && r[1] == '#' && isdigit((unsigned char)r[2])) {
            char *q = r + 2;
            while (isdigit((unsigned char)*q)) q++;
            if (*q == 0 || isspace((unsigned char)*q)) { r = q; continue; }
        }
        *w++ = *r++;
    }
    *w = 0;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static int linkage_word(const char *w) {
    static const char *kw[] = {
        "dso_local", "dso_preemptable", "internal", "private", "external",
        "weak", "weak_odr", "linkonce", "linkonce_odr", "common", "appending",
        "available_externally", "hidden", "protected", "default", NULL
    };
    for (int i = 0; kw[i]; i++) if (strcmp(w, kw[i]) == 0) return 1;
    return 0;
}

static void append_runtime_ir(Ctx *ctx, SB *out, const char *rt_path) {
    int nlines = 0;
    char **lines = read_lines(rt_path, &nlines);
    if (!lines) return;
    sb_puts(out, "\n; ---- runtime (merged from LLVM IR for inlining) ----\n");
    int in_def = 0;
    for (int i = 0; i < nlines; i++) {
        char *orig = strdup(lines[i]);
        char *T = trim_inplace(orig);
        if (in_def) {
            int close = (T[0] == '}' && T[1] == 0);
            char *buf = strdup(lines[i]);
            strip_ir_suffix(buf);
            sb_printf(out, "%s\n", buf);
            free(buf);
            if (close) in_def = 0;
            free(orig);
            continue;
        }
        if (!*T || T[0] == ';' || T[0] == '!') { free(orig); continue; }
        if (strncmp(T, "source_filename", 15) == 0 || strncmp(T, "target ", 7) == 0 ||
            strncmp(T, "module asm", 10) == 0 || strncmp(T, "attributes #", 12) == 0) {
            free(orig);
            continue;
        }
        if (strncmp(T, "declare ", 8) == 0) {
            char nm[160];
            parse_at_name(T, nm, sizeof(nm));
            if (*nm && (ns_has(&ctx->prog_syms, nm) || ns_has(&ctx->rt_def_funcs, nm))) {
                free(orig);
                continue;
            }
            char *buf = strdup(lines[i]);
            strip_ir_suffix(buf);
            sb_printf(out, "%s\n", buf);
            free(buf);
            free(orig);
            continue;
        }
        if (strncmp(T, "define ", 7) == 0) {
            char nm[160];
            parse_at_name(T, nm, sizeof(nm));
            char *buf = strdup(lines[i]);
            strip_ir_suffix(buf);
            int keep_global = (strcmp(nm, "_start") == 0 ||
                               strcmp(nm, "rapidc_fs_entry") == 0 ||
                               strcmp(nm, "memcpy") == 0 ||
                               strcmp(nm, "memmove") == 0 ||
                               strcmp(nm, "memset") == 0 ||
                               strcmp(nm, "calloc") == 0);
            if (keep_global) {
                sb_printf(out, "%s\n", buf);
            } else {
                /* make runtime definitions internal so -O2 can DCE unused
                   helpers after inlining; calls inside the module still bind */
                const char *rest = buf;
                if (strncmp(rest, "define ", 7) == 0) rest += 7;
                int keep_internal = 0;
                while (*rest) {
                    while (*rest && isspace((unsigned char)*rest)) rest++;
                    char word[64]; int wi = 0;
                    const char *q = rest;
                    while (*q && !isspace((unsigned char)*q) && wi < 63) word[wi++] = *q++;
                    word[wi] = 0;
                    if (linkage_word(word)) {
                        if (strcmp(word, "internal") == 0 || strcmp(word, "private") == 0)
                            keep_internal = 1;
                        rest = q;
                    } else break;
                }
                if (keep_internal) sb_printf(out, "define internal %s\n", rest);
                else sb_printf(out, "define internal %s\n", rest);
            }
            free(buf);
            free(orig);
            in_def = 1;
            continue;
        }
        if (T[0] == '%') {
            /* named struct type definitions */
            char *buf = strdup(lines[i]);
            strip_ir_suffix(buf);
            sb_printf(out, "%s\n", buf);
            free(buf);
            free(orig);
            continue;
        }
        if (T[0] == '@') {
            char nm[160];
            parse_at_name(T, nm, sizeof(nm));
            int isdef = strstr(T, " = ") && !strstr(T, " external ") &&
                        !strstr(T, " extern_weak ") && !strstr(T, " available_externally ");
            if (*nm && ns_has(&ctx->prog_syms, nm)) { free(orig); continue; }
            if (*nm && !isdef && ns_has(&ctx->rt_def_globals, nm) && 0) { free(orig); continue; }
            char *buf = strdup(lines[i]);
            strip_ir_suffix(buf);
            sb_printf(out, "%s\n", buf);
            free(buf);
            free(orig);
            continue;
        }
        /* unknown top-level line: drop */
        free(orig);
    }
    for (int i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
}

/* ================================================================== */
/* Direct LLVM backend public emitter                                  */
/* ================================================================== */
#include "llvmgen.h"

static Ctx g_ctx;
static NameSet g_defined_funcs;   /* functions emitted by this module */
static NameSet g_data_names;      /* globals emitted by this module */
static NameSet g_rt_at_names;     /* symbols mentioned as @name in runtime IR */
static SB g_globals_sb;
static SB g_funcs_sb;
static int g_inited = 0;
static const char *g_rt_path = NULL;

/* ring buffer for small token strings built by generated code */
static char g_ring[32][512];
static int g_ring_i = 0;
const char *ll_strf(const char *fmt, ...) {
    char *b = g_ring[g_ring_i];
    g_ring_i = (g_ring_i + 1) % 32;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, 512, fmt, ap);
    va_end(ap);
    return b;
}

/* ---- events ------------------------------------------------------ */
#define EV_EOF 0
#define EV_START 1
#define EV_LABEL 2
#define EV_JMP 3
#define EV_JNZ 4
#define EV_RET 5
#define EV_ASSIGN 6
#define EV_STORE 7
#define EV_CALL 8
#define EV_HLT 9

typedef struct {
    int kind;
    int label;
    int l1, l2;
    char dest[160];
    char cls;
    char mnem[48];
    int nops;
    char ops[48][160];
    char callee[256];
    int nargs;
    char argcls[24];
    char argops[24][160];
    int variadic;
    int asm_modifiers;
} Ev;

int g_call_asm_modifiers = 0;

typedef struct {
    int open;
    char name[256];
    char retcls;
    int export_;
    int nparams;
    char pcls[24];
    char pslots[24][128];
    Ev *ev;
    int nev, cev;
    int in_call;
} FnState;

static FnState g_fs;
static FnState *g_pending = NULL;
static int g_npending = 0, g_cpending = 0;

static Ev *fs_add(FnState *fs, int kind) {
    if (fs->nev == fs->cev) {
        fs->cev = fs->cev ? fs->cev * 2 : 64;
        fs->ev = realloc(fs->ev, (size_t)fs->cev * sizeof(Ev));
    }
    Ev *e = &fs->ev[fs->nev++];
    memset(e, 0, sizeof(*e));
    e->kind = kind;
    return e;
}

/* prepass: register every slot name with its class */
static void fn_prepass(Fn *fn, FnState *fs) {
    memset(fn, 0, sizeof(*fn));
    fn->ctx = &g_ctx;
    snprintf(fn->fname, sizeof(fn->fname), "%s", fs->name);
    fn->retcls = fs->retcls;
    for (int i = 0; i < fs->nparams; i++) {
        Var *v = var_get(fn, fs->pslots[i], fs->pcls[i]);
        (void)v;
    }
    for (int i = 0; i < fs->nev; i++) {
        Ev *e = &fs->ev[i];
        if (e->kind == EV_ASSIGN && e->dest[0] == '%') {
            char nm[128];
            strip_percent(e->dest, nm, sizeof(nm));
            Var *v = var_get(fn, nm, e->cls);
            if (strcmp(e->mnem, "alloc8") == 0) {
                rc_i64 sz = e->nops > 0 ? strtoll(e->ops[0], NULL, 10) : 8;
                if (sz <= 0) sz = 8;
                v->alloc = sz;
            }
        } else if (e->kind == EV_CALL && e->dest[0] == '%') {
            char nm[128];
            strip_percent(e->dest, nm, sizeof(nm));
            Var *v = var_get(fn, nm, e->cls);
            (void)v;
        }
    }
    /* any remaining % operands (should already be defined) */
    for (int i = 0; i < fs->nev; i++) {
        Ev *e = &fs->ev[i];
        for (int j = 0; j < e->nops; j++) {
            if (e->ops[j][0] == '%') {
                char nm[128];
                strip_percent(e->ops[j], nm, sizeof(nm));
                if (!var_find(fn, nm)) var_get(fn, nm, 'l');
            }
        }
        for (int j = 0; j < e->nargs; j++) {
            if (e->argops[j][0] == '%') {
                char nm[128];
                strip_percent(e->argops[j], nm, sizeof(nm));
                if (!var_find(fn, nm)) var_get(fn, nm, 'l');
            }
        }
    }
}

/* format an operand list from event operands (a, b) */
static void ev_ops_join(Ev *e, char *out, size_t osz) {
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < e->nops; i++) {
        int n = snprintf(out + used, osz - used, "%s%s", i ? ", " : "", e->ops[i]);
        if (n < 0 || (size_t)n >= osz - used) break;
        used += (size_t)n;
    }
}

static void emit_phi_ev(SB *out, Fn *fn, Ev *e) {
    char destnm[128];
    strip_percent(e->dest, destnm, sizeof(destnm));
    Var *dv = var_find(fn, destnm);
    int isptr = (e->cls == 'l' && dv && dv->isptr);
    int n = e->nops / 2;
    char acc[64] = "";
    char pred[64];
    int pu = fn->tmpn++;
    sb_printf(out, "  %%u%d = load i32, ptr %%__pred, align 4\n", pu);
    snprintf(pred, sizeof(pred), "%%u%d", pu);
    const char *ty = isptr ? "ptr" : llty(e->cls);
    for (int i = 0; i < n; i++) {
        const char *lab = e->ops[i * 2];
        const char *val = e->ops[i * 2 + 1];
        int lid = 0;
        if (strncmp(lab, "@L", 2) == 0) lid = atoi(lab + 2) + 1;
        else if (strcmp(lab, "@start") == 0) lid = 0;
        char v[256];
        if (isptr) load_l_ptr(out, fn, val, v, sizeof(v));
        else if (e->cls == 's' || e->cls == 'd') load_op_fp(out, fn, e->cls, val, v, sizeof(v));
        else load_op_int(out, fn, e->cls, val, v, sizeof(v));
        int u1 = fn->tmpn++;
        sb_printf(out, "  %%u%d = icmp eq i32 %s, %d\n", u1, pred, lid);
        int u2 = fn->tmpn++;
        if (acc[0]) {
            sb_printf(out, "  %%u%d = select i1 %%u%d, %s %s, %s %s\n",
                      u2, u1, ty, v, ty, acc);
        } else {
            sb_printf(out, "  %%u%d = select i1 %%u%d, %s %s, %s undef\n",
                      u2, u1, ty, v, ty);
        }
        snprintf(acc, sizeof(acc), "%%u%d", u2);
    }
    if (acc[0]) emit_store_slot(out, fn, destnm, e->cls, acc, isptr ? "ptr" : llty(e->cls));
}

/* local pointer-kind inference over structured events:
   propagate ptr through copy/add/sub/phi and runtime calls that take/return
   pointers, so pointer slots become alloca ptr and no ptrtoint/inttoptr
   round-trips remain in loops. */
static int tok_is_ptr(Fn *fn, const char *tok) {
    if (!tok || !*tok) return 0;
    if (tok[0] == '$') return 1;              /* symbol address */
    if (tok[0] != '%') return 0;              /* literal */
    char nm[128];
    strip_percent(tok, nm, sizeof(nm));
    Var *v = var_find(fn, nm);
    if (!v) return 0;
    if (v->alloc) return 1;                   /* stack block address */
    return v->cls == 'l' && v->isptr;
}
static int tok_mark_ptr(Fn *fn, const char *tok) {
    if (!tok || tok[0] != '%') return 0;
    char nm[128];
    strip_percent(tok, nm, sizeof(nm));
    Var *v = var_find(fn, nm);
    if (!v || v->alloc || v->cls != 'l') return 0;
    if (!v->isptr) { v->isptr = 1; return 1; }
    return 0;
}
static int infer_ptr_kinds(Fn *fn, FnState *fs) {
    int total = 0;
    for (int iter = 0; iter < 32; iter++) {
        int changed = 0;
        for (int i = 0; i < fs->nev; i++) {
            Ev *e = &fs->ev[i];
            if (e->kind == EV_ASSIGN && e->cls == 'l') {
                char dnm[128];
                strip_percent(e->dest, dnm, sizeof(dnm));
                Var *dv = var_find(fn, dnm);
                if (!dv || dv->alloc) continue;
                if (strcmp(e->mnem, "alloc8") == 0) continue;
                int destptr = dv->isptr;
                if (strcmp(e->mnem, "phi") == 0) {
                    for (int j = 1; j < e->nops; j += 2) {
                        if (tok_is_ptr(fn, e->ops[j])) changed |= tok_mark_ptr(fn, e->dest);
                        if (destptr) changed |= tok_mark_ptr(fn, e->ops[j]);
                    }
                } else if (strcmp(e->mnem, "copy") == 0) {
                    if (e->nops >= 1) {
                        if (tok_is_ptr(fn, e->ops[0])) changed |= tok_mark_ptr(fn, e->dest);
                        if (destptr) changed |= tok_mark_ptr(fn, e->ops[0]);
                    }
                } else if (strcmp(e->mnem, "add") == 0 || strcmp(e->mnem, "sub") == 0) {
                    if (e->nops >= 1) {
                        if (tok_is_ptr(fn, e->ops[0])) changed |= tok_mark_ptr(fn, e->dest);
                        if (destptr) changed |= tok_mark_ptr(fn, e->ops[0]);
                    }
                }
            } else if (e->kind == EV_CALL) {
                SigFn *sig = NULL;
                if (e->callee[0] == '$') {
                    char cn[160];
                    snprintf(cn, sizeof(cn), "%s", e->callee + 1);
                    sig = sig_find(&g_ctx, cn);
                }
                if (e->dest[0] && e->cls == 'l' && sig && strcmp(sig->retty, "ptr") == 0)
                    changed |= tok_mark_ptr(fn, e->dest);
                if (sig) {
                    for (int j = 0; j < e->nargs && j < sig->nparams; j++)
                        if (e->argcls[j] == 'l' && strcmp(sig->paramty[j], "ptr") == 0)
                            changed |= tok_mark_ptr(fn, e->argops[j]);
                }
            }
        }
        if (changed) total = 1;
        if (!changed) break;
    }
    return total;
}

static void translate_function(FnState *fs, SB *funcs, Fn *prefn) {
    Fn fn = *prefn;
    fn.tmpn = 0;
    SB body = {0};
    int cur_block = 0;
    int have_start = 0;
    for (int i = 0; i < fs->nev; i++) {
        Ev *e = &fs->ev[i];
        switch (e->kind) {
        case EV_START:
            sb_puts(&body, "B0:\n");
            have_start = 1;
            cur_block = 0;
            break;
        case EV_LABEL:
            sb_printf(&body, "B_L%d:\n", e->label);
            cur_block = e->label + 1;
            break;
        case EV_JMP:
            sb_printf(&body, "  store i32 %d, ptr %%__pred, align 4\n", cur_block);
            sb_printf(&body, "  br label %%B_L%d\n", e->l1);
            break;
        case EV_JNZ: {
            char cond[160];
            snprintf(cond, sizeof(cond), "%s", e->ops[0]);
            char ccls = operand_int_cls(&fn, cond);
            int u = fn.tmpn++;
            char condval[256];
            if (ccls == 's' || ccls == 'd') {
                char hx[32];
                fp_const(ccls, 0.0, hx, sizeof(hx));
                load_op_fp(&body, &fn, ccls, cond, condval, sizeof(condval));
                sb_printf(&body, "  %%u%d = fcmp une %s %s, %s\n", u, llty(ccls), condval, hx);
            } else {
                load_op_int(&body, &fn, ccls, cond, condval, sizeof(condval));
                sb_printf(&body, "  %%u%d = icmp ne %s %s, 0\n", u, llty(ccls), condval);
            }
            sb_printf(&body, "  store i32 %d, ptr %%__pred, align 4\n", cur_block);
            sb_printf(&body, "  br i1 %%u%d, label %%B_L%d, label %%B_L%d\n", u, e->l1, e->l2);
            break;
        }
        case EV_HLT:
            sb_puts(&body, "  unreachable\n");
            break;
        case EV_RET: {
            if (fs->retcls == 0) {
                sb_puts(&body, "  ret void\n");
            } else if (fs->retcls == 'l' && func_ret_ptr(&g_ctx, fs->name)) {
                char val[256];
                load_l_ptr(&body, &fn, e->ops[0], val, sizeof(val));
                sb_printf(&body, "  ret ptr %s\n", val);
            } else {
                char val[256];
                if (fs->retcls == 's' || fs->retcls == 'd')
                    load_op_fp(&body, &fn, fs->retcls, e->ops[0], val, sizeof(val));
                else
                    load_op_int(&body, &fn, fs->retcls, e->ops[0], val, sizeof(val));
                sb_printf(&body, "  ret %s %s\n", llty(fs->retcls), val);
            }
            break;
        }
        case EV_ASSIGN: {
            char destnm[128];
            strip_percent(e->dest, destnm, sizeof(destnm));
            if (strcmp(e->mnem, "alloc8") == 0) break;
            if (strcmp(e->mnem, "phi") == 0) { emit_phi_ev(&body, &fn, e); break; }
            char p[1024];
            ev_ops_join(e, p, sizeof(p));
            if (strncmp(e->mnem, "load", 4) == 0) {
                emit_load(&body, &fn, destnm, e->cls, e->mnem, p);
            } else if (emit_conversion(&body, &fn, destnm, e->cls, e->mnem, p)) {
            } else {
                char rest[1100];
                snprintf(rest, sizeof(rest), "%s %s", e->mnem, p);
                if (!emit_assign_op(&body, &fn, destnm, e->cls, rest))
                    fprintf(stderr, "rapidc: llvm emitter: unsupported op %s\n", e->mnem);
            }
            break;
        }
        case EV_STORE: {
            char p[400];
            snprintf(p, sizeof(p), "%s, %s", e->ops[0], e->ops[1]);
            emit_store(&body, &fn, e->mnem, p);
            break;
        }
        case EV_CALL: {
            char p[4096];
            size_t used = 0;
            used += (size_t)snprintf(p + used, sizeof(p) - used, "%s(", e->callee);
            for (int j = 0; j < e->nargs && used < sizeof(p) - 64; j++) {
                if (j) used += (size_t)snprintf(p + used, sizeof(p) - used, ", ");
                used += (size_t)snprintf(p + used, sizeof(p) - used, "%c %s", e->argcls[j], e->argops[j]);
            }
            if (e->variadic && used < sizeof(p) - 8)
                used += (size_t)snprintf(p + used, sizeof(p) - used, "%s...", e->nargs ? ", " : "");
            snprintf(p + used, sizeof(p) - used, ")");
            char cdest[128];
            strip_percent(e->dest, cdest, sizeof(cdest));
            emit_call(&body, &fn, e->dest[0] ? cdest : NULL, e->cls, p, e->asm_modifiers);
            break;
        }
        default: break;
        }
    }
    if (!have_start) sb_puts(&body, "B0:\n");
    char sref[300];
    sym_ref(sref, sizeof(sref), fs->name);
    const char *rty = "void";
    char rtybuf[16];
    if (fs->retcls == 'l' && func_ret_ptr(&g_ctx, fs->name)) { strcpy(rtybuf, "ptr"); rty = rtybuf; }
    else if (fs->retcls != 0) { snprintf(rtybuf, sizeof(rtybuf), "%s", llty(fs->retcls)); rty = rtybuf; }
    SB fh = {0};
    sb_printf(&fh, "define %s %s(", rty, sref);
    for (int i = 0; i < fs->nparams; i++) {
        if (i) sb_puts(&fh, ", ");
        int pp = (fs->pcls[i] == 'l' && func_param_isptr(&g_ctx, fs->name, i));
        sb_printf(&fh, "%s %%p_%s", pp ? "ptr" : llty(fs->pcls[i]), fs->pslots[i]);
    }
    sb_puts(&fh, ") {\nentry:\n");
    sb_puts(&fh, "  %__pred = alloca i32, align 4\n");
    for (int i = 0; i < fn.nvars; i++) {
        Var *v = &fn.vars[i];
        if (v->alloc)
            sb_printf(&fh, "  %%A_%s = alloca i8, i64 %lld, align 8\n", v->name, (long long)v->alloc);
        else if (v->isptr)
            sb_printf(&fh, "  %%A_%s = alloca ptr, align 8\n", v->name);
        else if (v->cls == 's')
            sb_printf(&fh, "  %%A_%s = alloca float, align 4\n", v->name);
        else if (v->cls == 'd')
            sb_printf(&fh, "  %%A_%s = alloca double, align 8\n", v->name);
        else if (v->cls == 'w')
            sb_printf(&fh, "  %%A_%s = alloca i32, align 4\n", v->name);
        else if (v->cls >= 'A' && v->cls <= 'H')
            sb_printf(&fh, "  %%A_%s = alloca %s, align %d\n", v->name, llty(v->cls), align_of(v->cls));
        else
            sb_printf(&fh, "  %%A_%s = alloca i64, align 8\n", v->name);
    }
    for (int i = 0; i < fs->nparams; i++) {
        int pp = (fs->pcls[i] == 'l' && func_param_isptr(&g_ctx, fs->name, i));
        sb_printf(&fh, "  store %s %%p_%s, ptr %%A_%s, align %d\n",
                  pp ? "ptr" : llty(fs->pcls[i]), fs->pslots[i], fs->pslots[i], align_of(fs->pcls[i]));
    }
    sb_puts(&fh, "  br label %B0\n");
    sb_puts(&fh, body.buf ? body.buf : "");
    sb_puts(&fh, "}\n\n");
    sb_puts(funcs, fh.buf);
    free(fh.buf);
    free(body.buf);
    free(fn.vars);
}

/* ---- module lifecycle ------------------------------------------- */
void ll_init(const char *runtime_ll_path) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(&g_fs, 0, sizeof(g_fs));
    free(g_fpi); g_fpi = NULL; g_nfpi = g_cfpi = 0;
    g_globals_sb.len = g_globals_sb.cap = 0;
    g_globals_sb.buf = NULL;
    g_funcs_sb.len = g_funcs_sb.cap = 0;
    g_funcs_sb.buf = NULL;
    g_rt_path = runtime_ll_path && *runtime_ll_path ? runtime_ll_path : NULL;
    if (g_rt_path) {
        parse_runtime_ir(&g_ctx, g_rt_path);
        int nl = 0;
        char **ls = read_lines(g_rt_path, &nl);
        for (int i = 0; ls && i < nl; i++) {
            char *raw = strdup(ls[i]);
            char *T = trim_inplace(raw);
            if (T[0] == '@') {
                char nm[160];
                parse_at_name(T, nm, sizeof(nm));
                if (*nm) ns_add(&g_rt_at_names, nm);
            }
            free(raw);
        }
        for (int i = 0; ls && i < nl; i++) free(ls[i]);
        free(ls);
    }
    g_inited = 1;
}

void ll_register_func(const char *name, char retcls, int nparams, const char *pcls_str) {
    (void)nparams; (void)pcls_str; (void)retcls;
    ns_add(&g_ctx.defined_funcs, name);
}

void ll_func_begin(const char *name, char retcls, int export_, int nparams,
                   const char *pcls, const char *const *pslots) {
    if (!g_inited) ll_init(NULL);
    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.open = 1;
    snprintf(g_fs.name, sizeof(g_fs.name), "%s", name);
    g_fs.retcls = retcls;
    g_fs.export_ = export_;
    g_fs.nparams = nparams > 24 ? 24 : nparams;
    for (int i = 0; i < g_fs.nparams; i++) {
        g_fs.pcls[i] = pcls[i];
        snprintf(g_fs.pslots[i], sizeof(g_fs.pslots[i]), "%s", pslots[i]);
    }
    ns_add(&g_ctx.defined_funcs, name);
    ns_add(&g_defined_funcs, name);
}
void ll_func_start(void) { fs_add(&g_fs, EV_START); }
void ll_func_end(void) {
    if (!g_fs.open) return;
    if (g_npending == g_cpending) {
        g_cpending = g_cpending ? g_cpending * 2 : 16;
        g_pending = realloc(g_pending, (size_t)g_cpending * sizeof(FnState));
    }
    g_pending[g_npending++] = g_fs;
    memset(&g_fs, 0, sizeof(g_fs));
}

static void translate_pending(void) {
    int n = g_npending;
    if (!n) return;
    Fn *fns = calloc((size_t)n, sizeof(Fn));
    g_nfpi = 0;
    for (int i = 0; i < n; i++) {
        FnState *fs = &g_pending[i];
        if (g_nfpi == g_cfpi) {
            g_cfpi = g_cfpi ? g_cfpi * 2 : 16;
            g_fpi = realloc(g_fpi, (size_t)g_cfpi * sizeof(FnPtrInfo));
        }
        FnPtrInfo *fi = &g_fpi[g_nfpi++];
        memset(fi, 0, sizeof(*fi));
        snprintf(fi->name, sizeof(fi->name), "%s", fs->name);
        fi->retcls = fs->retcls;
        fi->nparams = fs->nparams;
        for (int j = 0; j < fs->nparams && j < 24; j++) fi->pcls[j] = fs->pcls[j];
        fn_prepass(&fns[i], fs);
    }
    for (int iter = 0; iter < 32; iter++) {
        int changed = 0;
        for (int i = 0; i < n; i++) changed |= infer_ptr_kinds(&fns[i], &g_pending[i]);
        for (int i = 0; i < n; i++) {
            Fn *fn = &fns[i];
            FnState *fs = &g_pending[i];
            FnPtrInfo *fi = &g_fpi[i];
            for (int j = 0; j < fs->nparams; j++) {
                if (fs->pcls[j] == 'l') {
                    Var *pv = var_find(fn, fs->pslots[j]);
                    if (fi->paramptr[j] && pv && !pv->alloc && !pv->isptr) { pv->isptr = 1; changed = 1; }
                    else if (pv && pv->isptr && !fi->paramptr[j]) { fi->paramptr[j] = 1; changed = 1; }
                }
            }
            for (int k = 0; k < fs->nev; k++) {
                Ev *e = &fs->ev[k];
                if (e->kind == EV_RET && fs->retcls == 'l' && e->nops >= 1) {
                    if (fi->retptr) changed |= tok_mark_ptr(fn, e->ops[0]);
                    if (tok_is_ptr(fn, e->ops[0]) && !fi->retptr) { fi->retptr = 1; changed = 1; }
                } else if (e->kind == EV_CALL) {
                    if (e->callee[0] == '%') changed |= tok_mark_ptr(fn, e->callee);
                    if (e->callee[0] == '$') {
                        char cn[160];
                        snprintf(cn, sizeof(cn), "%s", e->callee + 1);
                        if (!sig_find(&g_ctx, cn)) {
                            FnPtrInfo *cf = fpi_find(cn);
                            if (cf) {
                                if (e->dest[0] && e->cls == 'l' && cf->retcls == 'l') {
                                    if (cf->retptr) changed |= tok_mark_ptr(fn, e->dest);
                                    else {
                                        char dn[128];
                                        strip_percent(e->dest, dn, sizeof(dn));
                                        Var *dv = var_find(fn, dn);
                                        if (dv && dv->isptr) { cf->retptr = 1; changed = 1; }
                                    }
                                }
                                for (int j = 0; j < e->nargs && j < cf->nparams; j++) {
                                    if (e->argcls[j] == 'l' && cf->pcls[j] == 'l') {
                                        if (cf->paramptr[j]) changed |= tok_mark_ptr(fn, e->argops[j]);
                                        else if (tok_is_ptr(fn, e->argops[j])) { cf->paramptr[j] = 1; changed = 1; }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }
    for (int i = 0; i < n; i++) {
        FnState *fs = &g_pending[i];
        FnPtrInfo *fi = &g_fpi[i];
        for (int j = 0; j < fs->nparams; j++) {
            if (fs->pcls[j] == 'l' && fi->paramptr[j]) {
                Var *pv = var_find(&fns[i], fs->pslots[j]);
                if (pv && !pv->alloc) pv->isptr = 1;
            }
        }
        translate_function(fs, &g_funcs_sb, &fns[i]);
    }
    for (int i = 0; i < n; i++) free(g_pending[i].ev);
    free(g_pending); g_pending = NULL; g_npending = g_cpending = 0;
    free(fns);
}

void ll_label(int id) { Ev *e = fs_add(&g_fs, EV_LABEL); e->label = id; }
void ll_label_hlt(int id) {
    Ev *e = fs_add(&g_fs, EV_LABEL); e->label = id;
    fs_add(&g_fs, EV_HLT);
}
void ll_jmp(int id) { Ev *e = fs_add(&g_fs, EV_JMP); e->l1 = id; }
void ll_jnz(const char *cond, int tl, int fl) {
    Ev *e = fs_add(&g_fs, EV_JNZ);
    e->l1 = tl; e->l2 = fl; e->nops = 1;
    snprintf(e->ops[0], sizeof(e->ops[0]), "%s", cond);
}
void ll_hlt(void) { fs_add(&g_fs, EV_HLT); }
void ll_ret(char cls, const char *op) {
    Ev *e = fs_add(&g_fs, EV_RET);
    e->cls = cls;
    if (op) {
        e->nops = 1;
        snprintf(e->ops[0], sizeof(e->ops[0]), "%s", op);
    }
}
void ll_assign(const char *dest, char cls, const char *mnem, int nops, ...) {
    Ev *e = fs_add(&g_fs, EV_ASSIGN);
    snprintf(e->dest, sizeof(e->dest), "%s", dest ? dest : "");
    e->cls = cls;
    snprintf(e->mnem, sizeof(e->mnem), "%s", mnem);
    va_list ap;
    va_start(ap, nops);
    for (int i = 0; i < nops && i < 48; i++) {
        const char *o = va_arg(ap, const char *);
        snprintf(e->ops[i], sizeof(e->ops[i]), "%s", o ? o : "0");
    }
    va_end(ap);
    e->nops = nops < 48 ? nops : 48;
}
void ll_store(const char *mnem, const char *src, const char *addr) {
    Ev *e = fs_add(&g_fs, EV_STORE);
    snprintf(e->mnem, sizeof(e->mnem), "%s", mnem);
    e->nops = 2;
    snprintf(e->ops[0], sizeof(e->ops[0]), "%s", src ? src : "0");
    snprintf(e->ops[1], sizeof(e->ops[1]), "%s", addr ? addr : "0");
}
void ll_call_begin(const char *dest, char retcls, const char *callee) {
    Ev *e = fs_add(&g_fs, EV_CALL);
    snprintf(e->dest, sizeof(e->dest), "%s", dest ? dest : "");
    e->cls = retcls;
    snprintf(e->callee, sizeof(e->callee), "%s", callee);
    e->nargs = 0; e->variadic = 0; e->asm_modifiers = g_call_asm_modifiers;
    g_fs.in_call = 1;
}
void ll_call_arg(char cls, const char *val) {
    if (!g_fs.nev || g_fs.ev[g_fs.nev - 1].kind != EV_CALL) return;
    Ev *e = &g_fs.ev[g_fs.nev - 1];
    if (e->nargs >= 24) return;
    e->argcls[e->nargs] = cls;
    snprintf(e->argops[e->nargs], sizeof(e->argops[e->nargs]), "%s", val ? val : "0");
    e->nargs++;
}
void ll_call_variadic(void) {
    if (!g_fs.nev || g_fs.ev[g_fs.nev - 1].kind != EV_CALL) return;
    g_fs.ev[g_fs.nev - 1].variadic = 1;
}
void ll_call_end(void) { g_fs.in_call = 0; g_call_asm_modifiers = 0; }

/* ---- global data builder ---------------------------------------- */
static struct {
    int active;
    char name[160];
    int align;
    int export_;
    unsigned char bytes[65536];
    int nbytes;
    int has_ptr;
    char ptrs[256][160];
    int nptrs;
} g_g;
void ll_gbegin(const char *name, int align, int export_) {
    memset(&g_g, 0, sizeof(g_g));
    g_g.active = 1;
    snprintf(g_g.name, sizeof(g_g.name), "%s", name);
    g_g.align = align;
    g_g.export_ = export_;
    ns_add(&g_data_names, name);
}
void ll_gbytes(const char *s, int len, int nul) {
    for (int i = 0; i < len && g_g.nbytes < (int)sizeof(g_g.bytes); i++)
        g_g.bytes[g_g.nbytes++] = (unsigned char)s[i];
    if (nul && g_g.nbytes < (int)sizeof(g_g.bytes)) g_g.bytes[g_g.nbytes++] = 0;
}
void ll_gint(int bits, long long v) {
    int nb = bits / 8;
    unsigned long long u = (unsigned long long)v;
    for (int i = 0; i < nb; i++)
        if (g_g.nbytes < (int)sizeof(g_g.bytes)) g_g.bytes[g_g.nbytes++] = (unsigned char)((u >> (8 * i)) & 0xff);
}
void ll_gfloat(double v) {
    float f = (float)v;
    unsigned int u;
    memcpy(&u, &f, 4);
    for (int i = 0; i < 4; i++)
        if (g_g.nbytes < (int)sizeof(g_g.bytes)) g_g.bytes[g_g.nbytes++] = (unsigned char)((u >> (8 * i)) & 0xff);
}
void ll_gdouble(double v) {
    unsigned long long u;
    memcpy(&u, &v, 8);
    for (int i = 0; i < 8; i++)
        if (g_g.nbytes < (int)sizeof(g_g.bytes)) g_g.bytes[g_g.nbytes++] = (unsigned char)((u >> (8 * i)) & 0xff);
}
void ll_gzero(rc_i64 n) {
    for (rc_i64 i = 0; i < n && g_g.nbytes < (int)sizeof(g_g.bytes); i++) g_g.bytes[g_g.nbytes++] = 0;
}
void ll_gsym(const char *name) {
    g_g.has_ptr = 1;
    if (g_g.nptrs < 256) snprintf(g_g.ptrs[g_g.nptrs++], 160, "%s", name);
}
void ll_gptr_zero(void) {
    g_g.has_ptr = 1;
    if (g_g.nptrs < 256) g_g.ptrs[g_g.nptrs++][0] = 0;
}
void ll_gend(void) {
    if (!g_g.active) return;
    SB *o = &g_globals_sb;
    char sref[300];
    sym_ref(sref, sizeof(sref), g_g.name);
    int align = g_g.align > 0 ? g_g.align : 8;
    if (g_g.has_ptr) {
        sb_printf(o, "%s = global [%d x ptr] [", sref, g_g.nptrs);
        for (int i = 0; i < g_g.nptrs; i++) {
            if (i) sb_puts(o, ", ");
            if (g_g.ptrs[i][0]) {
                char pr[300];
                sym_ref(pr, sizeof(pr), g_g.ptrs[i]);
                sb_printf(o, "ptr %s", pr);
            } else sb_puts(o, "ptr null");
        }
        sb_printf(o, "], align %d\n", align);
    } else {
        int n = g_g.nbytes > 0 ? g_g.nbytes : 1;
        if (g_g.nbytes == 0) g_g.bytes[0] = 0;
        int allzero = 1;
        for (int i = 0; i < g_g.nbytes; i++) if (g_g.bytes[i]) { allzero = 0; break; }
        if (allzero) {
            sb_printf(o, "%s = global [%d x i8] zeroinitializer, align %d\n", sref, n, align);
        } else {
            sb_printf(o, "%s = global [%d x i8] c\"", sref, n);
            for (int i = 0; i < g_g.nbytes; i++) {
                unsigned char c = g_g.bytes[i];
                if (c >= 32 && c < 127 && c != '"' && c != '\\') sb_printf(o, "%c", c);
                else sb_printf(o, "\\%02X", c);
            }
            sb_printf(o, "\", align %d\n", align);
        }
    }
    memset(&g_g, 0, sizeof(g_g));
}

/* ---- finish module ---------------------------------------------- */
void ll_finish(const char *out_path) {
    translate_pending();
    SB out = {0};
    sb_puts(&out, "; Generated by rapidc LLVM backend (direct codegen)\n");
#if defined(_WIN32)
    sb_puts(&out, "target datalayout = \"e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n");
    sb_puts(&out, "target triple = \"x86_64-pc-windows-gnu\"\n\n");
#else
    sb_puts(&out, "target datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n");
    sb_puts(&out, "target triple = \"x86_64-pc-linux-gnu\"\n\n");
#endif
    if (g_globals_sb.len) sb_puts(&out, g_globals_sb.buf);
    sb_puts(&out, "\n");
    if (g_funcs_sb.len) sb_puts(&out, g_funcs_sb.buf);

    for (int i = 0; i < g_ctx.ext_globals.n; i++) {
        const char *nm = g_ctx.ext_globals.v[i];
        if (ns_has(&g_data_names, nm)) continue;
        if (ns_has(&g_defined_funcs, nm) || ns_has(&g_ctx.defined_funcs, nm)) continue;
        if (ns_has(&g_ctx.rt_def_globals, nm) || ns_has(&g_rt_at_names, nm)) continue;
        char sref[300];
        sym_ref(sref, sizeof(sref), nm);
        sb_printf(&out, "%s = external global i64\n", sref);
    }
    for (int i = 0; i < g_ctx.next_fns; i++) {
        ExtFn *ef = &g_ctx.ext_fns[i];
        if (ns_has(&g_defined_funcs, ef->name) || ns_has(&g_ctx.defined_funcs, ef->name)) continue;
        if (sig_find(&g_ctx, ef->name)) continue;
        if (ns_has(&g_rt_at_names, ef->name)) continue;
        char sref[300];
        sym_ref(sref, sizeof(sref), ef->name);
        char rty[16];
        if (ef->retcls == 0) strcpy(rty, "void"); else snprintf(rty, sizeof(rty), "%s", llty(ef->retcls));
        sb_printf(&out, "declare %s %s(", rty, sref);
        if (ef->variadic) {
            if (ef->nargs > 0) sb_printf(&out, "%s, ...", llty(ef->argcls[0]));
            else sb_puts(&out, "...");
        } else {
            for (int j = 0; j < ef->nargs; j++) {
                if (j) sb_puts(&out, ", ");
                sb_puts(&out, llty(ef->argcls[j]));
            }
        }
        sb_puts(&out, ")\n");
    }
    for (int i = 0; i < g_ctx.nsigs; i++) {
        SigFn *s = &g_ctx.sigs[i];
        if (!s->used || s->defined) continue;
        if (ns_has(&g_defined_funcs, s->name)) continue;
        char sref[300];
        sym_ref(sref, sizeof(sref), s->name);
        sb_printf(&out, "declare %s %s(", s->retty, sref);
        for (int j = 0; j < s->nparams; j++) {
            if (j) sb_puts(&out, ", ");
            sb_puts(&out, s->paramty[j]);
        }
        if (s->variadic) sb_puts(&out, s->nparams ? ", ..." : "...");
        sb_puts(&out, ")\n");
    }

    for (int i = 0; i < g_data_names.n; i++) ns_add(&g_ctx.prog_syms, g_data_names.v[i]);
    for (int i = 0; i < g_defined_funcs.n; i++) ns_add(&g_ctx.prog_syms, g_defined_funcs.v[i]);
    for (int i = 0; i < g_ctx.ext_globals.n; i++) ns_add(&g_ctx.prog_syms, g_ctx.ext_globals.v[i]);
    for (int i = 0; i < g_ctx.next_fns; i++) ns_add(&g_ctx.prog_syms, g_ctx.ext_fns[i].name);
    for (int i = 0; i < g_ctx.nsigs; i++)
        if (g_ctx.sigs[i].used && !g_ctx.sigs[i].defined) ns_add(&g_ctx.prog_syms, g_ctx.sigs[i].name);

    if (g_rt_path) append_runtime_ir(&g_ctx, &out, g_rt_path);

    FILE *f = fopen(out_path, "w");
    if (!f) {
        fprintf(stderr, "rapidc: llvm emitter: cannot write %s\n", out_path);
        free(out.buf);
        return;
    }
    fwrite(out.buf, 1, out.len, f);
    fclose(f);
    free(out.buf);
}

