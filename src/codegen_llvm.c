#include "codegen.h"
#include "llvmgen.h"
#include "diag.h"
#include "var_struct_map.h"
#include "rapidc_limits.h"
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include <limits.h>

/* 64-bit sayilari LLVM IR metnine yazmak icin (Windows'ta long 32 bittir). */
#define LL_STRF_I64(v) ll_strf("%lld", (long long)(v))

/* Sorun-5 fix: bu limitler artik limits.h'ta TEK yerde tanimli; buradaki
   isimler (semantic.c'deki karsiliklariyla birebir ayni ad degil, ama ayni
   anlama gelen MAX_VARS/MAX_LOCALS gibi) geriye donuk uyumluluk icin
   korunuyor, sadece kaynaklari degisti -- cagri yerlerinin hicbiri
   degismedi. */
#define MAX_LOCALS RAPIDC_MAX_LOCALS_PER_FUNC
#define MAX_STRINGS RAPIDC_MAX_STRINGS
#define MAX_FUNCS RAPIDC_MAX_FUNCS

/* A local variable. Arrays are kept as a pointer (QBE temp) to a stack block
   allocated with `alloc8`; everything else (int/bool/string) is a plain QBE
   `l`-typed temp holding the value directly (strings are pointers to the
   data segment / to a copy, ints/bools are the raw 64-bit value).
   For variables that have their address taken (&x), we allocate them on the
   stack and access via load/store. */
typedef struct {
    char **names;
    TypeKind *types;
    TypeKind *elem_types; /* M26 */
    TypeKind *elem_elem_types; /* M32 */
    TypeKind *elem_elem_elem_types; /* T*** */
    char **elem_struct_names;
    int *array_len;
    int *addr_taken;
    int has_addr_of; /* 1 if any &expr appears in this function */
    /* A1 (bellek modeli): liste yerel degiskeni bu noktada bize aitse 1.
       Sahiplik yalnizca bildirimde ve ayni blok derinligindeki atamada
       degisir; bu yuzden her program noktasinda yoldan bagimsizdir. */
    int *owned;
    /* A1: degiskenin bildirildigi blok derinligi (tasima icin kontrol). */
    int *decl_depth;
    /* A2/D2: bu sahibin acik gorunum (view) sayisi. Gorunumu olan sahip tasinamaz. */
    int *views;
    int count;
    int cap;
} LocalTable;

/* Function signature info the codegen needs about *other* functions when
   emitting a call (arity + whether it returns void, for QBE call syntax). */
typedef struct {
    char *name;
    TypeKind ret_type;
    TypeKind ret_elem_type; /* M26: pointee type when ret_type == TYPE_PTR */
    TypeKind ret_elem_elem_type; /* M32: pointee of the pointee, valid only when ret_elem_type == TYPE_PTR */
    TypeKind ret_elem_elem_elem_type; /* T*** */
    const char *ret_elem_struct_name; /* T4 */
    int param_count;
    int is_extern;   /* M27: call the bare symbol ($name, no $f_ mangling), no definition to emit */
    int is_variadic; /* M27: append a trailing `...` marker to the call site */
    int inline_len;  /* M69: 1 ise govdesi yalnizca `return rapidc_list_len/rapidc_blist_len(p);`
                        olan len overload'u; cagri yerinde loadl ile satirlanir. */
    int addr_taken;  /* M69: fonksiyon degeri olarak kullanildi; yalnizca bunlar icin
                        __clos gecis fonksiyonu uretilir (gereksiz std kodu linkte kalmasin). */
} FuncInfo;

static FILE *out;
static int tmp_counter;
static int label_counter;
static int g_freestanding; /* --freestanding: io::out printf yerine runtime yardimcilari */
static int g_reclaim = 1;  /* M74: nesil etiketli geri kazanim varsayilan bellek modeli */
static int had_fmt_int;    /* whether we need the "%ld\n" format string */
static int had_fmt_uint;   /* uint64 icin "%lu\n" format dizgisi */
static int had_fmt_str;    /* whether we need the "%s\n" format string */
static int had_fmt_byte;   /* whether we need the "%c\n" format string */
static int had_fmt_double; /* M25: whether we need the "%g\n" format string */

static char *g_strings[MAX_STRINGS];
static int g_string_count;

static FuncInfo **g_funcs = NULL;
static int g_funcs_cap = 0;
static int g_func_count;

#define MAX_LOOP_DEPTH RAPIDC_MAX_LOOP_DEPTH
static int loop_continue_label[MAX_LOOP_DEPTH]; /* label to jump to on `continue` */
static int loop_break_label[MAX_LOOP_DEPTH];    /* label to jump to on `break` (also used for switch) */

/* ---- A1: bellek modeli (liste sahipligi) durumu ---- */
#define MAX_BLOCK_DEPTH 256
static Stmt *g_block_stack[MAX_BLOCK_DEPTH]; /* acik bloklar (dis -> ic) */
static int g_block_depth = 0;
static int loop_block_depth[MAX_LOOP_DEPTH]; /* dongu girisindeki blok derinligi */
static LocalTable *g_cur_lt = NULL;          /* su an uretilen fonksiyonun tablosu */
static int g_fn_nparams = 0;
/* Her yerel ismin metindeki SON referansi (EXPR_IDENT ise o dugum, yalnizca
   isim geciyorsa NULL). Tasima ancak son referans ise yapilir. */
#define LR_CAP (MAX_LOCALS * 8)
static char *lr_name[LR_CAP];
static Expr *lr_expr[LR_CAP];
static int lr_count = 0;
static int lr_overflow = 0;

/* ---- A2/D2 ---- */
static Expr *g_stmt_top = NULL; /* deyimin dogrudan degeri: tuketilir, serbest birakilmaz */
static int g_force_slice_copy = 0; /* return baglaminda liste->dilim derin kopya */
static int param_mutated(Stmt *body, const char *name);
static int is_list_type(TypeKind t) { return t == TYPE_INT_LIST || t == TYPE_INT32_LIST || t == TYPE_INT64_LIST || t == TYPE_UINT8_LIST || t == TYPE_BYTE_LIST || t == TYPE_BOOL_LIST || t == TYPE_FLOAT_LIST || t == TYPE_DOUBLE_LIST || t == TYPE_STRING_LIST || t == TYPE_STRUCT_LIST; }
static const char *list_free_fn(TypeKind t) {
    if (t == TYPE_BYTE_LIST || t == TYPE_BOOL_LIST) return "rapidc_blist_free";
    if (t == TYPE_STRING_LIST) return "rapidc_slist_free";
    if (t == TYPE_STRUCT_LIST) return "rapidc_glist_free";
    return "rapidc_list_free";
}
static const char *list_copy_fn(TypeKind t) {
    if (t == TYPE_BYTE_LIST || t == TYPE_BOOL_LIST) return "rapidc_blist_copy";
    if (t == TYPE_STRING_LIST) return "rapidc_slist_copy";
    if (t == TYPE_STRUCT_LIST) return "rapidc_glist_copy";
    return "rapidc_list_copy";
}
static TypeKind list_elem_type(TypeKind t) {
    if (t == TYPE_FLOAT_LIST) return TYPE_FLOAT;
    if (t == TYPE_DOUBLE_LIST) return TYPE_DOUBLE;
    if (t == TYPE_STRING_LIST) return TYPE_STRING;
    if (t == TYPE_STRUCT_LIST) return TYPE_STRUCT;
    if (t == TYPE_BYTE_LIST) return TYPE_BYTE;
    if (t == TYPE_BOOL_LIST) return TYPE_BOOL;
    return TYPE_INT;
}

/* errname(...) statik (rapidc_errname tablosu) bir string dondurur: sahiplik
   kurallarinin disinda, asla serbest birakilmaz; sonucu kopyalanir. */
static int is_static_str_call(Expr *e) {
    return e->kind == EXPR_CALL && e->name && strcmp(e->name, "errname") == 0;
}

/* Extern (C) cagri: sonucu sahiplik bilinmez (memcpy/memset/strcpy gibi
   argumani geri dondurebilir). Sonucu atilan bir extern string cagrisi
   serbest birakilmaz: sizinti olabilir ama bellek bozulmaz. */
static int is_extern_call(Expr *e);

static Stmt *g_fn_body = NULL;  /* D2 gorunum kararlari icin fonksiyon govdesi */
#define STMT_TMP_CAP 64
static char *g_stmt_tmp_name[STMT_TMP_CAP]; /* deyim icindeki sahipsiz liste sonuclari */
static TypeKind g_stmt_tmp_type[STMT_TMP_CAP];
static char *g_stmt_tmp_sname[STMT_TMP_CAP]; /* yapi gecicileri icin tanim adi */
static int g_stmt_tmp_n = 0;
static int g_stmt_base = 0;
static int g_take_kind = 0;     /* list_take son karari: 0 taze, 1 tasima, 2 kopya, 3 gorunum */
static int loop_is_for_in[MAX_LOOP_DEPTH];      /* 1 if this loop level is a for-in (continue must also bump the hidden index) */
static int loop_for_in_idx_tmp[MAX_LOOP_DEPTH]; /* hidden index temp number, for for-in levels */
static int loop_depth = 0;

/* defer: blok kapsamina gore kayitli ifadeler; cikista ters sirada uretilir. */
#define MAX_DEFERS 128
typedef struct { Stmt *body; int block_depth; } DeferEntry;
static DeferEntry g_defers[MAX_DEFERS];
static int g_defer_n = 0;
static int gen_block(LocalTable *lt, Stmt *body);
static void emit_all_defers(void);
static void emit_defers_block(int base);
static void emit_defers_depth_gt(int depth);

static int new_tmp(void) {
    return tmp_counter++;
}

/* BUG-4 fix: string-concat memory leak. Each `a + b` on strings lowers to a
   $rapidc_strcat call that malloc's a fresh heap string (see runtime.c). In
   a chain like `a + b + c`, the intermediate `a + b` result is consumed
   only by the outer concat and then never named by any variable, so the
   user has no handle to free() it -- it was leaked by construction,
   independent of what the user's source does. `for (...) { s = s + x; }`
   style loops compound this into unbounded heap growth.

   Fix: record the temp number of every strcat result produced while
   generating a single statement's expression(s). At the end of that
   statement, free every recorded temp except the one actually holding the
   statement's final/stored value (that one is either bound to a variable
   the user owns and can free() themselves, or is itself being returned/
   stored and must survive). This mirrors what a human would do by hand if
   they manually introduced a temp variable for every intermediate
   concatenation and freed all but the last. */
#define MAX_STRCAT_TMPS RAPIDC_MAX_STRCAT_TMPS
static int g_strcat_tmps[MAX_STRCAT_TMPS];
static int g_strcat_tmp_count = 0;

static void strcat_tmp_reset(void) {
    g_strcat_tmp_count = 0;
}

static void strcat_tmp_record(int t) {
    /* Past the cap we simply stop tracking further temps in this one
       statement -- an expression concatenating 256+ strings is already an
       extreme outlier, and failing to free a few extra intermediates in
       that case is no worse than the pre-fix behavior for all of them. */
    if (g_strcat_tmp_count < MAX_STRCAT_TMPS) {
        g_strcat_tmps[g_strcat_tmp_count++] = t;
    }
}

/* Parses "%tN" -> N, or -1 if buf isn't exactly a bare temp reference (e.g.
   a variable name, a global string label, or empty). Only bare temps can
   possibly be one of our tracked strcat results. */
static int tmp_num_from_buf(const char *buf) {
    if (!buf || buf[0] != '%' || buf[1] != 't') return -1;
    char *end;
    rc_i64 n = strtoll(buf + 2, &end, 10);
    if (end == buf + 2 || *end != '\0') return -1;
    return (int)n;
}

/* Frees every tracked strcat temp from the current statement except
   keep_buf (the temp actually holding the statement's surviving value, if
   any -- pass NULL/"" if nothing should be kept, e.g. a bare expression
   statement whose value is discarded entirely, in which case ALL tracked
   temps are freed since none of them escape the statement). Called once at
   the end of gen_stmt for every statement kind that can contain a string
   `+`. */
static void strcat_tmp_free_all_except(const char *keep_buf) {
    int keep = tmp_num_from_buf(keep_buf);
    for (int i = 0; i < g_strcat_tmp_count; i++) {
        if (g_strcat_tmps[i] == keep) continue;
        { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%%t%d", g_strcat_tmps[i])); ll_call_end(); }
    }
    strcat_tmp_reset();
}

static int new_label(void) {
    return label_counter++;
}

/* Ust duzey (global) degisken arama. Yerel tablo once denenir; yerel yoksa
   bu liste bakar. Semantic, yerel ile global ayni adi paylastirmadigi icin
   iki arama birbirini gizlemez. */
static Stmt *g_glob_list = NULL;
static Stmt *glob_find(const char *name) {
    for (Stmt *s = g_glob_list; s; s = s->next)
        if (strcmp(s->name, name) == 0) return s;
    return NULL;
}

static int local_find(LocalTable *lt, const char *name) {
    for (int i = 0; i < lt->count; i++) {
        if (strcmp(lt->names[i], name) == 0) return i;
    }
    return -1;
}

/* Set when codegen hits a hard limit it cannot recover from locally;
   codegen_emit() reports failure to the caller (main.c cleans up temp files)
   instead of scribbling past the end of a fixed-size table. */
static int g_codegen_error = 0;

/* Sorun-4 fix: previously every while/for/for-in/switch entry wrote
   loop_*_label[loop_depth] and incremented loop_depth with NO bounds
   check at all -- MAX_LOOP_DEPTH (32) levels of nesting silently
   overflowed these fixed arrays (stack corruption), unlike every other
   milestone limit in this file which already errors cleanly. Call this
   right before the loop_*_label[loop_depth] writes at each push site;
   mirrors the g_expr_depth / MAX_EXPR_DEPTH pattern above. Returns 1 if
   it's safe to proceed (array write to loop_depth is in-bounds), 0 if
   the limit was hit (caller must skip the write and not increment). */
static int loop_depth_push_ok(void) {
    if (loop_depth >= MAX_LOOP_DEPTH) {
        if (!g_codegen_error)
            fprintf(stderr, "rapidc: codegen: loops/switch nested too deeply (limit %d)\n", MAX_LOOP_DEPTH);
        g_codegen_error = 1;
        return 0;
    }
    return 1;
}

static void local_add(LocalTable *lt, char *name, TypeKind type, int array_len, TypeKind elem_type, TypeKind elem_elem_type, TypeKind elem_elem_elem_type) {
    /* LocalTable lives on gen_function()'s stack; an unchecked write past
       MAX_LOCALS is silent stack corruption, not just a wrong answer. */
    if (lt->count >= lt->cap) {
        int nc = lt->cap ? lt->cap*2 : 128;
        lt->names = realloc(lt->names, nc*sizeof(char*));
        lt->types = realloc(lt->types, nc*sizeof(TypeKind));
        lt->elem_types = realloc(lt->elem_types, nc*sizeof(TypeKind));
        lt->elem_elem_types = realloc(lt->elem_elem_types, nc*sizeof(TypeKind));
        lt->elem_elem_elem_types = realloc(lt->elem_elem_elem_types, nc*sizeof(TypeKind));
        lt->elem_struct_names = realloc(lt->elem_struct_names, nc*sizeof(char*));
        lt->array_len = realloc(lt->array_len, nc*sizeof(int));
        lt->addr_taken = realloc(lt->addr_taken, nc*sizeof(int));
        lt->owned = realloc(lt->owned, nc*sizeof(int));
        lt->decl_depth = realloc(lt->decl_depth, nc*sizeof(int));
        lt->views = realloc(lt->views, nc*sizeof(int));
        lt->cap = nc;
    }
    lt->types[lt->count] = type;
    lt->elem_types[lt->count] = elem_type; /* M26 */
    lt->elem_struct_names[lt->count] = NULL;
    lt->owned[lt->count] = 0;
    lt->views[lt->count] = 0;
    lt->decl_depth[lt->count] = g_block_depth;
    lt->elem_elem_types[lt->count] = elem_elem_type; /* M32 */
    lt->elem_elem_elem_types[lt->count] = elem_elem_elem_type; /* T*** */
    lt->array_len[lt->count] = array_len;
    lt->addr_taken[lt->count] = 0;
    lt->names[lt->count] = name;
    lt->count++;
}

/* Registers a string literal in the data segment (dedup by content) and
   returns its label index. */
static int string_intern(const char *s) {
    for (int i = 0; i < g_string_count; i++) {
        if (strcmp(g_strings[i], s) == 0) return i;
    }
    if (g_string_count >= MAX_STRINGS) {
        /* Onceden sinir kontrolu yoktu: 256'dan fazla FARKLI string literal
           g_strings[]'i tasirip rapidc'nin kendisini segfault ettiriyordu. */
        fprintf(stderr, "rapidc: too many distinct string literals (limit %d)\n", MAX_STRINGS);
        exit(1);
    }
    g_strings[g_string_count] = strdup(s);
    return g_string_count++;
}

static FuncInfo *func_info_find(const char *name) {
    for (int i = 0; i < g_func_count; i++) {
        if (strcmp(g_funcs[i]->name, name) == 0) return g_funcs[i];
    }
    return NULL;
}

static int is_extern_call(Expr *e) {
    if (e->kind != EXPR_CALL || !e->name) return 0;
    FuncInfo *fi = func_info_find(e->name);
    return fi && fi->is_extern;
}

/* M8: struct helpers. A struct-typed local is a pointer to a stack block
   (alloc8'd at declaration); %v_<name> holds that base pointer, and fields
   live at fixed byte offsets (8 bytes each, computed by struct_def_new).
   The var -> struct-name association is recorded by semantic.c via the
   var_struct_map so field accesses can be resolved here. */
static StructDef *struct_of_var(const char *var) {
    const char *sn = var_struct_map_get(var);
    return sn ? struct_find(sn) : NULL;
}

static Field *struct_field_find(StructDef *sd, const char *name) {
    if (!sd) return NULL;
    for (Field *f = sd->fields; f; f = f->next) {
        if (strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

/* BUG-02/BUG-03 fix: codegen's mirror of semantic.c's struct_def_of_expr —
   resolves the StructDef of any struct-typed expr (EXPR_IDENT via
   var_struct_map as struct_of_var already did, or EXPR_FIELD recursively
   via the field's own struct_name), not just a bare variable. Needed so
   offset lookups for a chained field (`o.inner.a`) know what struct
   `o.inner` is an instance of. */
/* A4: adi verilen bir fonksiyonun struct donus tipi (yoksa NULL). */
static const char *fn_ret_struct_name(const char *name) {
    for (Function *f = g_program.functions; f; f = f->next)
        if (strcmp(f->name, name) == 0)
            return (f->ret_type == TYPE_STRUCT) ? f->ret_struct_name : NULL;
    return NULL;
}
static const char *fn_ret_elem_struct_name(const char *name) {
    for (Function *f = g_program.functions; f; f = f->next)
        if (strcmp(f->name, name) == 0)
            return (f->ret_type == TYPE_SLICE || f->ret_type == TYPE_STRUCT_LIST) ? f->ret_elem_struct_name : NULL;
    return NULL;
}
static StructDef *struct_def_of_expr(Expr *e) {
    if (!e) return NULL;
    if (e->kind == EXPR_IDENT) return struct_of_var(e->name);
    if (e->kind == EXPR_CALL && e->name) {
        const char *rs = fn_ret_struct_name(e->name);
        if (rs) return struct_find(rs);
        const char *rsl = fn_ret_elem_struct_name(e->name);
        return rsl ? struct_find(rsl) : NULL;
    }
    if (e->kind == EXPR_FIELD) {
        StructDef *base_sd = struct_def_of_expr(e->lhs);
        Field *fd = struct_field_find(base_sd, e->name);
        if (fd && fd->type == TYPE_STRUCT && fd->struct_name) return struct_find(fd->struct_name);
        if (fd && fd->type == TYPE_PTR && fd->elem_type == TYPE_STRUCT && fd->elem_struct_name) return struct_find(fd->elem_struct_name);
        if (fd && fd->type == TYPE_SLICE && fd->elem_type == TYPE_STRUCT && fd->elem_struct_name) return struct_find(fd->elem_struct_name);
        if (fd && fd->type == TYPE_STRUCT_LIST && fd->elem_struct_name) return struct_find(fd->elem_struct_name);
        return NULL;
    }
    if (e->kind == EXPR_INDEX) {
        if (e->lhs && e->lhs->kind == EXPR_IDENT) {
            const char *sname = var_struct_map_get(e->lhs->name);
            return sname ? struct_find(sname) : NULL;
        }
        if (e->lhs && e->lhs->kind == EXPR_FIELD) {
            StructDef *base_sd = struct_def_of_expr(e->lhs->lhs);
            Field *fd = struct_field_find(base_sd, e->lhs->name);
            if (fd && fd->type == TYPE_SLICE && fd->elem_type == TYPE_STRUCT && fd->elem_struct_name)
                return struct_find(fd->elem_struct_name);
            if (fd && fd->type == TYPE_STRUCT_LIST && fd->elem_struct_name)
                return struct_find(fd->elem_struct_name);
        }
        if (e->lhs && e->lhs->kind == EXPR_CALL && e->lhs->name) {
            if (strcmp(e->lhs->name, "__list_struct_copy") == 0 && e->lhs->args) return struct_def_of_expr(e->lhs->args->expr);
            const char *rsl = fn_ret_elem_struct_name(e->lhs->name);
            if (rsl) return struct_find(rsl);
        }
        return NULL;
    }
    if (e->kind == EXPR_DEREF) {
        if (e->arg && e->arg->kind == EXPR_IDENT) {
            const char *sn = var_struct_map_get(e->arg->name);
            return sn ? struct_find(sn) : NULL;
        }
        if (e->arg && e->arg->kind == EXPR_FIELD) {
            StructDef *base_sd = struct_def_of_expr(e->arg->lhs);
            Field *fd = struct_field_find(base_sd, e->arg->name);
            if (fd && fd->type == TYPE_PTR && fd->elem_type == TYPE_STRUCT && fd->elem_struct_name) return struct_find(fd->elem_struct_name);
            if (fd && fd->type == TYPE_STRUCT && fd->struct_name) return struct_find(fd->struct_name);
        }
        return NULL;
    }
    if (e->kind == EXPR_ENUM_CTOR || e->kind == EXPR_ENUM_LITERAL) {
        EnumDef *ed = e->enum_name ? enum_find(e->enum_name) : NULL;
        return (ed && ed->is_data) ? struct_find(e->enum_name) : NULL;
    }
    return NULL;
}

/* Emits `storel <val>, <base + offset>` (base is a temp name like "%t5"). */
static void emit_store_at(const char *base, int offset, const char *val) {
    if (offset == 0) {
        ll_store("storel", ll_strf("%s", val), ll_strf("%s", base));
        return;
    }
    int a = new_tmp();
    ll_assign(ll_strf("%%t%d", a), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", offset));
    ll_store("storel", ll_strf("%s", val), ll_strf("%%t%d", a));
}

/* Alan tipine gore saklama: genislik (storeb/h/w/l) ya da float/double.
   Deger l-sinifindaysa alt-kelime saklama QBE tarafindan alt bayt kismini
   yazar; yani normalizasyon burada gerekmez. */
static void emit_store_typed(const char *base, int offset, TypeKind t, const char *val) {
    char addr[32];
    const char *a = base;
    if (offset != 0) {
        int x = new_tmp();
        ll_assign(ll_strf("%%t%d", x), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", offset));
        snprintf(addr, sizeof(addr), "%%t%d", x);
        a = addr;
    }
    const char *op = "storel";
    switch (t) {
        case TYPE_FLOAT:  op = "stores"; break;
        case TYPE_DOUBLE: op = "stored"; break;
        case TYPE_BOOL: case TYPE_BYTE: case TYPE_INT8: case TYPE_UINT8: op = "storeb"; break;
        case TYPE_INT16: case TYPE_UINT16: op = "storeh"; break;
        case TYPE_INT32: case TYPE_UINT32: op = "storew"; break;
        default: break;
    }
    ll_store(ll_strf("%s", op), ll_strf("%s", val), ll_strf("%s", a));
}

/* Alan tipine gore yukleme: alt-kelime yuklemeler isaretli/isaretsiz
   genislemeyle l'ye (ya da s/d'ye) getirilir; sonuc her zaman kanonik. */
static char *emit_load_typed_addr(const char *addr, TypeKind t, char *buf, size_t bufsz) {
    const char *op = "loadl";
    char cls = type_qbe_class(t);
    switch (t) {
        case TYPE_FLOAT:  op = "loads"; break;
        case TYPE_DOUBLE: op = "loadd"; break;
        case TYPE_BOOL: case TYPE_BYTE: case TYPE_UINT8: op = "loadub"; break;
        case TYPE_INT8:  op = "loadsb"; break;
        case TYPE_INT16: op = "loadsh"; break;
        case TYPE_UINT16: op = "loaduh"; break;
        case TYPE_INT32: op = "loadsw"; break;
        case TYPE_UINT32: op = "loaduw"; break;
        default: break;
    }
    int t1 = new_tmp();
    ll_assign(ll_strf("%%t%d", t1), (char)(cls), ll_strf("%s", op), 1, ll_strf("%s", addr));
    snprintf(buf, bufsz, "%%t%d", t1);
    return buf;
}

/* Struct'in tum alanlarini sifirlar (ic ice struct'lar dahil, ozyinelemeli). */
static void emit_struct_zero(StructDef *sd, const char *base) {
    for (Field *f = sd ? sd->fields : NULL; f; f = f->next) {
        if (f->type == TYPE_STRUCT) {
            StructDef *nsd = f->struct_name ? struct_find(f->struct_name) : NULL;
            char addr[32];
            int x = new_tmp();
            ll_assign(ll_strf("%%t%d", x), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", f->offset));
            snprintf(addr, sizeof(addr), "%%t%d", x);
            emit_struct_zero(nsd, addr);
            continue;
        }
        const char *z = (f->type == TYPE_FLOAT) ? "s_0" : (f->type == TYPE_DOUBLE) ? "d_0" : "0";
        emit_store_typed(base, f->offset, f->type, z);
    }
}

/* BUG-03 fix: copies word-for-word into an
   *existing* destination address (dst_addr) instead of allocating a fresh
   block — what field-to-field struct assignment needs (`o.inner = i;`
   must copy i's bytes into o's already-existing `inner` slot, not
   reassign that slot to point at i's storage, which would alias src and
   dst the same way plain `%v_dst =l copy %v_src` would for a variable). */
static void emit_struct_copy_into(StructDef *sd, const char *dst_addr, const char *src_addr) {
    int size = (sd && sd->size > 0) ? sd->size : 8;
    /* Boyut 8'in katı olmayabilir: parcalar 8, 4, 2, 1 baytlik olarak kopyalanir
       (struct sinirini asmadan, komsu alanlara dokunmadan). */
    int off = 0;
    while (off < size) {
        int chunk = (size - off >= 8) ? 8 : (size - off >= 4) ? 4 : (size - off >= 2) ? 2 : 1;
        const char *ld = (chunk == 8) ? "loadl" : (chunk == 4) ? "loaduw" : (chunk == 2) ? "loaduh" : "loadub";
        const char *st = (chunk == 8) ? "storel" : (chunk == 4) ? "storew" : (chunk == 2) ? "storeh" : "storeb";
        int a = new_tmp(), t = new_tmp(), d = new_tmp();
        ll_assign(ll_strf("%%t%d", a), 'l', "add", 2, ll_strf("%s", src_addr), ll_strf("%d", off));
        ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("%s", ld), 1, ll_strf("%%t%d", a));
        ll_assign(ll_strf("%%t%d", d), 'l', "add", 2, ll_strf("%s", dst_addr), ll_strf("%d", off));
        ll_store(ll_strf("%s", st), ll_strf("%%t%d", t), ll_strf("%%t%d", d));
        off += chunk;
    }
}

/* Recovers the static type of an already-semantically-checked expression.
   Codegen needs this (rather than just emitting values blindly) to decide
   e.g. whether `+` means integer addition or string concatenation, and
   whether io::out needs "%ld\n" or "%s\n". Mirrors semantic.c's check_expr
   type rules exactly, but does no error reporting (the program already
   passed semantic_check by the time codegen runs). */
static TypeKind static_type_of(LocalTable *lt, Expr *e);
static int loop_proven_access(LocalTable *lt, Expr *arr_expr, Expr *idx_expr);
static TypeKind static_elem_elem_type_of(LocalTable *lt, Expr *e);
static TypeKind static_elem_elem_elem_type_of(LocalTable *lt, Expr *e);

/* M26: recovers the pointee (elem_type) of an already-checked TYPE_PTR
   expression. Codegen's mirror of semantic.c's expr_elem_type_of() —
   needed for the same reason: static_type_of only returns the flat
   TYPE_PTR tag, losing what it points to, which codegen needs to pick the
   right load/store width instruction (loadsb vs loadd vs ...). */
static TypeKind static_elem_type_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_TRY: return static_elem_type_of(lt, e->arg);   /* M43 */
        case EXPR_CATCH: return static_elem_type_of(lt, e->lhs); /* M43 */
        case EXPR_ADDR_OF: {
            /* &x — elem_type is x's own static type. Handles plain idents,
               array/list elements (&arr[i]), and struct fields (&p.f)
               alike since static_type_of already dispatches on all of
               those shapes. */
            return static_type_of(lt, e->arg);
        }
        case EXPR_DEREF: {
            /* M32: *pp where pp: T** — pp's own elem_type is TYPE_PTR (a
               pointer, meaning *pp's static type is TYPE_PTR too); *pp's
               OWN pointee (what static_elem_type_of must report here) is
               one level further in, i.e. pp's elem_elem_type. If pp is
               only T* (arg_elem != TYPE_PTR), fall back to the original
               one-level behavior. */
            TypeKind arg_elem = static_elem_type_of(lt, e->arg);
            if (arg_elem == TYPE_PTR) return static_elem_elem_type_of(lt, e->arg);
            return arg_elem;
        }
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            return idx == -1 ? TYPE_INT : lt->elem_types[idx];
        }
        case EXPR_CALL: {
            if (strcmp(e->name, "alloc") == 0) return e->elem_type; /* set by semantic.c */
            FuncInfo *fi = func_info_find(e->name);
            return fi ? fi->ret_elem_type : TYPE_INT;
        }
        case EXPR_FIELD: {
            /* BUG-02/BUG-03 fix: struct_def_of_expr handles nested
               EXPR_FIELD bases, not just EXPR_IDENT. */
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            if (fd) return fd->elem_type;
            return TYPE_INT;
        }
        case EXPR_BINOP:
            /* T* +/- int → T*, same elem_type as the pointer side. C lets
               `int + T*` as well as `T* + int`, so recover the pointee from
               whichever operand is actually the pointer. */
            if (static_type_of(lt, e->rhs) == TYPE_PTR) {
                return static_elem_type_of(lt, e->rhs);
            }
            return static_elem_type_of(lt, e->lhs);
        default:
            return TYPE_INT;
    }
}

/* M32: recovers the pointee-of-the-pointee (elem_elem_type) of an already-
   checked TYPE_PTR expression whose elem_type is itself TYPE_PTR (i.e. this
   expr is T**). Codegen's mirror of semantic.c's expr_elem_elem_type_of() —
   same shapes as static_elem_type_of() above, one level further in. Only
   meaningful when the caller has already established
   static_elem_type_of(lt, e) == TYPE_PTR. */
/* Dilim (T[]) ifadesinin eleman tipi. */
/* M77: list<struct> elemaninin struct adi. */
static const char *static_list_elem_struct_of(LocalTable *lt, Expr *e) {
    if (!e) return NULL;
    if (e->kind == EXPR_IDENT) {
        if (lt) {
            int idx = local_find(lt, e->name);
            if (idx != -1) return lt->types[idx] == TYPE_STRUCT_LIST ? lt->elem_struct_names[idx] : NULL;
        }
        Stmt *g = glob_find(e->name);
        if (g) return g->type == TYPE_STRUCT_LIST ? g->elem_struct_name : NULL;
        return var_struct_map_get(e->name);
    }
    if (e->kind == EXPR_FIELD) {
        StructDef *sd = struct_def_of_expr(e->lhs);
        Field *fd = struct_field_find(sd, e->name);
        if (fd && fd->type == TYPE_STRUCT_LIST) return fd->elem_struct_name;
        return NULL;
    }
    if (e->kind == EXPR_CALL && e->name) {
        if (strcmp(e->name, "__list_struct_copy") == 0 && e->args) return static_list_elem_struct_of(lt, e->args->expr);
        FuncInfo *fi = func_info_find(e->name);
        if (fi && fi->ret_type == TYPE_STRUCT_LIST) return fi->ret_elem_struct_name;
        return NULL;
    }
    if (e->kind == EXPR_ARRAY_LITERAL && e->elements && e->elements->expr && e->elements->expr->kind == EXPR_STRUCT_LITERAL)
        return e->elements->expr->name;
    return NULL;
}
static int list_stride_for(LocalTable *lt, Expr *arr_expr, TypeKind t) {
    if (t == TYPE_STRUCT_LIST) {
        const char *sn = static_list_elem_struct_of(lt, arr_expr);
        StructDef *sd = sn ? struct_find(sn) : NULL;
        if (sd && sd->size > 0) return sd->size;
    }
    return (t == TYPE_BYTE_LIST || t == TYPE_BOOL_LIST) ? 1 : 8;
}
static TypeKind static_slice_elem_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            if (idx != -1) return lt->elem_types[idx];
            Stmt *g = glob_find(e->name);
            if (g && g->type == TYPE_SLICE) return g->elem_type;
            return e->elem_type ? e->elem_type : TYPE_INT;
        }
        case EXPR_CALL: {
            FuncInfo *fi = func_info_find(e->name);
            if (fi && fi->ret_elem_type) return fi->ret_elem_type;
            return e->elem_type ? e->elem_type : TYPE_INT;
        }
        case EXPR_FIELD: {
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            return fd && fd->elem_type ? fd->elem_type : TYPE_INT;
        }
        case EXPR_ARRAY_LITERAL:
            return e->elem_type ? e->elem_type : TYPE_INT;
        default:
            return e->elem_type ? e->elem_type : TYPE_INT;
    }
}

static const char *static_slice_elem_struct_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            if (idx != -1) return lt->elem_struct_names[idx];
            Stmt *g = glob_find(e->name);
            if (g && g->type == TYPE_SLICE) return g->elem_struct_name;
            return NULL;
        }
        case EXPR_FIELD: {
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            if (fd && fd->type == TYPE_SLICE && fd->elem_type == TYPE_STRUCT)
                return fd->elem_struct_name;
            return NULL;
        }
        case EXPR_CALL:
            return fn_ret_elem_struct_name(e->name);
        case EXPR_ARRAY_LITERAL:
            if (e->elem_type == TYPE_STRUCT && e->elements && e->elements->expr && e->elements->expr->kind == EXPR_STRUCT_LITERAL)
                return e->elements->expr->name;
            return NULL;
        default:
            return NULL;
    }
}

static int type_size(TypeKind t);
static const char *static_slice_elem_struct_of(LocalTable *lt, Expr *e);
static int slice_elem_size(LocalTable *lt, Expr *e) {
    TypeKind elem = static_slice_elem_of(lt, e);
    if (elem == TYPE_STRUCT) {
        const char *sn = static_slice_elem_struct_of(lt, e);
        StructDef *sd = sn ? struct_find(sn) : NULL;
        if (sd && sd->size > 0) return sd->size;
    }
    return type_size(elem);
}

static TypeKind static_elem_elem_type_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_TRY: return static_elem_elem_type_of(lt, e->arg);
        case EXPR_CATCH: return static_elem_elem_type_of(lt, e->lhs);
        case EXPR_ADDR_OF:
            /* &p where p: T* -> T**, a2 = p.a1 */
            return static_elem_type_of(lt, e->arg);
        case EXPR_DEREF: {
            TypeKind b1 = static_elem_type_of(lt, e->arg);
            if (b1 == TYPE_PTR) {
                TypeKind b2 = static_elem_elem_type_of(lt, e->arg);
                if (b2 == TYPE_PTR) return static_elem_elem_elem_type_of(lt, e->arg);
            }
            return TYPE_VOID;
        }
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            return idx == -1 ? TYPE_VOID : lt->elem_elem_types[idx];
        }
        case EXPR_CALL: {
            if (strcmp(e->name, "alloc") == 0) return e->elem_elem_type; /* set by semantic.c */
            FuncInfo *fi = func_info_find(e->name);
            return fi ? fi->ret_elem_elem_type : TYPE_VOID;
        }
        case EXPR_FIELD: {
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            if (fd) return fd->elem_elem_type;
            return TYPE_VOID;
        }
        case EXPR_BINOP: {
            if (static_type_of(lt, e->rhs) == TYPE_PTR) return static_elem_elem_type_of(lt, e->rhs);
            return static_elem_elem_type_of(lt, e->lhs);
        }
        default:
            return TYPE_VOID;
    }
}

static TypeKind static_elem_elem_elem_type_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_TRY: return static_elem_elem_elem_type_of(lt, e->arg);
        case EXPR_CATCH: return static_elem_elem_elem_type_of(lt, e->lhs);
        case EXPR_ADDR_OF: {
            TypeKind t = static_type_of(lt, e->arg);
            if (t == TYPE_PTR && static_elem_type_of(lt, e->arg) == TYPE_PTR)
                return static_elem_elem_type_of(lt, e->arg);
            return TYPE_VOID;
        }
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            return idx == -1 ? TYPE_VOID : lt->elem_elem_elem_types[idx];
        }
        case EXPR_CALL: {
            if (strcmp(e->name, "alloc") == 0) return e->elem_elem_elem_type;
            FuncInfo *fi = func_info_find(e->name);
            return fi ? fi->ret_elem_elem_elem_type : TYPE_VOID;
        }
        case EXPR_FIELD: {
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            if (fd) return fd->elem_elem_elem_type;
            return TYPE_VOID;
        }
        case EXPR_BINOP: {
            if (static_type_of(lt, e->rhs) == TYPE_PTR) return static_elem_elem_elem_type_of(lt, e->rhs);
            return static_elem_elem_elem_type_of(lt, e->lhs);
        }
        default:
            return TYPE_VOID;
    }
}

static TypeKind static_type_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_TRY: return static_type_of(lt, e->arg);    /* M43 */
        case EXPR_CATCH: return static_type_of(lt, e->lhs);  /* M43 */
        case EXPR_ERROR_LIT: return TYPE_INT;                 /* M43 */
        case EXPR_INT_LITERAL: return TYPE_INT;
        case EXPR_FLOAT_LITERAL: return TYPE_DOUBLE; /* M25: matches semantic.c's default */
        case EXPR_CHAR_LITERAL: return TYPE_BYTE;
        case EXPR_NULL_LITERAL: return TYPE_PTR; /* M33 */
        case EXPR_BOOL_LITERAL: return TYPE_BOOL;
        case EXPR_SIZEOF: return TYPE_INT;
        case EXPR_THREAD_SPAWN: return TYPE_INT;
        case EXPR_THREAD_JOIN: return TYPE_INT;
        case EXPR_STRING_LITERAL: return TYPE_STRING;
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            if (e->is_global && glob_find(e->name)) return glob_find(e->name)->type;
            return idx == -1 ? TYPE_INT : lt->types[idx];
        }
        case EXPR_IO_OUT_CALL: return TYPE_VOID;
        case EXPR_IO_IN_CALL: return TYPE_STRING;
        case EXPR_IO_FORMAT_CALL: return TYPE_VOID;
        case EXPR_IO_SYSCALL_CALL: return TYPE_INT;
        case EXPR_ARRAY_LITERAL: return TYPE_INT_LIST; /* M35: only reachable as a list<int>/list<byte> initializer now; see semantic.c */
        case EXPR_INDEX: {
            TypeKind ct = static_type_of(lt, e->lhs);
            if (ct == TYPE_F32X8) return TYPE_FLOAT;
            if (ct == TYPE_F64X4) return TYPE_DOUBLE;
            if (ct == TYPE_F64X8) return TYPE_DOUBLE;
            if (ct == TYPE_I32X8) return TYPE_INT32;
            if (ct == TYPE_I64X4) return TYPE_INT64;
            if (ct == TYPE_I64X8) return TYPE_INT64;
            if (ct == TYPE_U32X8) return TYPE_UINT32;
            if (ct == TYPE_U8X32) return TYPE_UINT8;
            if (ct == TYPE_STRING || ct == TYPE_BYTE_LIST || ct == TYPE_BOOL_LIST) return TYPE_BYTE;
            if (ct == TYPE_FLOAT_LIST) return TYPE_FLOAT;
            if (ct == TYPE_DOUBLE_LIST) return TYPE_DOUBLE;
            if (ct == TYPE_STRING_LIST) return TYPE_STRING;
            if (ct == TYPE_STRUCT_LIST) return TYPE_STRUCT;
            if (ct == TYPE_PTR) return static_elem_type_of(lt, e->lhs); /* M26: T*[i] reads T */
            if (ct == TYPE_SLICE) return static_slice_elem_of(lt, e->lhs);
            return TYPE_INT;
        }
        case EXPR_ADDR_OF: {
            /* M26: &x now yields TYPE_PTR for any type_ptr_ok() operand,
               not just int/byte. The actual elem_type is recovered by
               static_elem_type_of() below (mirrors semantic.c's
               expr_elem_type_of) — static_type_of only needs to report the
               flat TYPE_PTR tag here. */
            return TYPE_PTR;
        }
        case EXPR_DEREF: {
            return static_elem_type_of(lt, e->arg);
        }
        case EXPR_CALL: {
            /* M41: len/listCopy/syscall/toInt/toString/toFloat/toDouble artik
               std/std.rapid'de normal fonksiyonlar (donus tipi FuncInfo'dan).
               push/alloc/free ve toInt(enum) icsel kaldi. */
            if (strcmp(e->name, "push") == 0) return TYPE_VOID;
            if (strcmp(e->name, "alloc") == 0) return TYPE_PTR;
            if (strcmp(e->name, "free") == 0) return TYPE_VOID;
            if (strcmp(e->name, "__enum_to_int") == 0) return TYPE_INT;
            FuncInfo *fi = func_info_find(e->name);
            return fi ? fi->ret_type : TYPE_VOID;
        }
        case EXPR_FIELD: {
            /* M8: base must be struct-typed (guaranteed by semantic).
               BUG-02 fix: struct_def_of_expr handles a nested EXPR_FIELD
               base (o.inner), not just EXPR_IDENT (o). */
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            if (fd) return fd->type;
            return TYPE_INT;
        }
        case EXPR_ENUM_LITERAL: {
            EnumDef *ed = e->enum_name ? enum_find(e->enum_name) : NULL;
            return (ed && ed->is_data) ? TYPE_STRUCT : TYPE_ENUM;
        }
        case EXPR_ENUM_CTOR: return TYPE_STRUCT;
        case EXPR_STRUCT_LITERAL: return TYPE_STRUCT;
        case EXPR_CAST: return e->elem_type;
        case EXPR_NEG: return static_type_of(lt, e->arg); /* M29: same type as operand */
        case EXPR_NOT: return TYPE_BOOL;
        case EXPR_LOGAND: case EXPR_LOGOR: return TYPE_BOOL;
        case EXPR_FUNC_REF: return TYPE_FN; /* M11 */
        case EXPR_LAMBDA: return TYPE_FN;
        case EXPR_CALL_INDIRECT: return e->fn_sig ? e->fn_sig->ret : TYPE_INT; /* M11/M40 */
        case EXPR_BINOP: {
            TypeKind lv = static_type_of(lt, e->lhs);
            if (type_is_vec(lv)) {
                switch (e->op) {
                    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
                        return type_vec_mask(lv);
                    default: return lv;
                }
            }
        }
            switch (e->op) {
                case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
                    return TYPE_BOOL;
                case OP_ADD: case OP_SUB: {
                    TypeKind ltype = static_type_of(lt, e->lhs);
                    TypeKind rtype = static_type_of(lt, e->rhs);
                    /* M26: T* +/- T* → int (pointer difference);
                       T* +/- int → T* (generalized off TYPE_PTR). M26-add:
                       int + T* is allowed too (C commutativity), so return
                       TYPE_PTR whenever either side is a pointer and the op
                       is addition. */
                    if (ltype == TYPE_PTR && rtype == TYPE_PTR) return TYPE_INT;
                    if (ltype == TYPE_PTR) return TYPE_PTR;
                    if (rtype == TYPE_PTR && e->op == OP_ADD) return TYPE_PTR;
                    /* M25: float +/- double (either order) promotes to
                       double, matching both semantic.c's type_float_promote
                       and the actual QBE class gen_expr's EXPR_BINOP emits —
                       static_type_of must agree with gen_expr's real output
                       class here, or callers (like STMT_VAR_DECL's
                       exts/truncd width-matching) apply a conversion against
                       the wrong assumed source class. */
                    if (type_is_float(ltype) || type_is_float(rtype)) {
                        if (ltype == TYPE_DOUBLE || rtype == TYPE_DOUBLE) return TYPE_DOUBLE;
                        return TYPE_FLOAT;
                    }
                    return ltype; /* int+int->int, string+string->string */
                }
                case OP_MUL: case OP_DIV: {
                    /* M25: mul/div on float operands promotes the same way
                       as add/sub above; everything else (int-family) keeps
                       the previous plain-int answer. */
                    TypeKind ltype = static_type_of(lt, e->lhs);
                    TypeKind rtype = static_type_of(lt, e->rhs);
                    if (type_is_float(ltype) || type_is_float(rtype)) {
                        if (ltype == TYPE_DOUBLE || rtype == TYPE_DOUBLE) return TYPE_DOUBLE;
                        return TYPE_FLOAT;
                    }
                    return TYPE_INT;
                }
                case OP_POW: {
                    /* Same float-promotion rule as MUL/DIV above; semantic.c
                       already rejected anything that isn't integer/float. */
                    TypeKind ltype = static_type_of(lt, e->lhs);
                    TypeKind rtype = static_type_of(lt, e->rhs);
                    if (type_is_float(ltype) || type_is_float(rtype)) {
                        if (ltype == TYPE_DOUBLE || rtype == TYPE_DOUBLE) return TYPE_DOUBLE;
                        return TYPE_FLOAT;
                    }
                    return TYPE_INT;
                }
                case OP_MOD: case OP_BAND: case OP_BOR: case OP_BXOR:
                case OP_SHL: case OP_SHR:
                    /* Integer-only per semantic.c; result is always int. */
                    return TYPE_INT;
            }
            return TYPE_VOID;
    }
    return TYPE_VOID;
}

/* M9: byte offset from a container's base pointer to its first element.
   Fixed arrays are a raw block (element 0 at offset 0); dynamic lists have
   a 16-byte {len,cap} header before the data (see runtime.c). */
static int elem_base_offset(TypeKind container_type) {
    return is_list_type(container_type) ? 16 : 0;
}

/* M20: byte stride between elements. Everything is 8-byte (int slots)
   except list<byte>, which packs single bytes contiguously (see list_stride_for). */


/* M26: byte size of one value of a (pointed-to) TypeKind, for pointer
   arithmetic scaling. Only the width-bearing scalar kinds matter here —
   the element type of a pointer always lands in one of them; struct/enum
   and the catch-all fall back to 8 (struct fields are 8-aligned/8-sized in
   this release, so sizeof is effectively 8 for the cases that currently
   reach here). */
static int type_size(TypeKind t) {
    switch (t) {
        case TYPE_BYTE:  case TYPE_INT8:  case TYPE_UINT8:  case TYPE_BOOL: return 1;
        case TYPE_INT16: case TYPE_UINT16: return 2;
        case TYPE_INT32: case TYPE_UINT32: return 4;
        case TYPE_FLOAT: return 4;
        default: return 8; /* TYPE_INT, DOUBLE, STRING, PTR, ENUM, STRUCT */
    }
}

/* M?: true when an element value of class `et` needs a QBE width/mode
   conversion before being stored into a `T[]` whose element kind is `elem`
   (only float-family cross-width happens in practice, since int-family
   elements are width-compatible within the `l` class). */
static int needs_float_conv(TypeKind et, TypeKind elem) {
    return type_is_float(et) && type_is_float(elem) &&
           type_qbe_class(et) != type_qbe_class(elem);
}

/* M68: bounds check with an inline fast path. The common (in-bounds) case is
   one unsigned compare and a branch; the runtime check only runs on the
   cold failure path, where it prints the same error and exits. Unsigned
   compare also rejects negative indices (they become huge values). This
   keeps the exact same safety guarantee as an unconditional runtime call
   but removes the call overhead from every indexed access. */
static void emit_bounds_fast(const char *idx_val, int len_tmp, int ctx_idx) {
    int ok = new_tmp();
    int lok = new_label(), lerr = new_label();
    ll_assign(ll_strf("%%t%d", ok), 'l', "cultl", 2, ll_strf("%s", idx_val), ll_strf("%%t%d", len_tmp));
    ll_jnz(ll_strf("%%t%d", ok), lok, lerr);
    ll_label(lerr);
    { ll_call_begin(NULL, 0, "$rapidc_bounds_check"); ll_call_arg('l', ll_strf("%s", idx_val)); ll_call_arg('l', ll_strf("%%t%d", len_tmp)); ll_call_arg('l', ll_strf("$str%d", ctx_idx)); ll_call_end(); }
    ll_jmp(lok);
    ll_label(lok);
}

/* Emits a bounds check for list<int>/list<byte> indexing. `hdr` is the
   list's header pointer (its first 8 bytes are the current length, see
   runtime.c); `idx_val` is the already-evaluated QBE index value. Aborts
   the program with a clean message instead of letting an out-of-range
   index silently corrupt the heap. `ctx` is a short, static C string
   describing the operation, embedded as a string literal so this costs one
   string_intern slot, not a fresh malloc per call site. */
static void gen_list_bounds_check(const char *hdr, const char *idx_val, const char *ctx) {
    int len_tmp = new_tmp();
    ll_assign(ll_strf("%%t%d", len_tmp), 'l', "loadl", 1, ll_strf("%s", hdr));
    int ctx_idx = string_intern(ctx);
    emit_bounds_fast(idx_val, len_tmp, ctx_idx);
}

/* Emits a bounds check for string[i]. Done in one runtime call that both
   rejects a null string (M68: previously s[0] on a null string was allowed
   by the len+1 rule and dereferenced address 0) and checks the index against
   strlen(s)+1. The bound is len+1 (not len) to allow s[len] (the NUL
   terminator): C-style string scanning reads the NUL to detect
   end-of-string, and the buffer always allocates len+1 bytes, so that
   access is always valid. Only s[len+1] and beyond are rejected. */
static void gen_string_bounds_check(const char *str_val, const char *idx_val) {
    /* M73: hizli yol. Null string ve negatif indeks yavaş yola (tam
       denetime) gider; normal durumda uzunluk strlen ile alinir ve sinir
       satir ici tek isaretsiz karsilastirmayla denetlenir. LLVM ayni string
       icin strlen cagrilarini birlestirebilir. */
    if (g_freestanding) {
        int ctx_idx = string_intern("string index");
        { ll_call_begin(NULL, 0, "$rapidc_str_index_check"); ll_call_arg('l', ll_strf("%s", str_val)); ll_call_arg('l', ll_strf("%s", idx_val)); ll_call_arg('l', ll_strf("$str%d", ctx_idx)); ll_call_end(); }
        return;
    }
    int ctx_idx = string_intern("string index");
    int lslow = new_label(), lok = new_label(), lchk = new_label(), ldone = new_label();
    int nz = new_tmp(), len_tmp = new_tmp(), plus = new_tmp(), ok = new_tmp();
    int neg = new_tmp(), slow = new_tmp();
    ll_assign(ll_strf("%%t%d", nz), 'l', "cnel", 2, ll_strf("%s", str_val), "0");
    ll_jnz(ll_strf("%%t%d", nz), lok, lslow);
    ll_label(lok);
    ll_assign(ll_strf("%%t%d", neg), 'w', "csltl", 2, ll_strf("%s", idx_val), "0");
    ll_jnz(ll_strf("%%t%d", neg), lslow, lchk);
    ll_label(lchk);
    { ll_call_begin(ll_strf("%%t%d", len_tmp), 'l', "$rapidc_strlen"); ll_call_arg('l', ll_strf("%s", str_val)); ll_call_end(); }
    ll_assign(ll_strf("%%t%d", plus), 'l', "add", 2, ll_strf("%%t%d", len_tmp), "1");
    ll_assign(ll_strf("%%t%d", ok), 'l', "cultl", 2, ll_strf("%s", idx_val), ll_strf("%%t%d", plus));
    ll_jnz(ll_strf("%%t%d", ok), ldone, lslow);
    ll_label(lslow);
    { ll_call_begin(ll_strf("%%t%d", slow), 'l', "$rapidc_str_index_check"); ll_call_arg('l', ll_strf("%s", str_val)); ll_call_arg('l', ll_strf("%s", idx_val)); ll_call_arg('l', ll_strf("$str%d", ctx_idx)); ll_call_end(); }
    ll_jmp(ldone);
    ll_label(ldone);
}

/* Store variant: bounds check without strlen() on the buffer. */
static void gen_string_bounds_check_store(const char *str_val, const char *idx_val) {
    if (g_freestanding) {
        int ctx_idx = string_intern("string index");
        { ll_call_begin(NULL, 0, "$rapidc_str_index_check_store"); ll_call_arg('l', ll_strf("%s", str_val)); ll_call_arg('l', ll_strf("%s", idx_val)); ll_call_arg('l', ll_strf("$str%d", ctx_idx)); ll_call_end(); }
        return;
    }
    int ctx_idx = string_intern("string index");
    int lslow = new_label(), lok = new_label(), ldone = new_label();
    int nz = new_tmp(), neg = new_tmp();
    ll_assign(ll_strf("%%t%d", nz), 'l', "cnel", 2, ll_strf("%s", str_val), "0");
    ll_jnz(ll_strf("%%t%d", nz), lok, lslow);
    ll_label(lok);
    ll_assign(ll_strf("%%t%d", neg), 'w', "csltl", 2, ll_strf("%s", idx_val), "0");
    ll_jnz(ll_strf("%%t%d", neg), lslow, ldone);
    ll_label(lslow);
    { ll_call_begin(NULL, 0, "$rapidc_str_index_check_store"); ll_call_arg('l', ll_strf("%s", str_val)); ll_call_arg('l', ll_strf("%s", idx_val)); ll_call_arg('l', ll_strf("$str%d", ctx_idx)); ll_call_end(); }
    ll_jmp(ldone);
    ll_label(ldone);
}


/* M66: ham T* erisimlerini calisma zamaninda dogrular. Runtime, tum heap
   bloklarini ve &yerel/&global bolgelerini izler; gecersiz, sinir disi ya da
   serbest birakilmis adrese erisim temiz bir hata verir. */
static const char *static_elem_struct_of(LocalTable *lt, Expr *e);
static char *emit_ptr_checked_addr(const char *addr, int width, const char *ctx, char *buf, size_t bufsz) {
    if (!addr || width <= 0) { snprintf(buf, bufsz, "%s", addr ? addr : "0"); return buf; }
    int ci = string_intern(ctx);
    int t = new_tmp();
    { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_ptr_check_addr"); ll_call_arg('l', ll_strf("%s", addr)); ll_call_arg('l', ll_strf("%d", width)); ll_call_arg('l', ll_strf("$str%d", ci)); ll_call_end(); }
    snprintf(buf, bufsz, "%%t%d", t);
    return buf;
}
/* M69: pointer index check with an inline hot-range fast path. The runtime
   keeps the last validated region [rapidc_hot_lo, rapidc_hot_hi) as globals;
   the generated code tests idx >= 0 and candidate address in that range with
   three compares, and only calls the full runtime check on a miss (or on a
   real error). Free/grow/scope changes clear the cached range, so a stale
   pointer can never pass the fast path after its block is released. */
static char *emit_ptr_checked_idx(const char *base, const char *idx, int esz, const char *ctx, char *buf, size_t bufsz) {
    if (!base || !idx || esz <= 0) { snprintf(buf, bufsz, "%s", base ? base : "0"); return buf; }
    int ci = string_intern(ctx);
    int t = new_tmp();
    if (g_freestanding) {
        { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_ptr_check_idx"); ll_call_arg('l', ll_strf("%s", base)); ll_call_arg('l', ll_strf("%s", idx)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_arg('l', ll_strf("$str%d", ci)); ll_call_end(); }
        snprintf(buf, bufsz, "%%t%d", t);
        return buf;
    }
    int lslow = new_label(), lok = new_label(), ldone = new_label();
    const char *cntsym = esz == 1 ? "rapidc_hot_cnt1" : esz == 2 ? "rapidc_hot_cnt2" :
                         esz == 4 ? "rapidc_hot_cnt4" : esz == 8 ? "rapidc_hot_cnt8" : NULL;
    if (cntsym) {
        /* M69: tek unsigned karsilastirma. negatif indeks isareti OR ile
           tum bitleri 1 yapar ve cnt (<= blok boyu) sinirini gecemez. */
        int sgn = new_tmp(), addr, lo = new_tmp(), u = new_tmp(), u2 = new_tmp();
        int cnt = new_tmp(), c = new_tmp(), slow = new_tmp(), okv = new_tmp();
        char offbuf[32];
        ll_assign(ll_strf("%%t%d", sgn), 'l', "sar", 2, ll_strf("%s", idx), "63");
        if (esz == 1) {
            snprintf(offbuf, sizeof(offbuf), "%s", idx);
        } else {
            int off = new_tmp();
            ll_assign(ll_strf("%%t%d", off), 'l', "mul", 2, ll_strf("%s", idx), ll_strf("%d", esz));
            snprintf(offbuf, sizeof(offbuf), "%%t%d", off);
        }
        addr = new_tmp();
        ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base), ll_strf("%s", offbuf));
        /* M70: addr - lo yerine addr + (-lo). QBE yuklenen degeri sub'da
           neg+add'e cevirir; add'de tek add uretir. */
        ll_assign(ll_strf("%%t%d", lo), 'l', "loadl", 1, "$rapidc_hot_nlo");
        ll_assign(ll_strf("%%t%d", u), 'l', "add", 2, ll_strf("%%t%d", addr), ll_strf("%%t%d", lo));
        ll_assign(ll_strf("%%t%d", u2), 'l', "or", 2, ll_strf("%%t%d", u), ll_strf("%%t%d", sgn));
        ll_assign(ll_strf("%%t%d", cnt), 'l', "loadl", 1, ll_strf("$%s", cntsym));
        ll_assign(ll_strf("%%t%d", c), 'w', "cultl", 2, ll_strf("%%t%d", u2), ll_strf("%%t%d", cnt));
        ll_jnz(ll_strf("%%t%d", c), lok, lslow);
        ll_label(lslow);
        { ll_call_begin(ll_strf("%%t%d", slow), 'l', "$rapidc_ptr_check_idx"); ll_call_arg('l', ll_strf("%s", base)); ll_call_arg('l', ll_strf("%s", idx)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_arg('l', ll_strf("$str%d", ci)); ll_call_end(); }
        ll_jmp(ldone);
        ll_label(lok);
        ll_assign(ll_strf("%%t%d", okv), 'l', "copy", 1, ll_strf("%%t%d", addr));
        ll_jmp(ldone);
        ll_label(ldone);
        ll_assign(ll_strf("%%t%d", t), 'l', "phi", 4, ll_strf("@L%d", lslow), ll_strf("%%t%d", slow), ll_strf("@L%d", lok), ll_strf("%%t%d", okv));
        snprintf(buf, bufsz, "%%t%d", t);
        return buf;
    }
    int lfast1 = new_label(), lfast2 = new_label();
    int c1 = new_tmp(), off = new_tmp(), addr = new_tmp(), end = new_tmp();
    int lo2 = new_tmp(), c2 = new_tmp(), hi = new_tmp(), c3 = new_tmp();
    int slow2 = new_tmp(), okv2 = new_tmp();
    ll_assign(ll_strf("%%t%d", c1), 'w', "csltl", 2, ll_strf("%s", idx), "0");
    ll_jnz(ll_strf("%%t%d", c1), lslow, lfast1);
    ll_label(lfast1);
    ll_assign(ll_strf("%%t%d", off), 'l', "mul", 2, ll_strf("%s", idx), ll_strf("%d", esz));
    ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base), ll_strf("%%t%d", off));
    ll_assign(ll_strf("%%t%d", end), 'l', "add", 2, ll_strf("%%t%d", addr), ll_strf("%d", esz));
    ll_assign(ll_strf("%%t%d", lo2), 'l', "loadl", 1, "$rapidc_hot_lo");
    ll_assign(ll_strf("%%t%d", c2), 'w', "csltl", 2, ll_strf("%%t%d", addr), ll_strf("%%t%d", lo2));
    ll_jnz(ll_strf("%%t%d", c2), lslow, lfast2);
    ll_label(lfast2);
    ll_assign(ll_strf("%%t%d", hi), 'l', "loadl", 1, "$rapidc_hot_hi");
    ll_assign(ll_strf("%%t%d", c3), 'w', "csltl", 2, ll_strf("%%t%d", hi), ll_strf("%%t%d", end));
    ll_jnz(ll_strf("%%t%d", c3), lslow, lok);
    ll_label(lslow);
    { ll_call_begin(ll_strf("%%t%d", slow2), 'l', "$rapidc_ptr_check_idx"); ll_call_arg('l', ll_strf("%s", base)); ll_call_arg('l', ll_strf("%s", idx)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_arg('l', ll_strf("$str%d", ci)); ll_call_end(); }
    ll_jmp(ldone);
    ll_label(lok);
    ll_assign(ll_strf("%%t%d", okv2), 'l', "copy", 1, ll_strf("%%t%d", addr));
    ll_jmp(ldone);
    ll_label(ldone);
    ll_assign(ll_strf("%%t%d", t), 'l', "phi", 4, ll_strf("@L%d", lslow), ll_strf("%%t%d", slow2), ll_strf("@L%d", lok), ll_strf("%%t%d", okv2));
    snprintf(buf, bufsz, "%%t%d", t);
    return buf;
}
static void emit_addr_reg(const char *addr, TypeKind t, const char *struct_name, int persistent) {
    if (!addr) return;
    int sz = type_size(t);
    if (t == TYPE_STRUCT) {
        StructDef *sd = struct_name ? struct_find(struct_name) : NULL;
        sz = (sd && sd->size > 0) ? sd->size : 8;
    }
    { ll_call_begin(NULL, 0, "$rapidc_addr_reg"); ll_call_arg('l', ll_strf("%s", addr)); ll_call_arg('l', ll_strf("%d", sz)); ll_call_arg('l', ll_strf("%d", persistent)); ll_call_end(); }
}
static int ptr_access_width(LocalTable *lt, Expr *ptr_expr, TypeKind elem) {
    if (elem != TYPE_STRUCT) return type_size(elem);
    const char *sn = static_elem_struct_of(lt, ptr_expr);
    if (!sn && ptr_expr && ptr_expr->kind == EXPR_DEREF)
        sn = static_elem_struct_of(lt, ptr_expr->arg);
    StructDef *sd = sn ? struct_find(sn) : NULL;
    return (sd && sd->size > 0) ? sd->size : 8;
}

/* Emits the address of element `idx_val` of `base_val` (a QBE temp/value
   holding the container's base pointer) into a fresh temp, returned as a
   "%tN" string in buf. Shared by EXPR_INDEX, &arr[i], and indexed-assign.
   For list<int>/list<byte> (the only container kinds with a header, hence
   a known length at runtime) this first emits a bounds check against the
   header's length field — see gen_list_bounds_check. T* pointer indexing
   and string[i] go through separate codegen paths (not this function) and
   remain unchecked, same as C, since there is no length to check against. */
static char *gen_elem_addr_ex(TypeKind container_type, const char *base_val, const char *idx_val, int stride, int skip_bounds, char *buf, size_t bufsz) {
    if (!skip_bounds && is_list_type(container_type)) {
        gen_list_bounds_check(base_val, idx_val, "list index");
    }
    int off = new_tmp();
    ll_assign(ll_strf("%%t%d", off), 'l', "mul", 2, ll_strf("%s", idx_val), ll_strf("%d", stride));
    int addr = new_tmp();
    int hdr_off = elem_base_offset(container_type);
    if (hdr_off) {
        int base_plus_hdr = new_tmp();
        ll_assign(ll_strf("%%t%d", base_plus_hdr), 'l', "add", 2, ll_strf("%s", base_val), ll_strf("%d", hdr_off));
        ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", base_plus_hdr), ll_strf("%%t%d", off));
    } else {
        ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base_val), ll_strf("%%t%d", off));
    }
    snprintf(buf, bufsz, "%%t%d", addr);
    return buf;
}
static char *gen_elem_addr(TypeKind container_type, const char *base_val, const char *idx_val, int stride, char *buf, size_t bufsz) {
    return gen_elem_addr_ex(container_type, base_val, idx_val, stride, 0, buf, bufsz);
}

/* Bir pointer ifadesinin pointee struct adini dondurur. Yalnizca yerel
   degiskenler (ve onlar uzerinde yapilan ptr +/- int) cozulur; bunlarin
   tanimi S* ile yapildigi icin ad kesin olarak bilinir. Cozulemeyen
   durumlarda NULL. */
static const char *static_elem_struct_of(LocalTable *lt, Expr *e) {
    switch (e->kind) {
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            return idx == -1 ? NULL : lt->elem_struct_names[idx];
        }
        case EXPR_BINOP:
            if (e->op == OP_ADD || e->op == OP_SUB) {
                if (static_type_of(lt, e->lhs) == TYPE_PTR) return static_elem_struct_of(lt, e->lhs);
                if (static_type_of(lt, e->rhs) == TYPE_PTR) return static_elem_struct_of(lt, e->rhs);
            }
            return NULL;
        default:
            return NULL;
    }
}

/* Struct degerli bir ifadenin struct tanimi. *p gibi bir dereference icin
   pointee struct adi yerel tablodan, digerleri icin mevcut struct_def_of_expr. */
static StructDef *struct_def_of_value(LocalTable *lt, Expr *e) {
    if (e->kind == EXPR_INDEX) {
        TypeKind ct = static_type_of(lt, e->lhs);
        if (ct == TYPE_SLICE) {
            const char *sn = static_slice_elem_struct_of(lt, e->lhs);
            return sn ? struct_find(sn) : NULL;
        }
        const char *sn = static_elem_struct_of(lt, e->lhs);
        return sn ? struct_find(sn) : NULL;
    }
    if (e->kind == EXPR_DEREF) {
        const char *sn = static_elem_struct_of(lt, e->arg);
        return sn ? struct_find(sn) : NULL;
    }
    if (e->kind == EXPR_IDENT && lt) {
        int idx = local_find(lt, e->name);
        if (idx != -1 && lt->types[idx] == TYPE_SLICE && lt->elem_types[idx] == TYPE_STRUCT) {
            const char *sn = lt->elem_struct_names[idx];
            return sn ? struct_find(sn) : NULL;
        }
    }
    return struct_def_of_expr(e);
}

/* Bir pointer ifadesinde bir eleman adiminin bayt boyutu. Pointee struct ise
   gercek struct boyutu (sd->size) kullanilir; boylece p+1, p[i] ve p-q
   dogru olcekler. Pointee struct adi cozulemiyorsa yanlis kod uretmek yerine
   acik bir derleme hatasi verilir. */
static int ptr_pointee_step(LocalTable *lt, Expr *ptr_expr) {
    TypeKind elem = static_elem_type_of(lt, ptr_expr);
    if (elem != TYPE_STRUCT) return type_size(elem);
    const char *sn = static_elem_struct_of(lt, ptr_expr);
    StructDef *sd = sn ? struct_find(sn) : NULL;
    if (!sd) {
        if (!g_codegen_error)
            fprintf(stderr, "rapidc: codegen: cannot determine the struct type of this pointer for arithmetic or indexing; declare it as a variable or parameter of type S*\n");
        g_codegen_error = 1;
        return 8;
    }
    return sd->size;
}

/* Ayni is, yerel tablo girisi icin (++ / -- gibi ifadesiz yollar). */
static int local_ptr_step(LocalTable *lt, int idx) {
    TypeKind elem = lt->elem_types[idx];
    if (elem != TYPE_STRUCT) return type_size(elem);
    const char *sn = lt->elem_struct_names[idx];
    StructDef *sd = sn ? struct_find(sn) : NULL;
    if (!sd) {
        if (!g_codegen_error)
            fprintf(stderr, "rapidc: codegen: cannot determine the struct type of pointer '%s' for ++/--\n", lt->names[idx]);
        g_codegen_error = 1;
        return 8;
    }
    return sd->size;
}

/* Address-of-element for `T*` (TYPE_PTR) indexing, with the index scaled by
   sizeof(T) (1 for byte, so no mul). Dynamic lists still go through
   gen_elem_addr (they carry a header). M35: fixed-size `T[]` (TYPE_ARRAY)
   is gone — this function's container_type is now always TYPE_PTR or a
   list kind by the time it's called; the elem lookup falls back to
   TYPE_INT for any other shape as a defensive default, but that path
   should be unreachable post-semantic-check. */
static const char *load_op_for(TypeKind elem) {
    switch (elem) {
        case TYPE_INT8: return "loadsb";
        case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: return "loadub";
        case TYPE_INT16: return "loadsh";
        case TYPE_UINT16: return "loaduh";
        case TYPE_INT32: return "loadsw";
        case TYPE_UINT32: return "loaduw";
        case TYPE_FLOAT: return "loads";
        case TYPE_DOUBLE: return "loadd";
        default: return "loadl";
    }
}
static const char *store_op_for(TypeKind elem) {
    switch (elem) {
        case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: return "storeb";
        case TYPE_INT16: case TYPE_UINT16: return "storeh";
        case TYPE_INT32: case TYPE_UINT32: return "storew";
        case TYPE_FLOAT: return "stores";
        case TYPE_DOUBLE: return "stored";
        default: return "storel";
    }
}

/* Dilim eleman adresi. Normal derlemede bolge defteri denetimi yoktur;
   dilim sahiplik kurallari baslik/veri gecerliligini garanti eder. Sinir
   denetimi tek karsilastirmadir; `proven=1` ise derlemede kanitlandigi icin
   uretilmez. --reclaim modunda eski denetimli yol korunur. */
static char *gen_slice_elem_addr(LocalTable *lt, Expr *arr_expr, const char *hdr, const char *idx_val, int proven, char *buf, size_t bufsz) {
    TypeKind elem = static_slice_elem_of(lt, arr_expr);
    int ctx = string_intern("slice index");
    int sz = (elem == TYPE_STRUCT) ? slice_elem_size(lt, arr_expr) : type_size(elem);
    if (!g_reclaim) {
        if (!proven) {
            int nz = new_tmp(), lbad = new_label(), lok = new_label(), bt = new_tmp();
            ll_assign(ll_strf("%%t%d", nz), 'l', "cnel", 2, ll_strf("%s", hdr), "0");
            ll_jnz(ll_strf("%%t%d", nz), lok, lbad);
            ll_label(lbad);
            ll_call_begin(ll_strf("%%t%d", bt), 'l', "$rapidc_ptr_check_addr");
            ll_call_arg('l', ll_strf("%s", hdr));
            ll_call_arg('l', "24");
            ll_call_arg('l', ll_strf("$str%d", ctx));
            ll_call_end();
            ll_jmp(lok);
            ll_label(lok);
            int len = new_tmp();
            ll_assign(ll_strf("%%t%d", len), 'l', "loadl", 1, ll_strf("%s", hdr));
            emit_bounds_fast(idx_val, len, ctx);
        }
        int hp = new_tmp();
        int data = new_tmp();
        int addr = new_tmp();
        ll_assign(ll_strf("%%t%d", hp), 'l', "add", 2, ll_strf("%s", hdr), "8");
        ll_assign(ll_strf("%%t%d", data), 'l', "loadl", 1, ll_strf("%%t%d", hp));
        if (sz == 1) {
            ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", data), ll_strf("%s", idx_val));
        } else {
            int off = new_tmp();
            ll_assign(ll_strf("%%t%d", off), 'l', "mul", 2, ll_strf("%s", idx_val), ll_strf("%d", sz));
            ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", data), ll_strf("%%t%d", off));
        }
        snprintf(buf, bufsz, "%%t%d", addr);
        return buf;
    }
    char hbuf[32];
    const char *hraw = emit_ptr_checked_addr(hdr, 24, "slice index", hbuf, sizeof(hbuf));
    int len = new_tmp();
    ll_assign(ll_strf("%%t%d", len), 'l', "loadl", 1, ll_strf("%s", hraw));
    emit_bounds_fast(idx_val, len, ctx);
    int hp = new_tmp();
    int data = new_tmp();
    ll_assign(ll_strf("%%t%d", hp), 'l', "add", 2, ll_strf("%s", hraw), "8");
    ll_assign(ll_strf("%%t%d", data), 'l', "loadl", 1, ll_strf("%%t%d", hp));
    char dstr[32], abuf[32];
    snprintf(dstr, sizeof(dstr), "%%t%d", data);
    char *addr = emit_ptr_checked_idx(dstr, idx_val, sz, "slice index", abuf, sizeof(abuf));
    snprintf(buf, bufsz, "%s", addr);
    return buf;
}

static char *gen_scaled_idx_addr(LocalTable *lt, TypeKind container_type, Expr *arr_expr, const char *base_val, const char *idx_val, char *buf, size_t bufsz) {
    if (is_list_type(container_type)) {
        return gen_elem_addr(container_type, base_val, idx_val, list_stride_for(lt, arr_expr, container_type), buf, bufsz);
    }
    if (container_type == TYPE_SLICE) {
        return gen_slice_elem_addr(lt, arr_expr, base_val, idx_val, 0, buf, bufsz);
    }
    int sz = (container_type == TYPE_PTR) ? ptr_pointee_step(lt, arr_expr) : type_size(TYPE_INT);
    char offbuf[32];
    if (sz == 1) {
        snprintf(offbuf, sizeof(offbuf), "%s", idx_val);
    } else {
        int off = new_tmp();
        ll_assign(ll_strf("%%t%d", off), 'l', "mul", 2, ll_strf("%s", idx_val), ll_strf("%d", sz));
        snprintf(offbuf, sizeof(offbuf), "%%t%d", off);
    }
    int addr = new_tmp();
    ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base_val), ll_strf("%s", offbuf));
    snprintf(buf, bufsz, "%%t%d", addr);
    return buf;
}

static void mark_addr_taken_expr(LocalTable *lt, Expr *e);
static void mark_addr_taken_stmt(LocalTable *lt, Stmt *s);
static void mark_addr_taken(LocalTable *lt, Stmt *body);

static void mark_addr_taken_expr(LocalTable *lt, Expr *e) {
    if (!e) return;
    switch (e->kind) {
        case EXPR_ADDR_OF:
            lt->has_addr_of = 1;
            if (e->arg && e->arg->kind == EXPR_IDENT) {
                int idx = local_find(lt, e->arg->name);
                if (idx != -1) lt->addr_taken[idx] = 1;
            }
            break;
        case EXPR_BINOP:
            mark_addr_taken_expr(lt, e->lhs);
            mark_addr_taken_expr(lt, e->rhs);
            break;
        case EXPR_CALL:
            for (ExprList *l = e->args; l; l = l->next)
                mark_addr_taken_expr(lt, l->expr);
            break;
        case EXPR_CALL_INDIRECT:
            mark_addr_taken_expr(lt, e->lhs);
            for (ExprList *l = e->args; l; l = l->next)
                mark_addr_taken_expr(lt, l->expr);
            break;
        case EXPR_INDEX:
            mark_addr_taken_expr(lt, e->lhs);
            mark_addr_taken_expr(lt, e->rhs);
            break;
        case EXPR_ARRAY_LITERAL:
            for (ExprList *l = e->elements; l; l = l->next)
                mark_addr_taken_expr(lt, l->expr);
            break;
        case EXPR_DEREF:
            mark_addr_taken_expr(lt, e->arg);
            break;
        case EXPR_IO_OUT_CALL:
            mark_addr_taken_expr(lt, e->arg);
            break;
        case EXPR_IO_IN_CALL:
            break;
        case EXPR_IO_FORMAT_CALL:
            mark_addr_taken_expr(lt, e->lhs);
            for (ExprList *l = e->args; l; l = l->next)
                mark_addr_taken_expr(lt, l->expr);
            break;
        case EXPR_IO_SYSCALL_CALL:
            for (ExprList *l = e->args; l; l = l->next)
                mark_addr_taken_expr(lt, l->expr);
            break;
        case EXPR_TRY: /* M43 */
            mark_addr_taken_expr(lt, e->arg);
            break;
        case EXPR_CATCH: /* M43 */
            mark_addr_taken_expr(lt, e->lhs);
            mark_addr_taken_expr(lt, e->rhs);
            break;
        case EXPR_THREAD_SPAWN:
        case EXPR_THREAD_JOIN:
            for (ExprList *l = e->args; l; l = l->next)
                mark_addr_taken_expr(lt, l->expr);
            break;
        default:
            break;
    }
}

/* BUG-3 fix: struct-typed `var p: T = ...;` declarations that live inside a
   loop body previously emitted a fresh `alloc8` on *every* iteration (QBE's
   alloc8 is evaluated dynamically wherever it appears in the instruction
   stream, and reserves stack space for the rest of the function's
   lifetime — it is not freed when control leaves the enclosing block/loop
   iteration). Looping N times over a struct-literal var-decl therefore grew
   the stack by one struct's worth of bytes per iteration, with nothing ever
   reclaimed, eventually overflowing the OS stack limit for large N.

   Fix: give every struct-typed var-decl statement in the function (found by
   walking the whole body once up front, including inside loop/if/for/switch
   bodies — mirroring mark_addr_taken's existing walk) a single, stable
   `alloc8` slot allocated once in the function prologue, keyed by the
   Stmt* itself. STMT_VAR_DECL's codegen then reuses that slot on every
   visit (re-zeroing/re-storing into the same memory) instead of calling
   alloc8 again, so a loop body re-initializes the struct in place with no
   net stack growth per iteration. */
#define MAX_HOISTED_STRUCTS RAPIDC_MAX_HOISTED_STRUCTS
static Stmt *hoisted_struct_stmt[MAX_HOISTED_STRUCTS];
static int hoisted_struct_slot[MAX_HOISTED_STRUCTS];
static int hoisted_struct_count;

static int hoisted_struct_find(Stmt *s) {
    for (int i = 0; i < hoisted_struct_count; i++) {
        if (hoisted_struct_stmt[i] == s) return hoisted_struct_slot[i];
    }
    return -1;
}

static void hoist_struct_locals_stmt(Stmt *s) {
    if (!s) return;
    switch (s->kind) {
        case STMT_VAR_DECL:
        case STMT_CONST_DECL:
            /* M36: struct haritasi fonksiyon-yerel; bu dolasici her ic ice
               blogun struct-tipli yerellerine iner, o yuzden kayit burada. */
            /* (yerel struct adi haritasi bildirim uretilirken kaydedilir; bkz. STMT_VAR_DECL) */
            if (s->type == TYPE_STRUCT && hoisted_struct_count < MAX_HOISTED_STRUCTS) {
                StructDef *sd = s->struct_name ? struct_find(s->struct_name) : NULL;
                int base = new_tmp();
                ll_assign(ll_strf("%%t%d", base), 'l', "alloc8", 1, ll_strf("%d", sd && sd->size > 0 ? sd->size : 8));
                hoisted_struct_stmt[hoisted_struct_count] = s;
                hoisted_struct_slot[hoisted_struct_count] = base;
                hoisted_struct_count++;
            }
            break;
        case STMT_IF:
            for (Stmt *b = s->then_body; b; b = b->next) hoist_struct_locals_stmt(b);
            for (Stmt *b = s->else_body; b; b = b->next) hoist_struct_locals_stmt(b);
            break;
        case STMT_WHILE:
        case STMT_DO_WHILE:
        case STMT_FOR_IN:
            for (Stmt *b = s->body; b; b = b->next) hoist_struct_locals_stmt(b);
            break;
        case STMT_FOR:
            hoist_struct_locals_stmt(s->init);
            for (Stmt *b = s->body; b; b = b->next) hoist_struct_locals_stmt(b);
            break;
        case STMT_SWITCH:
            for (CaseClause *c = s->cases; c; c = c->next) {
                for (Stmt *b = c->body; b; b = b->next) hoist_struct_locals_stmt(b);
            }
            break;
        case STMT_MATCH:
            for (MatchArm *a = s->arms; a; a = a->next) {
                for (Stmt *b = a->body; b; b = b->next) hoist_struct_locals_stmt(b);
            }
            break;
        case STMT_DEFER:
            for (Stmt *b = s->body; b; b = b->next) hoist_struct_locals_stmt(b);
            break;
        default:
            break;
    }
}

static void hoist_struct_locals(Stmt *body) {
    for (Stmt *s = body; s; s = s->next) hoist_struct_locals_stmt(s);
}

static char *gen_expr(LocalTable *lt, Expr *e, char *buf, size_t bufsz);
static const char *int_norm_op(TypeKind t);
static char *int_norm(TypeKind t, char *v, char *buf, size_t bufsz);

/* M43: hata yonetimi yardimcilari. g_cur_ret_type gen_function'da ayarlanir;
   emit_zero_ret mevcut fonksiyonun tipine uygun "bos" donus uretir (hata
   yolunda deger onemsiz, rapid_err zaten set edilmistir). */
static TypeKind g_cur_ret_type = TYPE_VOID;
static StructDef *g_cur_ret_sd = NULL; /* A4: yapi donus tipinin tanimi */
static void emit_frees_from_depth(LocalTable *lt, int target, int skip);
static int g_scope_track = 0;
static void emit_scope_leave(void) {
    if (g_scope_track) { ll_call_begin(NULL, 0, "$rapidc_scope_leave"); ll_call_end(); }
}
static void emit_zero_ret(void) {
    emit_all_defers();
    emit_frees_from_depth(g_cur_lt, 0, -1);
    emit_scope_leave();
    switch (g_cur_ret_type) {
        case TYPE_VOID:   ll_ret(0, NULL); break;
        case TYPE_FLOAT:  ll_ret(0, "s_0"); break;
        case TYPE_DOUBLE: ll_ret(0, "d_0"); break;
        default:          ll_ret(0, "0"); break;
    }
}

static char *gen_expr_inner(LocalTable *lt, Expr *e, char *buf, size_t bufsz);

/* SECURITY/DoS: gen_expr_inner recurses once per AST nesting level with no
   bound. A few thousand levels of parenthesized nesting ((((1+1)+1)+1)...)
   exhausts the C call stack and crashes rapidc with SIGSEGV instead of a
   clean diagnostic -- reachable from any (possibly third-party/untrusted)
   .rapid source file, same threat model as the M38 link/C-yardimci hardening.
   This thin wrapper (every recursive call inside gen_expr_inner still goes
   through the public gen_expr name, so no call site needs to change) adds
   an explicit depth counter mirroring the MAX_LOCALS pattern local_add()
   already uses: past the limit, emit one error and fail the codegen pass
   via g_codegen_error instead of recursing further. */
#define MAX_EXPR_DEPTH RAPIDC_MAX_EXPR_DEPTH
static int g_expr_depth = 0;

static char *gen_expr_raw(LocalTable *lt, Expr *e, char *buf, size_t bufsz);
/* A2: deyim icinde disari verilmeyen liste sonuclari (f(x) argumani gibi) kaydedilir;
   deyim bitince serbest birakilir. Dongu kosullari ve &&/|| dallari kayit disidir. */
static char *gen_expr(LocalTable *lt, Expr *e, char *buf, size_t bufsz) {
    if (!e) return gen_expr_raw(lt, e, buf, bufsz);
    char *r = gen_expr_raw(lt, e, buf, bufsz);
    /* Dis (extern) C fonksiyonu dar tamsayi dondurur: 64-bit kayittaki ust
       bitler tanimsiz olabilir. Cagri sonucu her zaman kanonik hale getirilir. */
    if (r && e->kind == EXPR_CALL) {
        TypeKind ct = static_type_of(lt, e);
        if (int_norm_op(ct)) {
            char src[32], nb[32];
            snprintf(src, sizeof(src), "%s", r);
            char *n = int_norm(ct, src, nb, sizeof(nb));
            snprintf(buf, bufsz, "%s", n);
            r = buf;
        }
    }
    /* Liste literal'i deyimin dogrudan degeri degilse (arguman, operand...)
       yigindaki blok yerine heap'te bir liste basligi olur ve deyim bitince
       serbest birakilir. Dogrudan degerler kendi yollarinda sarilir. */
    if (r && e->slice_conv && !e->slice_literal) {
        char src[32];
        snprintf(src, sizeof(src), "%s", r);
        TypeKind st = static_type_of(lt, e);
        int isb = st == TYPE_BYTE_LIST || st == TYPE_BOOL_LIST ? 1 : 0;
        int h = new_tmp();
        /* Deger semantigi: dilim her zaman kendi verisini sahiplenir. */
        { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_slice_from_list_copy"); ll_call_arg('l', ll_strf("%s", src)); ll_call_arg('l', ll_strf("%d", isb)); ll_call_end(); }
        snprintf(buf, bufsz, "%%t%d", h);
        if (e != g_stmt_top && g_stmt_tmp_n < STMT_TMP_CAP) {
            g_stmt_tmp_name[g_stmt_tmp_n] = strdup(buf);
            g_stmt_tmp_type[g_stmt_tmp_n] = TYPE_SLICE;
            g_stmt_tmp_sname[g_stmt_tmp_n] = NULL;
            g_stmt_tmp_n++;
        }
        return buf;
    }
    if (r && e->kind == EXPR_ARRAY_LITERAL && e->slice_literal && e != g_stmt_top &&
        g_stmt_tmp_n < STMT_TMP_CAP) {
        g_stmt_tmp_name[g_stmt_tmp_n] = strdup(r);
        g_stmt_tmp_type[g_stmt_tmp_n] = TYPE_SLICE;
        g_stmt_tmp_sname[g_stmt_tmp_n] = NULL;
        g_stmt_tmp_n++;
    }
    if (r && e->kind == EXPR_ARRAY_LITERAL && e != g_stmt_top && !e->slice_literal) {
        TypeKind lit_t = static_type_of(lt, e);
        if (is_list_type(lit_t) && g_stmt_tmp_n < STMT_TMP_CAP) {
            char src[32];
            snprintf(src, sizeof(src), "%s", r);
            int h = new_tmp();
            TypeKind le = e->elem_type ? e->elem_type : TYPE_INT;
            if (le == TYPE_STRING) {
                { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_slist_new"); ll_call_arg('l', ll_strf("%s", src)); ll_call_arg('l', ll_strf("%d", e->elem_count)); ll_call_end(); }
                lit_t = TYPE_STRING_LIST;
            } else if (le == TYPE_STRUCT) {
                const char *sn = (e->elements && e->elements->expr && e->elements->expr->kind == EXPR_STRUCT_LITERAL) ? e->elements->expr->name : NULL;
                StructDef *sd = sn ? struct_find(sn) : NULL;
                { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_glist_new"); ll_call_arg('l', ll_strf("%s", src)); ll_call_arg('l', ll_strf("%d", e->elem_count)); ll_call_arg('l', ll_strf("%d", sd && sd->size > 0 ? sd->size : 8)); ll_call_end(); }
                lit_t = TYPE_STRUCT_LIST;
            } else if (lit_t == TYPE_BYTE_LIST || lit_t == TYPE_BOOL_LIST)
                { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_blist_new"); ll_call_arg('l', ll_strf("%s", src)); ll_call_arg('l', "0"); ll_call_end(); }
            else
                { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_list_new"); ll_call_arg('l', ll_strf("%s", src)); ll_call_arg('l', ll_strf("%d", e->elem_count)); ll_call_end(); }
            snprintf(buf, bufsz, "%%t%d", h);
            g_stmt_tmp_name[g_stmt_tmp_n] = strdup(buf);
            g_stmt_tmp_type[g_stmt_tmp_n] = lit_t;
            g_stmt_tmp_n++;
            return buf;
        }
    }
    if (r && e->kind == EXPR_CALL && e != g_stmt_top) {
        TypeKind t = static_type_of(lt, e);
        if (t == TYPE_STRUCT && g_stmt_tmp_n < STMT_TMP_CAP) {
            /* A4: yapi donus degeri: kabugu ve liste alanlari deyim sonunda serbest birakilir. */
            const char *rsn = e->name ? fn_ret_struct_name(e->name) : NULL;
            g_stmt_tmp_name[g_stmt_tmp_n] = strdup(r);
            g_stmt_tmp_type[g_stmt_tmp_n] = TYPE_STRUCT;
            g_stmt_tmp_sname[g_stmt_tmp_n] = rsn ? strdup(rsn) : NULL;
            g_stmt_tmp_n++;
        } else if ((is_list_type(t) || t == TYPE_SLICE || (t == TYPE_STRING && !is_static_str_call(e))) && g_stmt_tmp_n < STMT_TMP_CAP) {
            g_stmt_tmp_name[g_stmt_tmp_n] = strdup(r);
            g_stmt_tmp_type[g_stmt_tmp_n] = t;
            g_stmt_tmp_sname[g_stmt_tmp_n] = NULL;
            g_stmt_tmp_n++;
        }
    }
    return r;
}
static void flush_stmt_tmps(int base);
/* Kapsamli degerlendirme: dongu kosulu ve &&/|| operandi. Deger hesaplanir,
   sonra o degerin uretildigi blokta bu ifadenin liste gecicileri serbest
   birakilir (kosul her iterasyonda, operand kendi dalinda calistigi icin). */
static char *gen_expr_noreg(LocalTable *lt, Expr *e, char *buf, size_t bufsz) {
    int base = g_stmt_tmp_n;
    char *r = gen_expr(lt, e, buf, bufsz);
    flush_stmt_tmps(base);
    return r;
}

static char *gen_expr_raw(LocalTable *lt, Expr *e, char *buf, size_t bufsz) {
    if (++g_expr_depth > MAX_EXPR_DEPTH) {
        if (!g_codegen_error)
            fprintf(stderr, "rapidc: codegen: expression nested too deeply (limit %d)\n", MAX_EXPR_DEPTH);
        g_codegen_error = 1;
        g_expr_depth--;
        snprintf(buf, bufsz, "%%t0");
        return buf;
    }
    char *r = gen_expr_inner(lt, e, buf, bufsz);
    g_expr_depth--;
    return r;
}

/* Emits a struct literal's field initializers directly into an
   already-allocated destination slot (basebuf), with no alloc8 of its own.
   Factored out of EXPR_STRUCT_LITERAL so STMT_VAR_DECL can target its
   hoisted per-declaration-site slot (BUG-3 fix) without going through an
   intermediate block that would itself leak stack on every loop
   iteration. */
static char *list_take(LocalTable *lt, Expr *src, TypeKind t, char *val, char *obuf, size_t osz,
                       const char *dst_name, int dst_depth);
static int struct_has_lists(StructDef *sd);
static char *str_own(Expr *src, char *val, char *obuf, size_t osz);
static void emit_struct_list_copies(StructDef *sd, const char *base);
static void gen_struct_literal_into(LocalTable *lt, Expr *e, StructDef *sd, const char *basebuf) {
    emit_struct_zero(sd, basebuf);
    for (StructLiteralField *fl = e->struct_fields; fl; fl = fl->next) {
        Field *fd = struct_field_find(sd, fl->field);
        if (fd && fd->type == TYPE_STRUCT) {
            StructDef *fsd = fd->struct_name ? struct_find(fd->struct_name) : NULL;
            int faddr = new_tmp();
            ll_assign(ll_strf("%%t%d", faddr), 'l', "add", 2, ll_strf("%s", basebuf), ll_strf("%d", fd->offset));
            char faddrbuf[32];
            snprintf(faddrbuf, sizeof(faddrbuf), "%%t%d", faddr);
            if (fl->value->kind == EXPR_STRUCT_LITERAL) {
                /* Bugfix (same root cause as BUG-3/BUG-5): a nested
                   struct-literal field (`Outer{ inner: Inner{...}, ... }`)
                   must generate its fields directly into the parent's
                   field slot, not through gen_expr's general
                   EXPR_STRUCT_LITERAL case — that path always alloc8's its
                   own fresh temp block for the nested literal before this
                   function copies out of it, and that intermediate block
                   is exactly the same function-lifetime, never-freed
                   allocation BUG-3 already fixed for the *outer* literal.
                   Inside a loop (`var tmp: Outer = Outer{inner: Inner{...},
                   ...};` re-evaluated every iteration), that leaked block
                   accumulates once per iteration same as the original
                   BUG-3 repro, just one nesting level down. Generating
                   straight into the field's own slot (already reserved as
                   part of the outer struct's storage) avoids the
                   intermediate block entirely. */
                StructDef *lit_sd = fsd ? fsd : (fl->value->name ? struct_find(fl->value->name) : NULL);
                gen_struct_literal_into(lt, fl->value, lit_sd, faddrbuf);
            } else {
                char vbuf[32];
                char *v = gen_expr(lt, fl->value, vbuf, sizeof(vbuf));
                emit_struct_copy_into(fsd, faddrbuf, v);
                /* String-concat leak fix: v is now stored into the
                   field's slot and survives; any other strcat
                   intermediate this one field's initializer expression
                   produced is dead. Freeing per-field (rather than once
                   for the whole literal) keeps this safe to call from
                   gen_stmt's VAR_DECL/ASSIGN struct-literal paths, which
                   bypass gen_stmt's own single end-of-statement cleanup. */
                strcat_tmp_free_all_except(v);
            }
        } else if (fd && (fd->type == TYPE_FLOAT || fd->type == TYPE_DOUBLE)) {
            /* float/double skaler alan: kendi genisliginde yaz (storel degil) */
            char vbuf[32];
            char *v = gen_expr(lt, fl->value, vbuf, sizeof(vbuf));
            TypeKind rt = static_type_of(lt, fl->value);
            if (fd->type == TYPE_FLOAT && rt == TYPE_DOUBLE) {
                int w = new_tmp();
                ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", v));
                snprintf(vbuf, sizeof(vbuf), "%%t%d", w); v = vbuf;
            } else if (fd->type == TYPE_DOUBLE && rt == TYPE_FLOAT) {
                int w = new_tmp();
                ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", v));
                snprintf(vbuf, sizeof(vbuf), "%%t%d", w); v = vbuf;
            }
            int faddr = new_tmp();
            ll_assign(ll_strf("%%t%d", faddr), 'l', "add", 2, ll_strf("%s", basebuf), ll_strf("%d", fd->offset));
            ll_store(ll_strf("%s", fd->type == TYPE_FLOAT ? "stores" : "stored"), ll_strf("%s", v), ll_strf("%%t%d", faddr));
        } else {
            char vbuf[32], sbuf[32], lb[32];
            Expr *sv_top = g_stmt_top;
            g_stmt_top = fl->value; /* liste/string alani: deger burada sahiplenilir */
            char *v = gen_expr(lt, fl->value, vbuf, sizeof(vbuf));
            g_stmt_top = sv_top;
            if (fd && fd->type == TYPE_STRING) v = str_own(fl->value, v, sbuf, sizeof(sbuf));
            if (fd && is_list_type(fd->type)) {
                /* A3: liste alani: yapi sahip olacak sekilde heap'e alinir. */
                v = list_take(lt, fl->value, fd->type, v, lb, sizeof(lb), NULL, 0);
            }
            emit_store_typed(basebuf, fd ? fd->offset : 0, fd ? fd->type : TYPE_INT, v);
            strcat_tmp_free_all_except(v);
        }
    }
}

static void mark_addr_taken_stmt(LocalTable *lt, Stmt *s) {
    if (!s) return;
    switch (s->kind) {
        case STMT_VAR_DECL:
        case STMT_CONST_DECL:
            mark_addr_taken_expr(lt, s->expr);
            break;
        case STMT_RETURN:
        case STMT_FAIL: /* M43 */
            mark_addr_taken_expr(lt, s->expr);
            break;
        case STMT_EXPR:
            mark_addr_taken_expr(lt, s->expr);
            break;
        case STMT_IF:
            mark_addr_taken_expr(lt, s->expr);
            for (Stmt *b = s->then_body; b; b = b->next) mark_addr_taken_stmt(lt, b);
            if (s->else_body) {
                if (s->else_body->kind == STMT_IF && s->else_body->next == NULL) {
                    mark_addr_taken_stmt(lt, s->else_body);
                } else {
                    for (Stmt *b = s->else_body; b; b = b->next) mark_addr_taken_stmt(lt, b);
                }
            }
            break;
        case STMT_ASSIGN:
            mark_addr_taken_expr(lt, s->expr);
            break;
        case STMT_INDEX_ASSIGN:
            mark_addr_taken_expr(lt, s->target);
            mark_addr_taken_expr(lt, s->index);
            mark_addr_taken_expr(lt, s->value);
            break;
        case STMT_DEREF_ASSIGN:
            mark_addr_taken_expr(lt, s->target);
            mark_addr_taken_expr(lt, s->value);
            break;
        case STMT_WHILE:
        case STMT_DO_WHILE:
            mark_addr_taken_expr(lt, s->expr);
            for (Stmt *b = s->body; b; b = b->next) mark_addr_taken_stmt(lt, b);
            break;
        case STMT_FOR:
            mark_addr_taken_stmt(lt, s->init);
            mark_addr_taken_expr(lt, s->expr);
            mark_addr_taken_stmt(lt, s->post);
            for (Stmt *b = s->body; b; b = b->next) mark_addr_taken_stmt(lt, b);
            break;
        case STMT_FOR_IN:
            mark_addr_taken_expr(lt, s->expr);
            for (Stmt *b = s->body; b; b = b->next) mark_addr_taken_stmt(lt, b);
            break;
        case STMT_SWITCH:
            mark_addr_taken_expr(lt, s->expr);
            for (CaseClause *c = s->cases; c; c = c->next) {
                if (c->value) mark_addr_taken_expr(lt, c->value);
                for (Stmt *b = c->body; b; b = b->next) mark_addr_taken_stmt(lt, b);
            }
            break;
        case STMT_DEFER:
            for (Stmt *b = s->body; b; b = b->next) mark_addr_taken_stmt(lt, b);
            break;
        default:
            break;
    }
}

static void mark_addr_taken(LocalTable *lt, Stmt *body) {
    for (Stmt *s = body; s; s = s->next) {
        mark_addr_taken_stmt(lt, s);
    }
}

static int gen_stmt(LocalTable *lt, Stmt *s);

/* Emits a sequence of statements. Returns 1 if the block is guaranteed to terminate (return). */
/* ---- A1: liste sahipligi yardimcilari ---- */

static void lr_record(const char *name, Expr *e) {
    for (int i = 0; i < lr_count; i++) {
        if (strcmp(lr_name[i], name) == 0) { lr_expr[i] = e; return; }
    }
    if (lr_count >= LR_CAP) { lr_overflow = 1; return; }
    lr_name[lr_count] = (char *)name;
    lr_expr[lr_count] = e;
    lr_count++;
}

/* e, bu isim icin metindeki son referans mi? Tablo tasarsa guvenli tarafta
   kalinir: hic tasima yapilmaz (kopya). */
static int lr_is_last(Expr *e) {
    if (lr_overflow || !e || e->kind != EXPR_IDENT) return 0;
    for (int i = 0; i < lr_count; i++) {
        if (strcmp(lr_name[i], e->name) == 0) return lr_expr[i] == e;
    }
    return 0;
}

static void lr_walk_stmt(Stmt *s);
static void lr_walk_expr(Expr *e) {
    if (!e) return;
    if (e->kind == EXPR_IDENT) lr_record(e->name, e);
    lr_walk_expr(e->lhs);
    lr_walk_expr(e->rhs);
    lr_walk_expr(e->arg);
    for (ExprList *a = e->args; a; a = a->next) lr_walk_expr(a->expr);
    for (ExprList *a = e->elements; a; a = a->next) lr_walk_expr(a->expr);
    for (StructLiteralField *f = e->struct_fields; f; f = f->next) lr_walk_expr(f->value);
}
static void lr_walk_stmt(Stmt *s) {
    for (; s; s = s->next) {
        if (s->name && (s->kind == STMT_ASSIGN || s->kind == STMT_INC || s->kind == STMT_DEC ||
                        s->kind == STMT_VAR_DECL || s->kind == STMT_CONST_DECL || s->kind == STMT_FOR_IN))
            lr_record(s->name, NULL);
        lr_walk_expr(s->expr);
        lr_walk_expr(s->target);
        lr_walk_expr(s->index);
        lr_walk_expr(s->value);
        lr_walk_stmt(s->then_body);
        lr_walk_stmt(s->else_body);
        lr_walk_stmt(s->body);
        lr_walk_stmt(s->init);
        lr_walk_stmt(s->post);
        for (CaseClause *c = s->cases; c; c = c->next) {
            lr_walk_expr(c->value);
            lr_walk_stmt(c->body);
        }
        for (MatchArm *a = s->arms; a; a = a->next) lr_walk_stmt(a->body);
    }
}

/* Govdede bir isim degistiriliyor mu? (push(name, ...) ya da name = ...) */
static int pm_hit;
static const char *pm_name;
static void pm_expr(Expr *e);
static void pm_stmt(Stmt *s);
static void pm_expr(Expr *e) {
    if (!e) return;
    if (e->kind == EXPR_CALL && e->name && strcmp(e->name, "push") == 0 && e->args &&
        e->args->expr && e->args->expr->kind == EXPR_IDENT && strcmp(e->args->expr->name, pm_name) == 0)
        pm_hit = 1;
    pm_expr(e->lhs);
    pm_expr(e->rhs);
    pm_expr(e->arg);
    for (ExprList *a = e->args; a; a = a->next) pm_expr(a->expr);
    for (ExprList *a = e->elements; a; a = a->next) pm_expr(a->expr);
    for (StructLiteralField *f = e->struct_fields; f; f = f->next) pm_expr(f->value);
}
static void pm_stmt(Stmt *s) {
    for (; s; s = s->next) {
        if (s->kind == STMT_ASSIGN && s->name && strcmp(s->name, pm_name) == 0) pm_hit = 1;
        pm_expr(s->expr);
        pm_expr(s->target);
        pm_expr(s->index);
        pm_expr(s->value);
        pm_stmt(s->then_body);
        pm_stmt(s->else_body);
        pm_stmt(s->body);
        pm_stmt(s->init);
        pm_stmt(s->post);
        for (CaseClause *c = s->cases; c; c = c->next) { pm_expr(c->value); pm_stmt(c->body); }
    }
}
static int param_mutated(Stmt *body, const char *name) {
    pm_hit = 0;
    pm_name = name;
    pm_stmt(body);
    return pm_hit;
}

static int is_param_index(LocalTable *lt, int idx) { (void)lt; return idx < g_fn_nparams; }

static void struct_decl_ownership(LocalTable *lt, Stmt *s, const char *basebuf) {
    StructDef *sd = s->struct_name ? struct_find(s->struct_name) : struct_of_var(s->name);
    if (!sd || !struct_has_lists(sd)) return;
    if (local_find(lt, s->name) < 0 && lt->count < MAX_LOCALS)
        local_add(lt, s->name, TYPE_STRUCT, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
    int idx = local_find(lt, s->name);
    if (idx < 0) return;
    lt->elem_struct_names[idx] = (char *)sd->name;
    if (!s->expr) { lt->owned[idx] = 0; return; }
    Expr *x = s->expr;
    if (x->kind == EXPR_STRUCT_LITERAL || x->kind == EXPR_CALL) {
        /* taze: literal'in listeleri zaten heap'te; cagri sonucu da sahipli */
    } else {
        int si = (x->kind == EXPR_IDENT) ? local_find(lt, x->name) : -1;
        if (si >= 0 && lt->owned[si] && lt->types[si] == TYPE_STRUCT &&
            lr_is_last(x) && g_block_depth == lt->decl_depth[si] && lt->views[si] == 0) {
            lt->owned[si] = 0;            /* tasima: baytlar zaten kopyalandi */
        } else {
            emit_struct_list_copies(sd, basebuf); /* derin kopya: alanlar bize ait */
        }
    }
    lt->owned[idx] = 1;
    lt->decl_depth[idx] = g_block_depth;
}

/* Yapi parametresi degistiriliyor mu? (name.f = ... ya da push(name.f, ...)) */
static int sp_hit;
static const char *sp_name;
static void sp_expr(Expr *e);
static void sp_stmt(Stmt *s);
static void sp_expr(Expr *e) {
    if (!e) return;
    if (e->kind == EXPR_CALL && e->name && strcmp(e->name, "push") == 0 && e->args &&
        e->args->expr && e->args->expr->kind == EXPR_FIELD && e->args->expr->lhs &&
        e->args->expr->lhs->kind == EXPR_IDENT && strcmp(e->args->expr->lhs->name, sp_name) == 0)
        sp_hit = 1;
    sp_expr(e->lhs);
    sp_expr(e->rhs);
    sp_expr(e->arg);
    for (ExprList *a = e->args; a; a = a->next) sp_expr(a->expr);
    for (ExprList *a = e->elements; a; a = a->next) sp_expr(a->expr);
    for (StructLiteralField *f = e->struct_fields; f; f = f->next) sp_expr(f->value);
}
static void sp_stmt(Stmt *s) {
    for (; s; s = s->next) {
        if (s->kind == STMT_FIELD_ASSIGN && s->target && s->target->kind == EXPR_IDENT &&
            strcmp(s->target->name, sp_name) == 0)
            sp_hit = 1;
        sp_expr(s->expr);
        sp_expr(s->target);
        sp_expr(s->index);
        sp_expr(s->value);
        sp_stmt(s->then_body);
        sp_stmt(s->else_body);
        sp_stmt(s->body);
        sp_stmt(s->init);
        sp_stmt(s->post);
        for (CaseClause *c = s->cases; c; c = c->next) { sp_expr(c->value); sp_stmt(c->body); }
    }
}
static int sp_mutated(Stmt *body, const char *name) {
    sp_hit = 0;
    sp_name = name;
    sp_stmt(body);
    return sp_hit;
}

/* A5: ham alloc yerelleri. `var p = alloc(..)` ne free(p) ile elle ne de
   disari kacisla (donus, cagri argumani, baska yere atama, &p) bagli degilse
   derleyici onu sahipli sayar ve kapsam/return/break/continue cikislarinda
   deterministik olarak rapidc_free ile birakir. Kacis analizi muhafazakardir:
   supheli durumda otomatik serbest birakma yapilmaz, kullaniciya birakilir. */
static const char *ak_name;
static int ak_freed, ak_escaped, ak_reassigned;
#define MAX_AUTO_PTRS 256
static const char *g_auto_ptrs[MAX_AUTO_PTRS];
static int g_auto_ptr_n = 0;
static int auto_ptr_find(const char *name) {
    for (int i = 0; i < g_auto_ptr_n; i++)
        if (strcmp(g_auto_ptrs[i], name) == 0) return 1;
    return 0;
}
static void ak_expr(Expr *e);
static void ak_stmt(Stmt *s);
static int ak_is_name(Expr *e) { return e && e->kind == EXPR_IDENT && strcmp(e->name, ak_name) == 0; }
static void ak_expr(Expr *e) {
    if (!e) return;
    if (e->kind == EXPR_ADDR_OF && ak_is_name(e->arg)) ak_escaped = 1;
    if (e->kind == EXPR_CALL && e->name) {
        if (strcmp(e->name, "free") == 0 && e->args && ak_is_name(e->args->expr)) ak_freed = 1;
        else for (ExprList *a = e->args; a; a = a->next) if (ak_is_name(a->expr)) ak_escaped = 1;
    }
    if (e->kind == EXPR_IO_OUT_CALL || e->kind == EXPR_IO_IN_CALL ||
        e->kind == EXPR_IO_FORMAT_CALL || e->kind == EXPR_IO_SYSCALL_CALL) {
        for (ExprList *a = e->args; a; a = a->next) if (ak_is_name(a->expr)) ak_escaped = 1;
    }
    ak_expr(e->lhs); ak_expr(e->rhs); ak_expr(e->arg);
    for (ExprList *a = e->args; a; a = a->next) ak_expr(a->expr);
    for (ExprList *a = e->elements; a; a = a->next) { if (ak_is_name(a->expr)) ak_escaped = 1; ak_expr(a->expr); }
    for (StructLiteralField *f = e->struct_fields; f; f = f->next) { if (ak_is_name(f->value)) ak_escaped = 1; ak_expr(f->value); }
}
static void ak_stmt(Stmt *s) {
    for (; s; s = s->next) {
        if (s->kind == STMT_RETURN && ak_is_name(s->expr)) ak_escaped = 1;
        if (s->kind == STMT_ASSIGN) {
            if (s->name && strcmp(s->name, ak_name) == 0) ak_reassigned = 1;
            if (ak_is_name(s->expr)) ak_escaped = 1;
        }
        if ((s->kind == STMT_VAR_DECL || s->kind == STMT_CONST_DECL) && ak_is_name(s->expr)) ak_escaped = 1;
        if ((s->kind == STMT_FIELD_ASSIGN || s->kind == STMT_INDEX_ASSIGN) && ak_is_name(s->value)) ak_escaped = 1;
        ak_expr(s->expr); ak_expr(s->target); ak_expr(s->index); ak_expr(s->value);
        ak_stmt(s->then_body); ak_stmt(s->else_body); ak_stmt(s->body); ak_stmt(s->init); ak_stmt(s->post);
        for (CaseClause *c = s->cases; c; c = c->next) { ak_expr(c->value); ak_stmt(c->body); }
        for (MatchArm *a = s->arms; a; a = a->next) ak_stmt(a->body);
    }
}
static void ak_check_allocs(Stmt *body) {
    for (Stmt *s = body; s; s = s->next) {
        /* ic bloklari da tara: bildirim her derinlikte olabilir */
        ak_check_allocs(s->then_body); ak_check_allocs(s->else_body); ak_check_allocs(s->body);
        if (s->kind == STMT_VAR_DECL && s->expr && s->expr->kind == EXPR_CALL && s->expr->name &&
            strcmp(s->expr->name, "alloc") == 0 && s->type == TYPE_PTR) {
            ak_name = s->name; ak_freed = 0; ak_escaped = 0; ak_reassigned = 0;
            ak_stmt(body);
            if (!ak_freed && !ak_escaped && !ak_reassigned && g_auto_ptr_n < MAX_AUTO_PTRS)
                g_auto_ptrs[g_auto_ptr_n++] = s->name;
        }
    }
}

static void mark_owned(LocalTable *lt, const char *name) {
    int idx = local_find(lt, name);
    if (idx >= 0) { lt->owned[idx] = 1; lt->decl_depth[idx] = g_block_depth; }
}

/* M73: `var t: string = "literal";` bildiriminde t fonksiyon govdesi boyunca
   yalnizca okunuyorsa (len(t), t[i] okuma, t + x) literal kopyalanmaz;
   t dogrudan statik literal isaretcisini tasir (owned = 2). Boylece sicak
   dongudeki her turda strdup/free maliyeti kalkar. Yazma, free, adres alma,
   baska fonksiyona arguman gecme veya return varsa kopya yolu korunur. */
static int sro_expr(Expr *e, const char *name, int allow_ident);
static int sro_expr_list(ExprList *l, const char *name, int allow_ident) {
    for (; l; l = l->next) if (!sro_expr(l->expr, name, allow_ident)) return 0;
    return 1;
}
static int sro_expr(Expr *e, const char *name, int allow_ident) {
    if (!e) return 1;
    if (e->kind == EXPR_IDENT) {
        if (e->name && strcmp(e->name, name) == 0) return allow_ident;
        return 1;
    }
    if (e->kind == EXPR_BINOP || e->kind == EXPR_LOGAND || e->kind == EXPR_LOGOR)
        return sro_expr(e->lhs, name, 1) && sro_expr(e->rhs, name, 1);
    if (e->kind == EXPR_INDEX)
        return sro_expr(e->lhs, name, 1) && sro_expr(e->rhs, name, 0);
    if (e->kind == EXPR_CALL) {
        /* len(t) saf okuma; diger cagrilarda t baska bir yere kacabilir. */
        if (e->name && strcmp(e->name, "len") == 0)
            return sro_expr_list(e->args, name, 1);
        if (e->lhs && !sro_expr(e->lhs, name, 0)) return 0;
        return sro_expr_list(e->args, name, 0);
    }
    if (e->kind == EXPR_FIELD)
        return sro_expr(e->lhs, name, 0);
    if (e->kind == EXPR_IO_OUT_CALL)
        return sro_expr(e->arg, name, 0);
    if (e->kind == EXPR_IO_FORMAT_CALL)
        return sro_expr(e->lhs, name, 0) && sro_expr_list(e->args, name, 0);
    if (e->kind == EXPR_IO_SYSCALL_CALL)
        return sro_expr_list(e->args, name, 0);
    if (e->kind == EXPR_ARRAY_LITERAL)
        return sro_expr_list(e->elements, name, 0);
    if (e->kind == EXPR_STRUCT_LITERAL) {
        for (StructLiteralField *f = e->struct_fields; f; f = f->next)
            if (!sro_expr(f->value, name, 0)) return 0;
        return 1;
    }
    if (!sro_expr(e->lhs, name, 0)) return 0;
    if (!sro_expr(e->rhs, name, 0)) return 0;
    if (!sro_expr(e->arg, name, 0)) return 0;
    return sro_expr_list(e->args, name, 0);
}
static int sro_stmt_skip(Stmt *s, const char *name, Stmt *skip_decl) {
    for (; s; s = s->next) {
        switch (s->kind) {
            case STMT_VAR_DECL:
            case STMT_CONST_DECL:
                if (s != skip_decl) {
                    if (s->name && strcmp(s->name, name) == 0) return 0; /* golgeleme */
                    if (!sro_expr(s->expr, name, 0)) return 0;
                }
                break;
            case STMT_ASSIGN:
                if (s->name && strcmp(s->name, name) == 0) return 0;
                if (!sro_expr(s->expr, name, 0)) return 0;
                break;
            case STMT_INDEX_ASSIGN:
                if (s->target && s->target->kind == EXPR_IDENT && s->target->name &&
                    strcmp(s->target->name, name) == 0) return 0;
                if (!sro_expr(s->target, name, 0)) return 0;
                if (!sro_expr(s->index, name, 0)) return 0;
                if (!sro_expr(s->value, name, 0)) return 0;
                break;
            case STMT_FIELD_ASSIGN:
                if (s->target && s->target->kind == EXPR_IDENT && s->target->name &&
                    strcmp(s->target->name, name) == 0) return 0;
                if (!sro_expr(s->target, name, 0)) return 0;
                if (!sro_expr(s->value, name, 0)) return 0;
                break;
            case STMT_INC:
            case STMT_DEC:
                if (s->name && strcmp(s->name, name) == 0) return 0;
                break;
            default: break;
        }
        if (!sro_expr(s->expr, name, 0)) return 0;
        if (!sro_expr(s->target, name, 0)) return 0;
        if (!sro_expr(s->index, name, 0)) return 0;
        if (!sro_expr(s->value, name, 0)) return 0;
        if (!sro_stmt_skip(s->then_body, name, skip_decl)) return 0;
        if (!sro_stmt_skip(s->else_body, name, skip_decl)) return 0;
        if (!sro_stmt_skip(s->body, name, skip_decl)) return 0;
        if (!sro_stmt_skip(s->init, name, skip_decl)) return 0;
        if (!sro_stmt_skip(s->post, name, skip_decl)) return 0;
        for (CaseClause *c = s->cases; c; c = c->next) {
            if (!sro_expr(c->value, name, 0)) return 0;
            if (!sro_stmt_skip(c->body, name, skip_decl)) return 0;
        }
        for (MatchArm *a = s->arms; a; a = a->next) {
            if (!sro_stmt_skip(a->body, name, skip_decl)) return 0;
        }
    }
    return 1;
}

/* A5: dilim degeri alir. Son referans + ayni blok + gorunum yoksa tasima
   (O(1)); aksi halde veri derin kopyasi (O(n)). Baslik paylasimi (gorunum)
   KASTEN YOKTUR: dilim deger semantigi, kopyadan sonra bir tarafda yapilan
   her turlu oge/alan yazmasinin diger tarafi etkilememesini gerektirir. */
static char *slice_take(LocalTable *lt, Expr *src, char *val, char *obuf, size_t osz,
                        const char *dst_name, int dst_depth) {
    (void)dst_name; (void)dst_depth;
    if (src->kind == EXPR_CALL ||
        (src->kind == EXPR_ARRAY_LITERAL && src->slice_literal)) {
        g_take_kind = 0;
        return val;
    }
    if (src->kind == EXPR_IDENT) {
        int si = local_find(lt, src->name);
        if (si >= 0 && lt->types[si] == TYPE_SLICE) {
            if (lt->owned[si] && lr_is_last(src) &&
                g_block_depth == lt->decl_depth[si] && lt->views[si] == 0) {
                lt->owned[si] = 0;
                g_take_kind = 1;
                return val;
            }
            int esz;
            if (lt->elem_types[si] == TYPE_STRUCT) {
                StructDef *sd = lt->elem_struct_names[si] ? struct_find(lt->elem_struct_names[si]) : NULL;
                esz = (sd && sd->size > 0) ? sd->size : 8;
            } else {
                esz = type_size(lt->elem_types[si] ? lt->elem_types[si] : TYPE_INT);
            }
            int c = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_slice_copy_stride"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_end(); }
            snprintf(obuf, osz, "%%t%d", c);
            g_take_kind = 2;
            return obuf;
        }
    }
    int esz = slice_elem_size(lt, src);
    int c = new_tmp();
    { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_slice_copy_stride"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_end(); }
    snprintf(obuf, osz, "%%t%d", c);
    g_take_kind = 2;
    return obuf;
}

/* Yeni bir liste degeri uretir: `val` (kaynak ifadenin degeri) taze bir
   sahiplik tasiyorsa oldugu gibi kalir. Kaynak sahipli bir yerel ise ve bu,
   son referans ve ayni blok derinligi ise TASIMA yapilir (kaynak artik
   sahip degildir). Diger durumlarda kopyalanir (O(n)). Donen isim, yeni
   sahibin degeridir. */
static char *list_take(LocalTable *lt, Expr *src, TypeKind t, char *val, char *obuf, size_t osz,
                       const char *dst_name, int dst_depth) {
    g_take_kind = 2;
    if (src->kind == EXPR_ARRAY_LITERAL) {
        /* Literal, yigindaki gecici blok olarak gelir; sahip olan kisim heap'te
           bir liste basligi ister (bildirim yolu zaten boyle yapar). */
        int h = new_tmp();
        if (t == TYPE_BYTE_LIST || t == TYPE_BOOL_LIST)
            { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_blist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', "0"); ll_call_end(); }
        else if (t == TYPE_STRING_LIST)
            { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_slist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", src->elem_count)); ll_call_end(); }
        else if (t == TYPE_STRUCT_LIST)
            { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_glist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", src->elem_count)); ll_call_arg('l', ll_strf("%d", list_stride_for(lt, src, t))); ll_call_end(); }
        else
            { ll_call_begin(ll_strf("%%t%d", h), 'l', "$rapidc_list_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", src->elem_count)); ll_call_end(); }
        snprintf(obuf, osz, "%%t%d", h);
        g_take_kind = 0;
        return obuf;
    }
    if (src->kind == EXPR_CALL) { g_take_kind = 0; return val; }
    int si = (src->kind == EXPR_IDENT) ? local_find(lt, src->name) : -1;
    if (si >= 0 && lt->owned[si] && is_list_type(lt->types[si]) &&
        lr_is_last(src) && g_block_depth == lt->decl_depth[si] && lt->views[si] == 0) {
        lt->owned[si] = 0;
        g_take_kind = 1;
        return val;
    }
    /* Deger semantigi: kopya her zaman bagimsiz olmalidir; baslik paylasimi
       (gorunum) KASTEN YOKTUR. Boylece kopyalardan birine yapilan her turlu
       yazma (push, eleman/alan atamasi, cagri) diger kopyayi etkilemez.
       D1 tasima (son referans + ayni blok) korunur. */
    (void)dst_name; (void)dst_depth;
    int c = new_tmp();
    if (t == TYPE_STRUCT_LIST) {
        { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_glist_copy"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", list_stride_for(lt, src, t))); ll_call_end(); }
    } else {
        { ll_call_begin(ll_strf("%%t%d", c), 'l', ll_strf("$%s", list_copy_fn(t))); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
    }
    snprintf(obuf, osz, "%%t%d", c);
    return obuf;
}

/* A4: string sahipligi. Her string yerel degeri sahiplidir ve heap'tedir:
   taze sonuclar (+ birlestirme, cagri, io::in) oldugu gibi; literal ve
   diger her kaynak rapidc_strcat(s, NULL) ile kopyalanir (NULL = ""). Tasima
   ve gorunum yoktur; boylece sahiplik bayragi her yolda ayni kalir. */
static char *str_own(Expr *src, char *val, char *obuf, size_t osz) {
    if ((src->kind == EXPR_BINOP || src->kind == EXPR_CALL || src->kind == EXPR_IO_IN_CALL) &&
        !is_static_str_call(src)) {
        g_take_kind = 0;
        return val;
    }
    int c = new_tmp();
    { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_strdup_nn"); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
    snprintf(obuf, osz, "%%t%d", c);
    g_take_kind = 2;
    return obuf;
}

static void emit_list_free_var(LocalTable *lt, int idx) {
    int t = new_tmp();
    ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("%%v_%s", lt->names[idx]));
    { ll_call_begin(NULL, 0, ll_strf("$%s", list_free_fn(lt->types[idx]))); ll_call_arg('l', ll_strf("%%t%d", t)); ll_call_end(); }
}
static void emit_slice_free_var(LocalTable *lt, int idx) {
    int t = new_tmp();
    ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("%%v_%s", lt->names[idx]));
    { ll_call_begin(NULL, 0, "$rapidc_slice_free"); ll_call_arg('l', ll_strf("%%t%d", t)); ll_call_end(); }
}

/* Bir blogun dogrudan bildirimlerini SONDAN BASA serbest birakir (ters
   bildirim sirasi). emit: kod uret. clear: blok bitti, sahipligi kapat.
   skip: bu indeks atlanir (return degeri olarak disari gidiyor). */
/* A3: yapi alanlarindaki listeler. Yapi, liste alanlarinin sahibidir. */
static int struct_has_lists(StructDef *sd) {
    if (!sd) return 0;
    for (Field *f = sd->fields; f; f = f->next)
        if (is_list_type(f->type) || f->type == TYPE_STRING) return 1;
    return 0;
}
/* base: yapinin taban isaretcisi (SSA ismi ya da gecici). Alanlar ters sirada. */
static void emit_struct_list_frees(StructDef *sd, const char *base) {
    Field *arr[64];
    int n = 0;
    for (Field *f = sd->fields; f && n < 64; f = f->next)
        if (is_list_type(f->type) || f->type == TYPE_STRING) arr[n++] = f;
    for (int i = n - 1; i >= 0; i--) {
        int a = new_tmp(), v = new_tmp();
        ll_assign(ll_strf("%%t%d", a), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", arr[i]->offset));
        ll_assign(ll_strf("%%t%d", v), 'l', "loadl", 1, ll_strf("%%t%d", a));
        ll_call_begin(NULL, 0, ll_strf("$%s", arr[i]->type == TYPE_STRING ? "rapidc_free" : list_free_fn(arr[i]->type))); ll_call_arg('l', ll_strf("%%t%d", v)); ll_call_end();
    }
}
/* Derin kopya: her liste alani icin yeni bir baslik (O(toplam eleman)). */
static void emit_struct_list_copies(StructDef *sd, const char *base) {
    for (Field *f = sd->fields; f; f = f->next) {
        if (!is_list_type(f->type) && f->type != TYPE_STRING) continue;
        int a = new_tmp(), v = new_tmp(), c = new_tmp();
        ll_assign(ll_strf("%%t%d", a), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", f->offset));
        ll_assign(ll_strf("%%t%d", v), 'l', "loadl", 1, ll_strf("%%t%d", a));
        if (f->type == TYPE_STRUCT_LIST) {
            StructDef *fsd = f->elem_struct_name ? struct_find(f->elem_struct_name) : NULL;
            ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_glist_copy"); ll_call_arg('l', ll_strf("%%t%d", v)); ll_call_arg('l', ll_strf("%d", fsd && fsd->size > 0 ? fsd->size : 8)); ll_call_end();
        } else {
            ll_call_begin(ll_strf("%%t%d", c), 'l', ll_strf("$%s", f->type == TYPE_STRING ? "rapidc_strdup_nn" : list_copy_fn(f->type))); ll_call_arg('l', ll_strf("%%t%d", v)); ll_call_end();
        }
        ll_store("storel", ll_strf("%%t%d", c), ll_strf("%%t%d", a));
    }
}
/* Sahipli yerel degiskeni serbest birakir: liste ya da liste alani olan yapi. */
static void emit_free_owned_local(LocalTable *lt, int idx) {
    if (lt->types[idx] == TYPE_STRING || lt->types[idx] == TYPE_PTR) {
        int t = new_tmp();
        ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("%%v_%s", lt->names[idx]));
        { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%%t%d", t)); ll_call_end(); }
    } else if (lt->types[idx] == TYPE_SLICE) {
        emit_slice_free_var(lt, idx);
    } else if (is_list_type(lt->types[idx])) {
        emit_list_free_var(lt, idx);
    } else if (lt->types[idx] == TYPE_STRUCT && lt->elem_struct_names[idx]) {
        StructDef *sd = struct_find(lt->elem_struct_names[idx]);
        if (sd && struct_has_lists(sd)) {
            char bn[80];
            snprintf(bn, sizeof(bn), "%%v_%s", lt->names[idx]);
            emit_struct_list_frees(sd, bn);
        }
    }
}

static void free_block_decls(LocalTable *lt, Stmt *body, int emit, int clear, int skip) {
    if (!body) return;
    free_block_decls(lt, body->next, emit, clear, skip);
    if (body->kind != STMT_VAR_DECL && body->kind != STMT_CONST_DECL) return;
    int idx = local_find(lt, body->name);
    if (idx < 0 || idx == skip || lt->owned[idx] != 1) return;
    if (emit) emit_free_owned_local(lt, idx);
    if (clear) lt->owned[idx] = 0;
}

/* target derinligine kadar acik bloklarin (ve fonksiyon duzeyinde sahip
   parametrelerin) sahip oldugu listeleri uretir. Sahiplik bayraklarini
   DEGISTIRMEZ: cikis yolu disinda kalan kod akisi icin bunlar gecerli kalir. */
static void emit_frees_from_depth(LocalTable *lt, int target, int skip) {
    if (!lt) return;
    for (int d = g_block_depth - 1; d >= target && d >= 0; d--) {
        if (d < MAX_BLOCK_DEPTH) free_block_decls(lt, g_block_stack[d], 1, 0, skip);
    }
    if (target <= 0) {
        for (int i = 0; i < g_fn_nparams && i < lt->count; i++) {
            if (i != skip && lt->owned[i] == 1 && (is_list_type(lt->types[i]) || lt->types[i] == TYPE_STRUCT ||
                                          lt->types[i] == TYPE_STRING || lt->types[i] == TYPE_SLICE ||
                                          lt->types[i] == TYPE_PTR))
                emit_free_owned_local(lt, i);
        }
    }
}

static void emit_defer_body(Stmt *body) {
    if (!body) return;
    int saved_n = g_defer_n;
    gen_block(g_cur_lt, body);
    g_defer_n = saved_n;
}
static void emit_defers_block(int base) {
    if (base < 0) base = 0;
    for (int i = g_defer_n - 1; i >= base; i--) {
        if (g_defers[i].body) emit_defer_body(g_defers[i].body);
    }
}
static void emit_all_defers(void) { emit_defers_block(0); }
static void emit_defers_depth_gt(int depth) {
    for (int i = g_defer_n - 1; i >= 0; i--) {
        if (g_defers[i].block_depth > depth && g_defers[i].body)
            emit_defer_body(g_defers[i].body);
    }
}

static int gen_block(LocalTable *lt, Stmt *body) {
    if (g_block_depth < MAX_BLOCK_DEPTH) g_block_stack[g_block_depth] = body;
    g_block_depth++;
    /* Blok kapsami: bloktaki yerel adlar bloktan cikinca gorunmez olmali
       (ayni adli global bir daha gorunsun diye). */
    int saved_count = lt->count;
    int defer_mark = g_defer_n;
    void *saved_smap = var_struct_map_mark();
    for (Stmt *s = body; s; s = s->next) {
        if (gen_stmt(lt, s)) {
            /* Blok buraya kadar ulasmadi (return/break/...): cikis yolu zaten
               kendi serbest birakmalarini uretti; yalniz kapsam bitti. */
            g_defer_n = defer_mark;
            free_block_decls(lt, body, 0, 1, -1);
            lt->count = saved_count;
            var_struct_map_reset(saved_smap);
            g_block_depth--;
            return 1;
        }
    }
    emit_defers_block(defer_mark);
    g_defer_n = defer_mark;
    free_block_decls(lt, body, 1, 1, -1);
    lt->count = saved_count;
    var_struct_map_reset(saved_smap);
    g_block_depth--;
    return 0;
}

/* Emits IL for expr, returns the QBE temp name holding the result (e.g. "%t3"), or NULL if void. */
/* ---- tamsayi genisligi, isaretlilik ve kanonik degerler ----------------
   Tum tamsayilar codegen'de l (64-bit) gecici degerle tasinir. Dar bir tipe
   (int8/16/32, uint8/16/32, byte) ait deger her zaman o tipin araligindaki
   matematiksel degere karsilik gelecek sekilde "kanonik" tutulur: isaretli
   tipler isaret genisletilmis, isaretsiz tipler sifir genisletilmis. Bu
   yuzden atama, aritmetik, return ve parametre noktalarinda int_norm ile
   kirpilir (sarmalama / wrap-around). */
static int type_is_unsigned_int(TypeKind t) {
    return t == TYPE_BYTE || t == TYPE_UINT8 || t == TYPE_UINT16 ||
           t == TYPE_UINT32 || t == TYPE_UINT64;
}

static const char *int_norm_op(TypeKind t) {
    switch (t) {
        case TYPE_INT8:   return "extsb";
        case TYPE_INT16:  return "extsh";
        case TYPE_INT32:  return "extsw";
        case TYPE_BYTE:
        case TYPE_UINT8:  return "extub";
        case TYPE_UINT16: return "extuh";
        case TYPE_UINT32: return "extuw";
        default:          return NULL;
    }
}

/* v (l-sinifli) degeri T genisligine kirpar. Dar olmayan tiplerde v aynen
   doner. Donen isaretci buf'a (ya da v'ye) isaret eder. */
static char *int_norm(TypeKind t, char *v, char *buf, size_t bufsz) {
    const char *op = int_norm_op(t);
    if (!op) return v;
    int n = new_tmp();
    ll_assign(ll_strf("%%t%d", n), 'l', ll_strf("%s", op), 1, ll_strf("%s", v));
    snprintf(buf, bufsz, "%%t%d", n);
    return buf;
}

/* Bellek erisimi icin tipe gore yukleme/saklama opcode'lari. Adresi alinmis
   yerel degiskenler (stack slot) bu opcode'larla okunur/yazilir ki dar tipli
   bir degisken, isaretçiden (*p) yapilan 1/2/4 baytlik yazmayla tutarli kalsin. */
static const char *mem_load_op(TypeKind t) {
    switch (t) {
        case TYPE_FLOAT:  return "loads";
        case TYPE_DOUBLE: return "loadd";
        case TYPE_INT8:   return "loadsb";
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_BOOL: return "loadub";
        case TYPE_INT16:  return "loadsh";
        case TYPE_UINT16: return "loaduh";
        case TYPE_INT32:  return "loadsw";
        case TYPE_UINT32: return "loaduw";
        default:          return "loadl";
    }
}
static const char *mem_store_op(TypeKind t) {
    switch (t) {
        case TYPE_FLOAT:  return "stores";
        case TYPE_DOUBLE: return "stored";
        case TYPE_INT8: case TYPE_BYTE: case TYPE_UINT8: case TYPE_BOOL: return "storeb";
        case TYPE_INT16: case TYPE_UINT16: return "storeh";
        case TYPE_INT32: case TYPE_UINT32: return "storew";
        default:          return "storel";
    }
}

/* Sifira bolme: bolen sifirsa calisma zamani hatasi (rapidc_div_zero, cikar). */
static void emit_div_zero_check(const char *divisor) {
    int c = new_tmp(), lz = new_label(), lok = new_label();
    ll_assign(ll_strf("%%t%d", c), 'w', "ceql", 2, ll_strf("%s", divisor), "0");
    ll_jnz(ll_strf("%%t%d", c), lz, lok);
    ll_label(lz);
    { ll_call_begin(NULL, 0, "$rapidc_div_zero"); ll_call_end(); }
    ll_jmp(lok);
    ll_label(lok);
}

/* Tamsayi bolme / kalan: dst gecicine yazar.
   - Sifir kontrolu her zaman yapilir.
   - Isaretli bolmede INT_MIN / -1 tasmasi C'de tuzak (SIGFPE) uretir; burada
     bolen 1 yapilip sonuc isaretle carpilarak (-1 ise negasyon) hesaplanir,
     boylece sonuc sarmalanmis deger olur (C'nin tanimsiz davranisi yok). */
static void emit_int_divmod(int dst, int is_mod, int is_unsigned, const char *l, const char *r) {
    emit_div_zero_check(r);
    if (is_unsigned) {
        ll_assign(ll_strf("%%t%d", dst), 'l', ll_strf("%s", is_mod ? "urem" : "udiv"), 2, ll_strf("%s", l), ll_strf("%s", r));
        return;
    }
    int m1 = new_tmp(), m1l = new_tmp(), m2 = new_tmp(), d2 = new_tmp(), q = new_tmp();
    ll_assign(ll_strf("%%t%d", m1), 'w', "ceql", 2, ll_strf("%s", r), "-1");
    ll_assign(ll_strf("%%t%d", m1l), 'l', "extuw", 1, ll_strf("%%t%d", m1));
    ll_assign(ll_strf("%%t%d", m2), 'l', "add", 2, ll_strf("%%t%d", m1l), ll_strf("%%t%d", m1l));      /* 2 * isM1 */
    ll_assign(ll_strf("%%t%d", d2), 'l', "add", 2, ll_strf("%s", r), ll_strf("%%t%d", m2));           /* -1 -> 1 */
    ll_assign(ll_strf("%%t%d", q), 'l', ll_strf("%s", is_mod ? "rem" : "div"), 2, ll_strf("%s", l), ll_strf("%%t%d", d2));
    if (is_mod) {
        ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, ll_strf("%%t%d", q));
        return;
    }
    int s2 = new_tmp(), sgn = new_tmp();                              /* sgn = 1 - 2*isM1 */
    ll_assign(ll_strf("%%t%d", s2), 'l', "add", 2, ll_strf("%%t%d", m1l), ll_strf("%%t%d", m1l));
    ll_assign(ll_strf("%%t%d", sgn), 'l', "sub", 2, "1", ll_strf("%%t%d", s2));
    ll_assign(ll_strf("%%t%d", dst), 'l', "mul", 2, ll_strf("%%t%d", q), ll_strf("%%t%d", sgn));
}

/* M69: signed division/modulo by a positive constant. For |x| <= 2^52 the
   quotient fits exactly in a double; a reciprocal multiply plus a one-step
   correction gives the same result as idiv without its long latency.
   Larger values fall back to the hardware instruction. d == 1 is folded. */
static void emit_divmod_const(int dst, int is_mod, const char *x, rc_i64 d) {
    if (d == 1) {
        if (is_mod) ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, "0");
        else ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, ll_strf("%s", x));
        return;
    }
    int sgn = new_tmp(), ax0 = new_tmp(), ax = new_tmp(), cmp = new_tmp();
    ll_assign(ll_strf("%%t%d", sgn), 'l', "sar", 2, ll_strf("%s", x), "63");
    ll_assign(ll_strf("%%t%d", ax0), 'l', "xor", 2, ll_strf("%s", x), ll_strf("%%t%d", sgn));
    ll_assign(ll_strf("%%t%d", ax), 'l', "sub", 2, ll_strf("%%t%d", ax0), ll_strf("%%t%d", sgn));
    /* ax < 2^52 kontrolu: 64 bitlik movabs sabiti yerine iki kucuk komut. */
    int sh = new_tmp();
    ll_assign(ll_strf("%%t%d", sh), 'l', "shr", 2, ll_strf("%%t%d", ax), "52");
    ll_assign(ll_strf("%%t%d", cmp), 'w', "ceql", 2, ll_strf("%%t%d", sh), "0");
    int lfast = new_label(), lslow = new_label(), ldone = new_label();
    ll_jnz(ll_strf("%%t%d", cmp), lfast, lslow);
    int td = new_tmp(), ts = new_tmp();
    ll_label(lslow);
    ll_assign(ll_strf("%%t%d", td), 'l', "copy", 1, LL_STRF_I64(d));
    ll_assign(ll_strf("%%t%d", ts), 'l', ll_strf("%s", is_mod ? "rem" : "div"), 2, ll_strf("%s", x), ll_strf("%%t%d", td));
    ll_jmp(ldone);
    int dax = new_tmp(), qd = new_tmp(), qi = new_tmp(), prod = new_tmp(), r = new_tmp();
    int cneg = new_tmp(), rn = new_tmp(), qn = 0, rp = new_tmp(), qp = 0;
    int r1 = new_tmp(), q1 = 0, cge = new_tmp(), r2 = new_tmp(), q2 = 0;
    int rr = new_tmp(), qq = 0, rabs = new_tmp(), qabs = 0;
    int a0 = new_tmp(), res = new_tmp();
    int lrneg = new_label(), lrpos = new_label(), lchk = new_label();
    int lsubd = new_label(), lsubdone = new_label(), ladj = new_label();
    char inv[64];
    snprintf(inv, sizeof(inv), "%.17g", 1.0 / (double)d);
    if (!is_mod) { qn = new_tmp(); qp = new_tmp(); q1 = new_tmp(); q2 = new_tmp(); qq = new_tmp(); qabs = new_tmp(); }
    /* Heuristic correction with branches: the common case (q correct) runs
       two compares and no adjustment at all. M70: for `%` the quotient
       corrections are dead and are not emitted at all. */
    ll_label(lfast);
    ll_assign(ll_strf("%%t%d", dax), 'd', "sltof", 1, ll_strf("%%t%d", ax));
    ll_assign(ll_strf("%%t%d", qd), 'd', "mul", 2, ll_strf("%%t%d", dax), ll_strf("d_%s", inv));
    ll_assign(ll_strf("%%t%d", qi), 'l', "dtosi", 1, ll_strf("%%t%d", qd));
    ll_assign(ll_strf("%%t%d", prod), 'l', "mul", 2, ll_strf("%%t%d", qi), LL_STRF_I64(d));
    ll_assign(ll_strf("%%t%d", r), 'l', "sub", 2, ll_strf("%%t%d", ax), ll_strf("%%t%d", prod));
    ll_assign(ll_strf("%%t%d", cneg), 'w', "csltl", 2, ll_strf("%%t%d", r), "0");
    ll_jnz(ll_strf("%%t%d", cneg), lrneg, lrpos);
    ll_label(lrneg);
    ll_assign(ll_strf("%%t%d", rn), 'l', "add", 2, ll_strf("%%t%d", r), LL_STRF_I64(d));
    if (!is_mod) ll_assign(ll_strf("%%t%d", qn), 'l', "sub", 2, ll_strf("%%t%d", qi), "1");
    ll_jmp(lchk);
    ll_label(lrpos);
    ll_assign(ll_strf("%%t%d", rp), 'l', "copy", 1, ll_strf("%%t%d", r));
    if (!is_mod) ll_assign(ll_strf("%%t%d", qp), 'l', "copy", 1, ll_strf("%%t%d", qi));
    ll_jmp(lchk);
    ll_label(lchk);
    ll_assign(ll_strf("%%t%d", r1), 'l', "phi", 4, ll_strf("@L%d", lrneg), ll_strf("%%t%d", rn), ll_strf("@L%d", lrpos), ll_strf("%%t%d", rp));
    if (!is_mod) ll_assign(ll_strf("%%t%d", q1), 'l', "phi", 4, ll_strf("@L%d", lrneg), ll_strf("%%t%d", qn), ll_strf("@L%d", lrpos), ll_strf("%%t%d", qp));
    ll_assign(ll_strf("%%t%d", cge), 'w', "csgel", 2, ll_strf("%%t%d", r1), LL_STRF_I64(d));
    ll_jnz(ll_strf("%%t%d", cge), lsubd, lsubdone);
    ll_label(lsubd);
    ll_assign(ll_strf("%%t%d", r2), 'l', "sub", 2, ll_strf("%%t%d", r1), LL_STRF_I64(d));
    if (!is_mod) ll_assign(ll_strf("%%t%d", q2), 'l', "add", 2, ll_strf("%%t%d", q1), "1");
    ll_jmp(ladj);
    ll_label(lsubdone);
    ll_assign(ll_strf("%%t%d", rr), 'l', "copy", 1, ll_strf("%%t%d", r1));
    if (!is_mod) ll_assign(ll_strf("%%t%d", qq), 'l', "copy", 1, ll_strf("%%t%d", q1));
    ll_jmp(ladj);
    ll_label(ladj);
    ll_assign(ll_strf("%%t%d", rabs), 'l', "phi", 4, ll_strf("@L%d", lsubd), ll_strf("%%t%d", r2), ll_strf("@L%d", lsubdone), ll_strf("%%t%d", rr));
    if (!is_mod) ll_assign(ll_strf("%%t%d", qabs), 'l', "phi", 4, ll_strf("@L%d", lsubd), ll_strf("%%t%d", q2), ll_strf("@L%d", lsubdone), ll_strf("%%t%d", qq));
    ll_assign(ll_strf("%%t%d", a0), 'l', "xor", 2, ll_strf("%%t%d", is_mod ? rabs : qabs), ll_strf("%%t%d", sgn));
    ll_assign(ll_strf("%%t%d", res), 'l', "sub", 2, ll_strf("%%t%d", a0), ll_strf("%%t%d", sgn));
    ll_jmp(ldone);
    ll_label(ldone);
    ll_assign(ll_strf("%%t%d", dst), 'l', "phi", 4, ll_strf("@L%d", lslow), ll_strf("%%t%d", ts), ll_strf("@L%d", ladj), ll_strf("%%t%d", res));
}

/* Kaydirma: sayac [0,63] disindaysa sonuc tanimlidir: sola ve mantiksal sağa
   kaydirmada 0, isaretli saga kaydirmada isaret dolgusu (x < 0 ? -1 : 0).
   Dal yerine maskeleme kullanilir (kod boyutu sabit kalir). */
static void emit_int_shift(int dst, int is_left, int is_unsigned, const char *x, const char *cnt) {
    int bw = new_tmp(), bl = new_tmp(), keep = new_tmp(), mask = new_tmp();
    int sc = new_tmp(), sh = new_tmp(), shm = new_tmp(), fb = new_tmp(), nm = new_tmp(), fbm = new_tmp();
    ll_assign(ll_strf("%%t%d", bw), 'w', "cugel", 2, ll_strf("%s", cnt), "64");               /* sayac >= 64 (negatif dahil) */
    ll_assign(ll_strf("%%t%d", bl), 'l', "extuw", 1, ll_strf("%%t%d", bw));
    ll_assign(ll_strf("%%t%d", keep), 'l', "xor", 2, ll_strf("%%t%d", bl), "1");
    ll_assign(ll_strf("%%t%d", mask), 'l', "sub", 2, "0", ll_strf("%%t%d", keep));            /* keep ? -1 : 0 */
    ll_assign(ll_strf("%%t%d", sc), 'l', "and", 2, ll_strf("%s", cnt), "63");
    const char *op = is_left ? "shl" : (is_unsigned ? "shr" : "sar");
    ll_assign(ll_strf("%%t%d", sh), 'l', ll_strf("%s", op), 2, ll_strf("%s", x), ll_strf("%%t%d", sc));
    ll_assign(ll_strf("%%t%d", shm), 'l', "and", 2, ll_strf("%%t%d", sh), ll_strf("%%t%d", mask));
    if (!is_left && !is_unsigned) ll_assign(ll_strf("%%t%d", fb), 'l', "sar", 2, ll_strf("%s", x), "63");
    else ll_assign(ll_strf("%%t%d", fb), 'l', "copy", 1, "0");
    ll_assign(ll_strf("%%t%d", nm), 'l', "xor", 2, ll_strf("%%t%d", mask), "-1");
    ll_assign(ll_strf("%%t%d", fbm), 'l', "and", 2, ll_strf("%%t%d", fb), ll_strf("%%t%d", nm));
    ll_assign(ll_strf("%%t%d", dst), 'l', "or", 2, ll_strf("%%t%d", shm), ll_strf("%%t%d", fbm));
}

/* Tamsayi karsilastirma. uc=1 ise isaretsiz karsilastirma (cult/cule/...). */
static void emit_int_cmp(int dst, int op_is_lt, int op_is_le, int op_is_gt, int uc, const char *l, const char *r) {
    const char *name;
    if (op_is_lt)      name = uc ? "cultl" : "csltl";
    else if (op_is_le) name = uc ? "culel" : "cslel";
    else if (op_is_gt) name = uc ? "cugtl" : "csgtl";
    else               name = uc ? "cugel" : "csgel";
    ll_assign(ll_strf("%%t%d", dst), 'l', ll_strf("%s", name), 2, ll_strf("%s", l), ll_strf("%s", r));
}

/* Tamsayi karsilastirmasi isaretsiz mi olmali? Bu dilde int 64-bit'tir; dar
   isaretli/isaretsiz tipler (int8..int32, uint8..uint32, byte) C'deki gibi
   once int'e terfi eder ve isaretlidir. Yalniz uint64 ile karsilastirmada
   (C'nin usual arithmetic conversion'i gibi) isaretsiz karsilastirma yapilir:
   -1 < (uint64)1 -> 0. */
static int int_cmp_unsigned(TypeKind a, TypeKind b) {
    return a == TYPE_UINT64 || b == TYPE_UINT64;
}

/* QBE isaretsiz tamsayi <-> kayan donusumu icermez; uint64 icin elle:
   - uint64 -> kayan: en yuksek bit 0 ise dogrudan; degilse (x>>1 | x&1) ile
     yari degerden donustur ve 2 ile carp (yuvarlama dogru kalir).
   - kayan -> uint64: deger 2^63'ten kucukse dogrudan; degilse 2^63 cikarilip
     donusturulur ve en yuksek bit eklenir. */
static void emit_u64_to_fp(int dst, TypeKind to, const char *x) {
    char cls = (to == TYPE_FLOAT) ? 's' : 'd';
    int c = new_tmp(), lpos = new_label(), lneg = new_label(), lend = new_label();
    ll_assign(ll_strf("%%t%d", c), 'l', "csltl", 2, ll_strf("%s", x), "0");
    ll_jnz(ll_strf("%%t%d", c), lneg, lpos);
    ll_label(lpos);
    ll_assign(ll_strf("%%t%d", dst), (char)(cls), "sltof", 1, ll_strf("%s", x));
    ll_jmp(lend);
    ll_label(lneg);
    int h = new_tmp(), b = new_tmp(), hb = new_tmp(), f = new_tmp(), g = new_tmp();
    ll_assign(ll_strf("%%t%d", h), 'l', "shr", 2, ll_strf("%s", x), "1");
    ll_assign(ll_strf("%%t%d", b), 'l', "and", 2, ll_strf("%s", x), "1");
    ll_assign(ll_strf("%%t%d", hb), 'l', "or", 2, ll_strf("%%t%d", h), ll_strf("%%t%d", b));
    ll_assign(ll_strf("%%t%d", f), (char)(cls), "sltof", 1, ll_strf("%%t%d", hb));
    ll_assign(ll_strf("%%t%d", g), (char)(cls), "mul", 2, ll_strf("%%t%d", f), ll_strf("%c_2", cls));
    ll_assign(ll_strf("%%t%d", dst), (char)(cls), "copy", 1, ll_strf("%%t%d", g));
    ll_jmp(lend);
    ll_label(lend);
}

static void emit_fp_to_u64(int dst, TypeKind from, const char *x) {
    char cls = (from == TYPE_FLOAT) ? 's' : 'd';
    const char *two63 = (from == TYPE_FLOAT) ? "s_9223372036854775808" : "d_9223372036854775808";
    int c = new_tmp(), lsmall = new_label(), lbig = new_label(), lend = new_label();
    ll_assign(ll_strf("%%t%d", c), 'w', ll_strf("cge%c", cls), 2, ll_strf("%s", x), ll_strf("%s", two63));
    ll_jnz(ll_strf("%%t%d", c), lbig, lsmall);
    ll_label(lsmall);
    int r1 = new_tmp();
    ll_assign(ll_strf("%%t%d", r1), 'l', ll_strf("%s", (from == TYPE_FLOAT) ? "stosi" : "dtosi"), 1, ll_strf("%s", x));
    ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, ll_strf("%%t%d", r1));
    ll_jmp(lend);
    ll_label(lbig);
    int sub = new_tmp(), r2 = new_tmp();
    ll_assign(ll_strf("%%t%d", sub), (char)(cls), "sub", 2, ll_strf("%s", x), ll_strf("%s", two63));
    ll_assign(ll_strf("%%t%d", r2), 'l', ll_strf("%s", (from == TYPE_FLOAT) ? "stosi" : "dtosi"), 1, ll_strf("%%t%d", sub));
    ll_assign(ll_strf("%%t%d", dst), 'l', "or", 2, ll_strf("%%t%d", r2), "-9223372036854775808");
    ll_jmp(lend);
    ll_label(lend);
}

/* Kayan -> tamsayi, aralik disi ve NaN dahil HER girdide tanimli: NaN -> 0,
   hedef tipin en kucuk/en buyuk degerine kenetlenir (saturating). Dal ile
   yapilir; her dal dst'ye yazar. */
static void emit_fp_to_int_sat(int dst, TypeKind from, TypeKind to, const char *x) {
    /* Her sey double uzerinde yapilir (float once genisletilir). */
    char xd[32];
    if (from == TYPE_FLOAT) {
        int e = new_tmp();
        ll_assign(ll_strf("%%t%d", e), 'd', "exts", 1, ll_strf("%s", x));
        snprintf(xd, sizeof(xd), "%%t%d", e);
    } else {
        snprintf(xd, sizeof(xd), "%s", x);
    }
    int lok = new_label(), lzero = new_label(), lnext = new_label();
    int lmin = new_label(), lmax = new_label(), lconv = new_label(), lend = new_label();
    int nanc = new_tmp();
    ll_assign(ll_strf("%%t%d", nanc), 'w', "cod", 2, ll_strf("%s", xd), ll_strf("%s", xd));   /* NaN degilse 1 */
    ll_jnz(ll_strf("%%t%d", nanc), lok, lzero);
    ll_label(lzero);
    ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, "0");
    ll_jmp(lend);
    ll_label(lok);
    if (to == TYPE_UINT64) {
        /* [0, 2^64): <= 0 -> 0 ; >= 2^64 -> tum birler */
        int c1 = new_tmp(), c2 = new_tmp();
        ll_assign(ll_strf("%%t%d", c1), 'w', "cled", 2, ll_strf("%s", xd), "d_0");
        ll_jnz(ll_strf("%%t%d", c1), lzero, lnext);
        ll_label(lnext);
        ll_assign(ll_strf("%%t%d", c2), 'w', "cged", 2, ll_strf("%s", xd), "d_18446744073709551616");
        int lall = new_label(), lconv2 = new_label();
        ll_jnz(ll_strf("%%t%d", c2), lall, lconv2);
        ll_label(lall);
        ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, "-1");
        ll_jmp(lend);
        ll_label(lconv2);
        emit_fp_to_u64(dst, TYPE_DOUBLE, xd);
        ll_jmp(lend);
        ll_label(lend);
        return;
    }
    /* Imzali ve dar isaretsiz tipler: [lo, hi] ici dogrudan donusur */
    int bits = (to == TYPE_INT8 || to == TYPE_UINT8 || to == TYPE_BYTE) ? 8
             : (to == TYPE_INT16 || to == TYPE_UINT16) ? 16
             : (to == TYPE_INT32 || to == TYPE_UINT32) ? 32 : 64;
    int uns = (to == TYPE_UINT8 || to == TYPE_BYTE || to == TYPE_UINT16 || to == TYPE_UINT32);
    double lo_d, hi_excl_d;
    rc_i64 lo_v, hi_v;
    if (uns) {
        lo_d = 0.0; hi_excl_d = (double)(1LL << (bits == 64 ? 62 : bits)) * (bits == 64 ? 2.0 : 1.0);
        lo_v = 0; hi_v = (bits == 64) ? 0 : (rc_i64)((1ULL << bits) - 1);
    } else {
        lo_d = -(double)(1ULL << (bits - 1)) * ((bits == 64) ? 2.0 : 1.0);
        hi_excl_d = (double)(1ULL << (bits - 1)) * ((bits == 64) ? 2.0 : 1.0);
        lo_v = (bits == 64) ? (-9223372036854775807LL - 1LL) : -(1LL << (bits - 1));
        hi_v = (bits == 64) ? 9223372036854775807LL : ((1LL << (bits - 1)) - 1);
    }
    int c1 = new_tmp(), c2 = new_tmp();
    ll_assign(ll_strf("%%t%d", c1), 'w', "cled", 2, ll_strf("%s", xd), ll_strf("d_%.17g", lo_d));
    ll_jnz(ll_strf("%%t%d", c1), lmin, lnext);
    ll_label(lmin);
    ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, LL_STRF_I64(lo_v));
    ll_jmp(lend);
    ll_label(lnext);
    ll_assign(ll_strf("%%t%d", c2), 'w', "cged", 2, ll_strf("%s", xd), ll_strf("d_%.17g", hi_excl_d));
    ll_jnz(ll_strf("%%t%d", c2), lmax, lconv);
    ll_label(lmax);
    ll_assign(ll_strf("%%t%d", dst), 'l', "copy", 1, LL_STRF_I64(hi_v));
    ll_jmp(lend);
    ll_label(lconv);
    ll_assign(ll_strf("%%t%d", dst), 'l', "dtosi", 1, ll_strf("%s", xd));
    ll_jmp(lend);
    ll_label(lend);
}


/* M68: constant folding. Returns 1 and sets *out when e is a pure integer
   constant expression (literals, unary minus, nested constant binops);
   never folds anything with side effects. */
static int fold_binop_const(LocalTable *lt, Expr *e, rc_i64 *out);
static int fold_const_expr(LocalTable *lt, Expr *e, rc_i64 *out) {
    if (!e) return 0;
    if (e->kind == EXPR_INT_LITERAL || e->kind == EXPR_CHAR_LITERAL ||
        e->kind == EXPR_BOOL_LITERAL) {
        if (e->is_ubig) return 0;
        *out = e->num;
        return 1;
    }
    if (e->kind == EXPR_NEG) {
        rc_i64 v;
        if (!fold_const_expr(lt, e->arg, &v)) return 0;
        *out = (rc_i64)(0ULL - (rc_u64)v);
        return 1;
    }
    if (e->kind == EXPR_BINOP) return fold_binop_const(lt, e, out);
    return 0;
}

/* Folds an integer binary expression whose operands are both compile-time
   constants, reproducing the exact wrap/shift/divide semantics codegen
   emits (two's complement wrap, defined out-of-range shifts, INT64_MIN/-1
   wrap). Division/modulo by zero is deliberately not folded so the runtime
   error is still raised. Unsigned operations follow the same rules as
   emit_int_divmod / emit_int_shift / int_cmp_unsigned. */
static int fold_binop_const(LocalTable *lt, Expr *e, rc_i64 *out) {
    rc_i64 lv, rv;
    if (!fold_const_expr(lt, e->lhs, &lv) || !fold_const_expr(lt, e->rhs, &rv)) return 0;
    TypeKind ltype = static_type_of(lt, e->lhs);
    TypeKind rtype = static_type_of(lt, e->rhs);
    if (!type_is_integer(ltype) || !type_is_integer(rtype)) return 0;
    rc_u64 a = (rc_u64)lv, b = (rc_u64)rv, r = 0;
    int res_unsigned = type_is_unsigned_int(static_type_of(lt, e));
    switch (e->op) {
        case OP_ADD: r = a + b; break;
        case OP_SUB: r = a - b; break;
        case OP_MUL: r = a * b; break;
        case OP_DIV: case OP_MOD: {
            if (b == 0) return 0;
            if (res_unsigned) {
                r = (e->op == OP_DIV) ? (a / b) : (a % b);
            } else if (lv == INT64_MIN && rv == -1) {
                r = (e->op == OP_DIV) ? (rc_u64)INT64_MIN : 0;
            } else {
                r = (rc_u64)((e->op == OP_DIV) ? (lv / rv) : (lv % rv));
            }
            break;
        }
        case OP_BAND: r = a & b; break;
        case OP_BOR:  r = a | b; break;
        case OP_BXOR: r = a ^ b; break;
        case OP_SHL: case OP_SHR: {
            int in_range = (rv >= 0 && rv < 64);
            if (e->op == OP_SHL) {
                r = in_range ? (a << (unsigned)(rv & 63)) : 0ULL;
            } else if (type_is_unsigned_int(ltype)) {
                r = in_range ? (a >> (unsigned)(rv & 63)) : 0ULL;
            } else {
                r = in_range ? (rc_u64)((rc_i64)a >> (unsigned)(rv & 63))
                             : (lv < 0 ? ~0ULL : 0ULL);
            }
            break;
        }
        case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
            int uc = int_cmp_unsigned(ltype, rtype);
            int c;
            if (uc) {
                c = (e->op == OP_EQ) ? (a == b) : (e->op == OP_NE) ? (a != b) :
                    (e->op == OP_LT) ? (a < b) : (e->op == OP_LE) ? (a <= b) :
                    (e->op == OP_GT) ? (a > b) : (a >= b);
            } else {
                c = (e->op == OP_EQ) ? (lv == rv) : (e->op == OP_NE) ? (lv != rv) :
                    (e->op == OP_LT) ? (lv < rv) : (e->op == OP_LE) ? (lv <= rv) :
                    (e->op == OP_GT) ? (lv > rv) : (lv >= rv);
            }
            r = (rc_u64)(c ? 1 : 0);
            break;
        }
        default: return 0;
    }
    *out = (rc_i64)r;
    return 1;
}

static char *gen_expr_inner(LocalTable *lt, Expr *e, char *buf, size_t bufsz) {
    switch (e->kind) {
        case EXPR_INT_LITERAL:
        case EXPR_CHAR_LITERAL:
        case EXPR_BOOL_LITERAL:
        case EXPR_NULL_LITERAL: { /* M33: null is runtime value 0 */
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, LL_STRF_I64(e->num));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_SIZEOF: {
            /* sizeof(T): struct icin gercek duzen boyutu (struct_def_new'in
               hesapladigi sd->size); ilkeller icin type_size() -- pointer
               olceklemesiyle ayni tablo, boylece sizeof(T) ile T* artisi
               her zaman tutarli kalir. */
            rc_i64 sz;
            if (e->elem_type == TYPE_STRUCT && e->name) {
                StructDef *sd = struct_find(e->name);
                sz = sd ? sd->size : 8;
            } else {
                sz = type_size(e->elem_type);
            }
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, LL_STRF_I64(sz));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_FLOAT_LITERAL: {
            /* M25: literals default to double (matches semantic.c); QBE
               wants an `s_`/`d_` prefixed constant for float/double
               immediates (`d_3.14`), not a bare decimal. */
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'd', "copy", 1, ll_strf("d_%.17g", e->fnum));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_STRING_LITERAL: {
            int idx = string_intern(e->str);
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("$str%d", idx));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_IDENT: {
            int idx = local_find(lt, e->name);
            if (e->is_global && glob_find(e->name)) {
                /* Ust duzey struct: taban adresi (fonksiyon girisinde %gs_ad) */
                if (glob_find(e->name)->type == TYPE_STRUCT) {
                    snprintf(buf, bufsz, "%%gs_%s", e->name);
                    return buf;
                }
                /* Ust duzey degisken: .data'dan yukle */
                TypeKind gt = glob_find(e->name)->type;
                const char *loadop = (gt == TYPE_FLOAT) ? "loads" : (gt == TYPE_DOUBLE) ? "loadd" : "loadl";
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), (char)(type_qbe_class(gt)), ll_strf("%s", loadop), 1, ll_strf("$g_%s", e->name));
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            if (idx != -1 && lt->types[idx] == TYPE_STRUCT) {
                snprintf(buf, bufsz, "%%v_%s", e->name);
                return buf;
            }
            if (idx != -1 && lt->addr_taken[idx]) {
                /* Address-taken variable: load from stack address. M25:
                   float/double locals are stack-stored with loads/loadd
                   (matching their QBE class) instead of loadl. */
                TypeKind vt = lt->types[idx];
                char cls = type_qbe_class(vt);
                const char *loadop = mem_load_op(vt);
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), (char)(cls), ll_strf("%s", loadop), 1, ll_strf("%%v_%s", e->name));
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            } else {
                /* Normal variable: direct SSA temp */
                snprintf(buf, bufsz, "%%v_%s", e->name);
                return buf;
            }
        }
        case EXPR_IO_OUT_CALL: {
            char argbuf[32];
            char *arg = gen_expr(lt, e->arg, argbuf, sizeof(argbuf));
            TypeKind arg_kind = static_type_of(lt, e->arg);
            if (arg_kind == TYPE_STRING) {
                /* M37: NULL-guvenli runtime yardimcisi (bkz. runtime.c). */
                { ll_call_begin(NULL, 0, "$rapidc_out_str"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_end(); }
            } else if (g_freestanding) {
                /* --freestanding: libc printf yok; runtime_freestanding.c'deki
                   yardimcilar ayni ciktiyi raw syscall ile uretir. */
                if (arg_kind == TYPE_BYTE) {
                    { ll_call_begin(NULL, 0, "$rapidc_out_byte"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_end(); }
                } else if (type_is_float(arg_kind)) {
                    if (arg_kind == TYPE_FLOAT) {
                        int t = new_tmp();
                        ll_assign(ll_strf("%%t%d", t), 'd', "exts", 1, ll_strf("%s", arg));
                        { ll_call_begin(NULL, 0, "$rapidc_out_double"); ll_call_arg('d', ll_strf("%%t%d", t)); ll_call_end(); }
                    } else {
                        { ll_call_begin(NULL, 0, "$rapidc_out_double"); ll_call_arg('d', ll_strf("%s", arg)); ll_call_end(); }
                    }
                } else if (arg_kind == TYPE_UINT64) {
                    { ll_call_begin(NULL, 0, "$rapidc_out_uint"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_end(); }
                } else {
                    { ll_call_begin(NULL, 0, "$rapidc_out_int"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_end(); }
                }
            } else if (arg_kind == TYPE_BYTE) {
                had_fmt_byte = 1;
                { ll_call_begin(NULL, 0, "$printf"); ll_call_arg('l', "$fmt_byte"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_variadic(); ll_call_end(); }
            } else if (type_is_float(arg_kind)) {
                /* M25: printf's varargs promote float -> double automatically
                   in C, but QBE's own vararg call syntax has no such
                   promotion — a `float` value must be widened to double
                   explicitly before it's passed, or printf (which always
                   reads a double out of the vararg slot for %g) reads
                   garbage. */
                /* M53: io::out(double) toString ile ayni bicimi kullanir (en kisa
                   dogru gosterim); %g'nin 6 basamak kaybi yok. */
                char dv[32];
                snprintf(dv, sizeof(dv), "%s", arg);
                if (arg_kind == TYPE_FLOAT) {
                    int t = new_tmp();
                    ll_assign(ll_strf("%%t%d", t), 'd', "exts", 1, ll_strf("%s", arg));
                    snprintf(dv, sizeof(dv), "%%t%d", t);
                }
                int sp = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", sp), 'l', "$rapidc_double_to_str"); ll_call_arg('d', ll_strf("%s", dv)); ll_call_end(); }
                had_fmt_str = 1;
                { ll_call_begin(NULL, 0, "$printf"); ll_call_arg('l', "$fmt_str"); ll_call_arg('l', ll_strf("%%t%d", sp)); ll_call_variadic(); ll_call_end(); }
                { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%%t%d", sp)); ll_call_end(); }
            } else if (arg_kind == TYPE_UINT64) {
                had_fmt_uint = 1;
                { ll_call_begin(NULL, 0, "$printf"); ll_call_arg('l', "$fmt_uint"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_variadic(); ll_call_end(); }
            } else {
                had_fmt_int = 1;
                { ll_call_begin(NULL, 0, "$printf"); ll_call_arg('l', "$fmt_int"); ll_call_arg('l', ll_strf("%s", arg)); ll_call_variadic(); ll_call_end(); }
            }
            return NULL;
        }
        case EXPR_IO_IN_CALL: {
            /* M16: io::in() - read one line from stdin as a fresh string */
            int t = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_readline"); ll_call_end(); }
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_IO_FORMAT_CALL: {
            /* M16: io::format(fmt, args...) - build two parallel stack
               arrays (byte 'kinds' and 8-byte 'vals'), one entry per
               argument, then hand them to the runtime helper which does
               the actual "{}" substitution + printf-style formatting. */
            char fmtbuf[32];
            char *fmt = gen_expr(lt, e->lhs, fmtbuf, sizeof(fmtbuf));

            int argc = 0;
            for (ExprList *l = e->args; l; l = l->next) argc++;

            int kinds_base = new_tmp();
            int vals_base = new_tmp();
            ll_assign(ll_strf("%%t%d", kinds_base), 'l', "alloc8", 1, ll_strf("%d", argc > 0 ? argc : 1));
            ll_assign(ll_strf("%%t%d", vals_base), 'l', "alloc8", 1, ll_strf("%d", (argc > 0 ? argc : 1) * 8));

            int i = 0;
            for (ExprList *l = e->args; l; l = l->next, i++) {
                char argbuf[32];
                char *arg = gen_expr(lt, l->expr, argbuf, sizeof(argbuf));
                TypeKind at = static_type_of(lt, l->expr);
                char kind_char = (at == TYPE_STRING) ? 's' : (at == TYPE_BYTE) ? 'c' :
                                 type_is_float(at) ? 'd' : 'i';

                int kaddr = new_tmp();
                ll_assign(ll_strf("%%t%d", kaddr), 'l', "add", 2, ll_strf("%%t%d", kinds_base), ll_strf("%d", i));
                ll_store("storeb", ll_strf("%d", (int)kind_char), ll_strf("%%t%d", kaddr));
                int vaddr = new_tmp();
                ll_assign(ll_strf("%%t%d", vaddr), 'l', "add", 2, ll_strf("%%t%d", vals_base), ll_strf("%d", i * 8));
                if (type_is_float(at)) {
                    /* double'i 8 baytlik deger yuvalarina bit olarak yaz */
                    char dv[32];
                    snprintf(dv, sizeof(dv), "%s", arg);
                    if (at == TYPE_FLOAT) {
                        int w = new_tmp();
                        ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", arg));
                        snprintf(dv, sizeof(dv), "%%t%d", w);
                    }
                    ll_store("stored", ll_strf("%s", dv), ll_strf("%%t%d", vaddr));
                } else {
                    ll_store("storel", ll_strf("%s", arg), ll_strf("%%t%d", vaddr));
                }
            }

            { ll_call_begin(NULL, 0, "$rapidc_format"); ll_call_arg('l', ll_strf("%s", fmt)); ll_call_arg('l', ll_strf("%%t%d", kinds_base)); ll_call_arg('l', ll_strf("%%t%d", vals_base)); ll_call_arg('l', ll_strf("%d", argc)); ll_call_end(); }
            return NULL;
        }
        case EXPR_IO_SYSCALL_CALL: {
            /* M18: io::open/read/write/close - straight passthrough calls
               into the runtime wrappers, same style as sysprog::alloc etc. */
            const char *rt_name =
                strcmp(e->name, "open") == 0  ? "rapidc_open"  :
                strcmp(e->name, "read") == 0  ? "rapidc_read"  :
                strcmp(e->name, "write") == 0 ? "rapidc_write" :
                strcmp(e->name, "close") == 0 ? "rapidc_close" : "rapidc_errno";

            char argbufs[3][32];
            char *argvals[3];
            int n = 0;
            for (ExprList *l = e->args; l && n < 3; l = l->next, n++) {
                argvals[n] = gen_expr(lt, l->expr, argbufs[n], sizeof(argbufs[n]));
            }

            int t = new_tmp();
            ll_call_begin(ll_strf("%%t%d", t), 'l', ll_strf("$%s", rt_name));
            for (int i = 0; i < n; i++) ll_call_arg('l', argvals[i]);
            ll_call_end();
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_ARRAY_LITERAL: {
            if (e->slice_literal) {
                /* T[] dilim literali: heap'te veri + {len, data} basligi. */
                int n = e->elem_count;
                TypeKind elem = e->elem_type ? e->elem_type : TYPE_INT;
                const char *esn = NULL;
                if (elem == TYPE_STRUCT && e->elements && e->elements->expr && e->elements->expr->kind == EXPR_STRUCT_LITERAL)
                    esn = e->elements->expr->name;
                int sz = (elem == TYPE_STRUCT) ? ((esn && struct_find(esn) && struct_find(esn)->size > 0) ? struct_find(esn)->size : 8) : type_size(elem);
                int data = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", data), 'l', "$rapidc_slice_data_alloc"); ll_call_arg('l', ll_strf("%d", n > 0 ? n * sz : 8)); ll_call_end(); }
                if (elem == TYPE_STRUCT) {
                    StructDef *sd = esn ? struct_find(esn) : NULL;
                    int i = 0;
                    for (ExprList *l = e->elements; l; l = l->next, i++) {
                        char elbuf[32];
                        char *el = gen_expr(lt, l->expr, elbuf, sizeof(elbuf));
                        int addr;
                        if (i == 0) addr = data;
                        else { addr = new_tmp(); ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", data), ll_strf("%d", i * sz)); }
                        char abuf[32]; snprintf(abuf, sizeof(abuf), "%%t%d", addr);
                        emit_struct_copy_into(sd, abuf, el);
                    }
                } else {
                char cls = type_qbe_class(elem);
                const char *stop = store_op_for(elem);
                int i = 0;
                for (ExprList *l = e->elements; l; l = l->next, i++) {
                    TypeKind et = static_type_of(lt, l->expr);
                    char elbuf[32];
                    char *el = gen_expr(lt, l->expr, elbuf, sizeof(elbuf));
                    char convbuf[32];
                    if (needs_float_conv(et, elem)) {
                        int c = new_tmp();
                        const char *op = (cls == 'd') ? "exts" : "truncd";
                        ll_assign(ll_strf("%%t%d", c), (char)(cls), ll_strf("%s", op), 1, ll_strf("%s", el));
                        snprintf(convbuf, sizeof(convbuf), "%%t%d", c);
                        el = convbuf;
                    }
                    if (i == 0) {
                        ll_store(ll_strf("%s", stop), ll_strf("%s", el), ll_strf("%%t%d", data));
                    } else {
                        int addr = new_tmp();
                        ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", data), ll_strf("%d", i * sz));
                        ll_store(ll_strf("%s", stop), ll_strf("%s", el), ll_strf("%%t%d", addr));
                    }
                }
                }
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_slice_alloc"); ll_call_arg('l', ll_strf("%%t%d", data)); ll_call_arg('l', ll_strf("%d", n)); ll_call_arg('l', "1"); ll_call_end(); }
                snprintf(buf, bufsz, "%%t%d", hdr);
                return buf;
            }
            /* Allocate a fresh stack block, store each element at base+stride*i,
               return the (stable) base pointer as the array "value". M?: element
               width now follows the literal's element kind (e->elem_type, which
               semantic.c set), not a hardcoded 8-byte int slot. */
            int n = e->elem_count;
            TypeKind elem = e->elem_type ? e->elem_type : (e->elements ? static_type_of(lt, e->elements->expr) : TYPE_INT);
            if (elem == TYPE_VOID) elem = TYPE_INT;
            if (elem == TYPE_STRUCT) {
                const char *esn = (e->elements && e->elements->expr && e->elements->expr->kind == EXPR_STRUCT_LITERAL) ? e->elements->expr->name : NULL;
                StructDef *sgd = esn ? struct_find(esn) : NULL;
                int ssz = sgd && sgd->size > 0 ? sgd->size : 8;
                int sbase = new_tmp();
                ll_assign(ll_strf("%%t%d", sbase), 'l', "alloc8", 1, ll_strf("%d", n > 0 ? n * ssz : ssz));
                int si = 0;
                for (ExprList *l = e->elements; l; l = l->next, si++) {
                    char elbuf[32];
                    char *el = gen_expr(lt, l->expr, elbuf, sizeof(elbuf));
                    int addr;
                    if (si == 0) addr = sbase;
                    else { addr = new_tmp(); ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", sbase), ll_strf("%d", si * ssz)); }
                    char abuf[32]; snprintf(abuf, sizeof(abuf), "%%t%d", addr);
                    emit_struct_copy_into(sgd, abuf, el);
                }
                snprintf(buf, bufsz, "%%t%d", sbase);
                return buf;
            }
            int sz = (!e->slice_literal && (elem == TYPE_FLOAT || elem == TYPE_DOUBLE || elem == TYPE_STRING)) ? 8 : type_size(elem);
            const char *storeop;
            switch (elem) {
                case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL:
                    storeop = "storeb"; break;
                case TYPE_INT16: case TYPE_UINT16:
                    storeop = "storeh"; break;
                case TYPE_INT32: case TYPE_UINT32:
                    storeop = "storew"; break;
                case TYPE_FLOAT:
                    storeop = "stores"; break;
                case TYPE_DOUBLE:
                    storeop = "stored"; break;
                default:
                    storeop = "storel"; break; /* TYPE_INT/TYPE_STRUCT/TYPE_PTR */
            }
            int base = new_tmp();
            ll_assign(ll_strf("%%t%d", base), 'l', "alloc8", 1, ll_strf("%d", n > 0 ? n * sz : sz));
            char cls = type_qbe_class(elem);
            int i = 0;
            for (ExprList *l = e->elements; l; l = l->next, i++) {
                /* Coerce a narrower/wider element value into this array's
                   element class (e.g. int literal 65 for a byte[]; a double
                   literal for a float[]), mirroring the var-decl float
                   widen/narrow step — QBE has no implicit cross-class move. */
                TypeKind et = static_type_of(lt, l->expr);
                char elbuf[32];
                char *el = gen_expr(lt, l->expr, elbuf, sizeof(elbuf));
                char convbuf[32];
                if (needs_float_conv(et, elem)) {
                    int c = new_tmp();
                    const char *op = (cls == 'd') ? "exts" : "truncd";
                    ll_assign(ll_strf("%%t%d", c), (char)(cls), ll_strf("%s", op), 1, ll_strf("%s", el));
                    snprintf(convbuf, sizeof(convbuf), "%%t%d", c);
                    el = convbuf;
                }
                if (i == 0) {
                    ll_store(ll_strf("%s", storeop), ll_strf("%s", el), ll_strf("%%t%d", base));
                } else {
                    int addr = new_tmp();
                    ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", base), ll_strf("%d", i * sz));
                    ll_store(ll_strf("%s", storeop), ll_strf("%s", el), ll_strf("%%t%d", addr));
                }
            }
            snprintf(buf, bufsz, "%%t%d", base);
            return buf;
        }
        case EXPR_INDEX: {
            char arrbuf[32], idxbuf[32];
            char *arr = gen_expr(lt, e->lhs, arrbuf, sizeof(arrbuf));
            char *idx = gen_expr(lt, e->rhs, idxbuf, sizeof(idxbuf));
            TypeKind container_type = static_type_of(lt, e->lhs);
            int t = new_tmp();
            if (container_type == TYPE_STRING) {
                /* string[i]: bounds-check via strlen, then pointer arithmetic
                   by 1 byte and load a single byte. */
                gen_string_bounds_check(arr, idx);
                int addr = new_tmp();
                ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", arr), ll_strf("%s", idx));
                ll_assign(ll_strf("%%t%d", t), 'l', "loadub", 1, ll_strf("%%t%d", addr));
            } else if (container_type == TYPE_BYTE_LIST || container_type == TYPE_BOOL_LIST) {
                /* M20: list<byte>[i]: header + packed 1-byte elements */
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, 1, loop_proven_access(lt, e->lhs, e->rhs), addrbuf, sizeof(addrbuf));
                ll_assign(ll_strf("%%t%d", t), 'l', "loadub", 1, ll_strf("%s", addr));
            } else if (container_type == TYPE_STRUCT_LIST) {
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, list_stride_for(lt, e->lhs, container_type), loop_proven_access(lt, e->lhs, e->rhs), addrbuf, sizeof(addrbuf));
                snprintf(buf, bufsz, "%s", addr);
                return buf;
            } else if (container_type == TYPE_FLOAT_LIST || container_type == TYPE_DOUBLE_LIST || container_type == TYPE_STRING_LIST) {
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, 8, loop_proven_access(lt, e->lhs, e->rhs), addrbuf, sizeof(addrbuf));
                TypeKind elem = list_elem_type(container_type);
                char cls = type_qbe_class(elem);
                const char *loadop = elem == TYPE_FLOAT ? "loads" : elem == TYPE_DOUBLE ? "loadd" : "loadl";
                ll_assign(ll_strf("%%t%d", t), (char)(cls), ll_strf("%s", loadop), 1, ll_strf("%s", addr));
            } else if (container_type == TYPE_SLICE) {
                char addrbuf[32];
                gen_slice_elem_addr(lt, e->lhs, arr, idx, e->bounds_proven || loop_proven_access(lt, e->lhs, e->rhs), addrbuf, sizeof(addrbuf));
                TypeKind elem = static_slice_elem_of(lt, e->lhs);
                if (elem == TYPE_STRUCT) {
                    snprintf(buf, bufsz, "%s", addrbuf);
                    return buf;
                }
                char cls = type_qbe_class(elem);
                ll_assign(ll_strf("%%t%d", t), (char)(cls), ll_strf("%s", load_op_for(elem)), 1, ll_strf("%s", addrbuf));
            } else if (container_type == TYPE_PTR) {
                /* M26: T*[i] — address = base + i*sizeof(T), load
                   with the element's width. `i` is scaled by type_size(elem)
                   (1 for byte*, no mul needed), matching p+n arithmetic.
                   (M35: the T[][i] fixed-size-array half of this used to
                   share this branch; that type is gone now.) */
                TypeKind elem = static_elem_type_of(lt, e->lhs);
                int sz = ptr_pointee_step(lt, e->lhs);
                char addrbuf[32];
                emit_ptr_checked_idx(arr, idx, sz, "pointer index", addrbuf, sizeof(addrbuf));
                /* Struct eleman: deger, elemanin adresidir (bkz. *p); yukleme yok. */
                if (elem == TYPE_STRUCT) {
                    snprintf(buf, bufsz, "%s", addrbuf);
                    return buf;
                }
                char cls = type_qbe_class(elem);
                const char *loadop;
                switch (elem) {
                    case TYPE_INT8:  loadop = "loadsb"; break;
                    case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: loadop = "loadub"; break;
                    case TYPE_INT16:  loadop = "loadsh"; break;
                    case TYPE_UINT16: loadop = "loaduh"; break;
                    case TYPE_INT32:  loadop = "loadsw"; break;
                    case TYPE_UINT32: loadop = "loaduw"; break;
                    case TYPE_FLOAT:  loadop = "loads"; break;
                    case TYPE_DOUBLE: loadop = "loadd"; break;
                    default: loadop = "loadl"; break; /* TYPE_INT/TYPE_STRUCT/TYPE_PTR */
                }
                ll_assign(ll_strf("%%t%d", t), (char)(cls), ll_strf("%s", loadop), 1, ll_strf("%s", addrbuf));
            } else {
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, list_stride_for(lt, e->lhs, container_type), loop_proven_access(lt, e->lhs, e->rhs), addrbuf, sizeof(addrbuf));
                ll_assign(ll_strf("%%t%d", t), 'l', "loadl", 1, ll_strf("%s", addr));
            }
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_ADDR_OF: {
            /* Address-of: get the address of an lvalue (variable, array
               element, or struct field). For address-taken variables, the
               variable holds the stack address. */
            if (e->arg->kind == EXPR_IDENT) {
                int idx = local_find(lt, e->arg->name);
                if (idx != -1 && lt->types[idx] == TYPE_STRUCT) {
                    snprintf(buf, bufsz, "%%v_%s", e->arg->name);
                    return buf;
                }
                if (idx != -1 && lt->addr_taken[idx]) {
                    snprintf(buf, bufsz, "%%v_%s", e->arg->name);
                    StructDef *lsd = struct_of_var(e->arg->name);
                    emit_addr_reg(buf, lt->types[idx], lsd ? lsd->name : NULL, 0);
                    return buf;
                }
                if (e->arg->is_global && glob_find(e->arg->name)) {
                    /* &global: .data'daki yerin adresi */
                    int t = new_tmp();
                    ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("$g_%s", e->arg->name));
                    snprintf(buf, bufsz, "%%t%d", t);
                    Stmt *g = glob_find(e->arg->name);
                    emit_addr_reg(buf, g ? g->type : TYPE_INT, g ? g->struct_name : NULL, 1);
                    return buf;
                }
            } else if (e->arg->kind == EXPR_INDEX) {
                /* Address of array/list/pointer element. For fixed-size arrays
                   (T[]) and pointers (T*) the index is scaled by sizeof(T);
                   for dynamic lists the gen_elem_addr header+stride path is
                   reused as before. */
                char arrbuf[32], idxbuf[32], addrbuf[32];
                char *arr = gen_expr(lt, e->arg->lhs, arrbuf, sizeof(arrbuf));
                char *idx = gen_expr(lt, e->arg->rhs, idxbuf, sizeof(idxbuf));
                TypeKind container_type = static_type_of(lt, e->arg->lhs);
                char *addr = gen_scaled_idx_addr(lt, container_type, e->arg->lhs, arr, idx, addrbuf, sizeof(addrbuf));
                snprintf(buf, bufsz, "%s", addr);
                return buf;
            } else if (e->arg->kind == EXPR_FIELD && e->arg->lhs->kind == EXPR_IDENT) {
                /* M8: address of struct field: &p.y = base + offset */
                char bbuf[32];
                char *base = gen_expr(lt, e->arg->lhs, bbuf, sizeof(bbuf));
                StructDef *sd = struct_of_var(e->arg->lhs->name);
                Field *fd = struct_field_find(sd, e->arg->name);
                int addr = new_tmp();
                ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", fd ? fd->offset : 0));
                snprintf(buf, bufsz, "%%t%d", addr);
                Stmt *gb = e->arg->lhs->is_global ? glob_find(e->arg->lhs->name) : NULL;
                emit_addr_reg(buf, fd ? fd->type : TYPE_INT, fd ? fd->struct_name : NULL, gb ? 1 : 0);
                return buf;
            }
            /* Should not reach here if pre-pass is correct, but handle anyway */
            char argbuf[32];
            char *arg = gen_expr(lt, e->arg, argbuf, sizeof(argbuf));
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("%s", arg));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_DEREF: {
            /* M26: dereference — load from the pointer address, with the
               load width/opcode picked from the pointee's elem_type
               instead of a hardcoded byte-vs-int check. Signed integer
               widths use loadsb/loadsh/loadsw (sign-extending); unsigned
               widths (and byte, historically always unsigned) use
               loadub/loaduh/loaduw (zero-extending); 64-bit int/uint and
               struct base addresses use loadl unchanged; float/double get
               their own QBE register class (loads/loadd) via
               type_qbe_class(elem), matching the M25 float-local pattern
               above instead of assuming `l` like every non-float case. */
            char argbuf[32];
            char *arg = gen_expr(lt, e->arg, argbuf, sizeof(argbuf));
            TypeKind elem = static_elem_type_of(lt, e->arg);
            char pchk[32];
            if (elem != TYPE_STRUCT)
                arg = emit_ptr_checked_addr(arg, ptr_access_width(lt, e->arg, elem), "pointer dereference", pchk, sizeof(pchk));
            /* Struct degerler adres olarak temsil edilir (bkz. struct
               degiskenler): *p'nin degeri p'nin kendisidir. Burada bellekten
               yukleme yapmak, yapinin ilk alanini adres sanip ona gitmek
               demekti (segfault). */
            if (elem == TYPE_STRUCT) {
                snprintf(buf, bufsz, "%s", arg);
                return buf;
            }
            char cls = type_qbe_class(elem);
            const char *loadop;
            switch (elem) {
                case TYPE_INT8:  loadop = "loadsb"; break;
                case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: loadop = "loadub"; break;
                case TYPE_INT16:  loadop = "loadsh"; break;
                case TYPE_UINT16: loadop = "loaduh"; break;
                case TYPE_INT32:  loadop = "loadsw"; break;
                case TYPE_UINT32: loadop = "loaduw"; break;
                case TYPE_FLOAT:  loadop = "loads"; break;
                case TYPE_DOUBLE: loadop = "loadd"; break;
                default: loadop = "loadl"; break; /* TYPE_INT/TYPE_INT64/TYPE_UINT64/TYPE_STRUCT/TYPE_PTR */
            }
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), (char)(cls), ll_strf("%s", loadop), 1, ll_strf("%s", arg));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_CALL: {
            /* M12: sysprog builtins - thin wrappers over libc malloc/free
               and a raw 6-arg Linux syscall, implemented as tiny C helpers
               in runtime.c (rapidc_alloc/rapidc_free/rapidc_syscall6) so
               codegen doesn't need to hand-roll the x86-64 `syscall`
               instruction or manage registers itself; QBE's own register
               allocator handles argument placement for the call just like
               any other runtime call. */
            if (strcmp(e->name, "alloc") == 0) {
                char abuf[32];
                char *sz = gen_expr(lt, e->args->expr, abuf, sizeof(abuf));
                int t = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", t), 'l', g_freestanding ? "$rapidc_alloc" : "$rapidc_alloc_tagged"); ll_call_arg('l', ll_strf("%s", sz)); ll_call_end(); }
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            if (strcmp(e->name, "free") == 0) {
                char abuf[32];
                char *ptr = gen_expr(lt, e->args->expr, abuf, sizeof(abuf));
                { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%s", ptr)); ll_call_end(); }
                /* A4: sahipli bir yerel serbest birakildiginda degeri NULL yapilir;
                   kapsam sonundaki yikim free(NULL) olup zararsizdir. Bu, bayragi
                   degistirmeden cift serbest birakmayi onler. */
                if (e->args->expr->kind == EXPR_IDENT) {
                    int fi = local_find(lt, e->args->expr->name);
                    if (fi >= 0 && lt->owned[fi] &&
                        (lt->types[fi] == TYPE_STRING || is_list_type(lt->types[fi])))
                        ll_assign(ll_strf("%%v_%s", e->args->expr->name), 'l', "copy", 1, "0");
                }
                return NULL;
            }
            /* M41: toInt(enum) - enum degeri zaten bir tamsayi, kopya yeterli. */
            if (strcmp(e->name, "__enum_to_int") == 0) {
                char abuf[32];
                char *a = gen_expr(lt, e->args->expr, abuf, sizeof(abuf));
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("%s", a));
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            if (strcmp(e->name, "__len_list_struct") == 0) {
                char ab[32];
                char *av = gen_expr(lt, e->args->expr, ab, sizeof(ab));
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'l', "loadl", 1, ll_strf("%s", av));
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            if (strcmp(e->name, "__list_struct_copy") == 0) {
                char ab[32];
                char *av = gen_expr(lt, e->args->expr, ab, sizeof(ab));
                int t = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_glist_copy"); ll_call_arg('l', ll_strf("%s", av)); ll_call_arg('l', ll_strf("%d", list_stride_for(lt, e->args->expr, TYPE_STRUCT_LIST))); ll_call_end(); }
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            /* M9: list builtins. `push` grows/reallocates at runtime, so the
               result must be written back into the list variable itself
               (semantic.c already required push's first argument to be a
               plain identifier) — everything else is a normal-looking call
               into the runtime helpers in runtime.c. */
            if (strcmp(e->name, "push") == 0) {
                char lbuf[32], vbuf[32];
                /* A4: yapi alanindaki liste: baslik alandan okunur ve alana geri yazilir
                   (push yeniden tahsis edebilir). */
                Field *pff = NULL;
                char paddr[32];
                char *listval;
                if (e->args->expr->kind == EXPR_FIELD) {
                    Expr *fe = e->args->expr;
                    StructDef *psd = struct_def_of_expr(fe->lhs);
                    pff = psd ? struct_field_find(psd, fe->name) : NULL;
                    char bb[32];
                    char *bse = gen_expr(lt, fe->lhs, bb, sizeof(bb));
                    char bcopy[32];
                    snprintf(bcopy, sizeof(bcopy), "%s", bse);
                    int aa = new_tmp(), lv = new_tmp();
                    ll_assign(ll_strf("%%t%d", aa), 'l', "add", 2, ll_strf("%s", bcopy), ll_strf("%d", pff ? pff->offset : 0));
                    snprintf(paddr, sizeof(paddr), "%%t%d", aa);
                    ll_assign(ll_strf("%%t%d", lv), 'l', "loadl", 1, ll_strf("%s", paddr));
                    snprintf(lbuf, sizeof(lbuf), "%%t%d", lv);
                    listval = lbuf;
                } else {
                    listval = gen_expr(lt, e->args->expr, lbuf, sizeof(lbuf));
                }
                char *val = gen_expr(lt, e->args->next->expr, vbuf, sizeof(vbuf));
                TypeKind list_type = static_type_of(lt, e->args->expr);
                int t = new_tmp();
                if (list_type == TYPE_FLOAT_LIST || list_type == TYPE_DOUBLE_LIST) {
                    TypeKind elem = list_elem_type(list_type);
                    TypeKind vt = static_type_of(lt, e->args->next->expr);
                    char cvb[32];
                    if (elem == TYPE_FLOAT && vt == TYPE_DOUBLE) {
                        int w = new_tmp();
                        ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
                        snprintf(cvb, sizeof(cvb), "%%t%d", w); val = cvb;
                    } else if (elem == TYPE_DOUBLE && vt == TYPE_FLOAT) {
                        int w = new_tmp();
                        ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
                        snprintf(cvb, sizeof(cvb), "%%t%d", w); val = cvb;
                    }
                    { ll_call_begin(ll_strf("%%t%d", t), 'l', elem == TYPE_FLOAT ? "$rapidc_flist_push" : "$rapidc_dlist_push"); ll_call_arg('l', ll_strf("%s", listval)); ll_call_arg(elem == TYPE_FLOAT ? 's' : 'd', ll_strf("%s", val)); ll_call_end(); }
                } else if (list_type == TYPE_STRING_LIST) {
                    { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_slist_push"); ll_call_arg('l', ll_strf("%s", listval)); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
                } else if (list_type == TYPE_STRUCT_LIST) {
                    { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_glist_push"); ll_call_arg('l', ll_strf("%s", listval)); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", list_stride_for(lt, e->args->expr, TYPE_STRUCT_LIST))); ll_call_end(); }
                } else if (list_type == TYPE_BYTE_LIST || list_type == TYPE_BOOL_LIST) {
                    { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_blist_push"); ll_call_arg('l', ll_strf("%s", listval)); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
                } else {
                    /* M69: inline fast path for push: if len < cap, write the
                       element and bump len in place; call the runtime only
                       when the list must grow. */
                    int lslow = new_label(), lfast = new_label(), ldone = new_label();
                    int len = new_tmp(), capaddr = new_tmp(), cap = new_tmp(), cmp = new_tmp();
                    int slowres = new_tmp(), data = new_tmp(), off = new_tmp();
                    int eaddr = new_tmp(), one = new_tmp(), okres = new_tmp();
                    ll_assign(ll_strf("%%t%d", len), 'l', "loadl", 1, ll_strf("%s", listval));
                    ll_assign(ll_strf("%%t%d", capaddr), 'l', "add", 2, ll_strf("%s", listval), "8");
                    ll_assign(ll_strf("%%t%d", cap), 'l', "loadl", 1, ll_strf("%%t%d", capaddr));
                    ll_assign(ll_strf("%%t%d", cmp), 'w', "csltl", 2, ll_strf("%%t%d", len), ll_strf("%%t%d", cap));
                    ll_jnz(ll_strf("%%t%d", cmp), lfast, lslow);
                    /* Hızlı yol düz düşsün (fallthrough), yavaş yol dışarıda kalsın. */
                    ll_label(lfast);
                    ll_assign(ll_strf("%%t%d", data), 'l', "add", 2, ll_strf("%s", listval), "16");
                    ll_assign(ll_strf("%%t%d", off), 'l', "mul", 2, ll_strf("%%t%d", len), "8");
                    ll_assign(ll_strf("%%t%d", eaddr), 'l', "add", 2, ll_strf("%%t%d", data), ll_strf("%%t%d", off));
                    ll_store("storel", ll_strf("%s", val), ll_strf("%%t%d", eaddr));
                    ll_assign(ll_strf("%%t%d", one), 'l', "add", 2, ll_strf("%%t%d", len), "1");
                    ll_store("storel", ll_strf("%%t%d", one), ll_strf("%s", listval));
                    ll_assign(ll_strf("%%t%d", okres), 'l', "copy", 1, ll_strf("%s", listval));
                    ll_jmp(ldone);
                    ll_label(lslow);
                    { ll_call_begin(ll_strf("%%t%d", slowres), 'l', "$rapidc_list_push"); ll_call_arg('l', ll_strf("%s", listval)); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
                    ll_jmp(ldone);
                    ll_label(ldone);
                    ll_assign(ll_strf("%%t%d", t), 'l', "phi", 4, ll_strf("@L%d", lslow), ll_strf("%%t%d", slowres), ll_strf("@L%d", lfast), ll_strf("%%t%d", okres));
                }
                if (pff) {
                    ll_store("storel", ll_strf("%%t%d", t), ll_strf("%s", paddr));
                    return NULL;
                }
                const char *varname = e->args->expr->name;
                if (e->args->expr->kind == EXPR_IDENT && e->args->expr->is_global && glob_find(varname)) {
                    ll_store("storel", ll_strf("%%t%d", t), ll_strf("$g_%s", varname)); /* push yeniden tahsis edebilir */
                    return NULL;
                }
                int idx = local_find(lt, varname);
                if (idx != -1 && lt->addr_taken[idx]) {
                    ll_store("storel", ll_strf("%%t%d", t), ll_strf("%%v_%s", varname));
                } else {
                    ll_assign(ll_strf("%%v_%s", varname), 'l', "copy", 1, ll_strf("%%t%d", t));
                }
                return NULL;
            }
            {
                /* M69: len(list<int>/list<byte>) govdesi tek satirsa cagriyi
                   yerinde loadl ile degistir. */
                FuncInfo *lfi = func_info_find(e->name);
                if (lfi && lfi->inline_len == 1 && e->args && !e->args->next) {
                    char ab[32];
                    char *av = gen_expr(lt, e->args->expr, ab, sizeof(ab));
                    int lt_tmp = new_tmp();
                    ll_assign(ll_strf("%%t%d", lt_tmp), 'l', "loadl", 1, ll_strf("%s", av));
                    snprintf(buf, bufsz, "%%t%d", lt_tmp);
                    return buf;
                }
                /* Dilim len(): baslik gecerliyse uzunlugu dogrudan oku; null
                   baslik (sifir struct alani) runtime ile ayni sekilde 0. */
                /* M73: string len() — govde tek satir `return rapidc_strlen(s);`
                   ise ara fonksiyonu ve kapsam giris/cikisini atlayip dogrudan
                   rapidc_strlen cagir. */
                if (lfi && lfi->inline_len == 3 && e->args && !e->args->next) {
                    char ab[32];
                    char *av = gen_expr(lt, e->args->expr, ab, sizeof(ab));
                    int st = static_type_of(lt, e->args->expr);
                    int lt_tmp = new_tmp();
                    if (st != TYPE_STRING) {
                        { ll_call_begin(ll_strf("%%t%d", lt_tmp), 'l', "$rapidc_strlen"); ll_call_arg('l', ll_strf("%s", av)); ll_call_end(); }
                    } else {
                        { ll_call_begin(ll_strf("%%t%d", lt_tmp), 'l', "$rapidc_strlen"); ll_call_arg('l', ll_strf("%s", av)); ll_call_end(); }
                    }
                    snprintf(buf, bufsz, "%%t%d", lt_tmp);
                    return buf;
                }
                if (lfi && lfi->inline_len == 2 && e->args && !e->args->next && !g_reclaim) {
                    char ab[32];
                    char *av = gen_expr(lt, e->args->expr, ab, sizeof(ab));
                    int lt_tmp = new_tmp(), nz = new_tmp(), z = new_tmp(), lv = new_tmp();
                    int lnu = new_label(), lnn = new_label(), ldn = new_label();
                    ll_assign(ll_strf("%%t%d", nz), 'l', "cnel", 2, ll_strf("%s", av), "0");
                    ll_jnz(ll_strf("%%t%d", nz), lnn, lnu);
                    ll_label(lnu);
                    ll_assign(ll_strf("%%t%d", z), 'l', "copy", 1, "0");
                    ll_jmp(ldn);
                    ll_label(lnn);
                    ll_assign(ll_strf("%%t%d", lv), 'l', "loadl", 1, ll_strf("%s", av));
                    ll_jmp(ldn);
                    ll_label(ldn);
                    ll_assign(ll_strf("%%t%d", lt_tmp), 'l', "phi", 4, ll_strf("@L%d", lnu), ll_strf("%%t%d", z), ll_strf("@L%d", lnn), ll_strf("%%t%d", lv));
                    snprintf(buf, bufsz, "%%t%d", lt_tmp);
                    return buf;
                }
            }
            char argbufs[16][32];
            char *argvals[16];
            FuncInfo *fi = func_info_find(e->name);
            int n = 0;
            for (ExprList *l = e->args; l; l = l->next, n++) {
                argvals[n] = gen_expr(lt, l->expr, argbufs[n], sizeof(argbufs[n]));
                /* M74: FFI siniri — C tarafina giden isaretcinin ust 16
                   bitindeki nesil etiketi silinir (shl 16 / shr 16). */
                TypeKind at = static_type_of(lt, l->expr);
                if (fi && fi->is_extern && (at == TYPE_PTR || at == TYPE_STRING)) {
                    int sh = new_tmp(), ut = new_tmp();
                    ll_assign(ll_strf("%%t%d", sh), 'l', "shl", 2, argvals[n], "16");
                    ll_assign(ll_strf("%%t%d", ut), 'l', "shr", 2, ll_strf("%%t%d", sh), "16");
                    snprintf(argbufs[n], sizeof(argbufs[n]), "%%t%d", ut);
                    argvals[n] = argbufs[n];
                }
            }
            int is_void = fi && fi->ret_type == TYPE_VOID;

            int t = -1;
            char rcls = fi ? type_qbe_class(fi->ret_type) : 'l';
            if (!is_void) t = new_tmp();
            g_call_asm_modifiers = e->asm_modifiers;
            ll_call_begin(is_void ? NULL : ll_strf("%%t%d", t),
                          is_void ? 0 : rcls,
                          ll_strf("%s%s", (fi && fi->is_extern) ? "$" : "$f_", e->name));
            {
                int i = 0;
                for (ExprList *l = e->args; l; l = l->next, i++) {
                    TypeKind at = static_type_of(lt, l->expr);
                    ll_call_arg(type_qbe_class(at), argvals[i]);
                }
                if (fi && fi->is_variadic) ll_call_variadic();
            }
            ll_call_end();

            if (is_void) return NULL;
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_FUNC_REF: {
            /* Kapanis (closure) degeri: {kod, ortam} cifti icin heap'te 16
               bayt. Adlandirilmis fonksiyonlar icin ortam NULL'dir ve kod,
               ilk gizli parametre olarak ortami alan ince gecis (trampoline)
               $f_<ad>__clos'tur. */
            FuncInfo *rfi = func_info_find(e->name);
            if (rfi) rfi->addr_taken = 1;
            int base = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", base), 'l', "$rapidc_alloc"); ll_call_arg('l', "16"); ll_call_end(); }
            int code = new_tmp();
            ll_assign(ll_strf("%%t%d", code), 'l', "copy", 1, ll_strf("$f_%s__clos", e->name));
            ll_store("storel", ll_strf("%%t%d", code), ll_strf("%%t%d", base));
            int a8 = new_tmp();
            ll_assign(ll_strf("%%t%d", a8), 'l', "add", 2, ll_strf("%%t%d", base), "8");
            ll_store("storel", "0", ll_strf("%%t%d", a8));
            snprintf(buf, bufsz, "%%t%d", base);
            return buf;
        }
        case EXPR_LAMBDA: {
            /* Lambda: yakalanan degerleri ortam bloguna yaz, sonra {kod,
               ortam} kapanis kaydini olustur. Govde fonksiyonu gizli ortam
               parametresiyle birlikte ayrica uretilir. */
            LambdaInfo *li = e->lam;
            int nc = li ? li->capture_count : 0;
            int env = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", env), 'l', "$rapidc_alloc"); ll_call_arg('l', ll_strf("%d", nc > 0 ? nc * 8 : 8)); ll_call_end(); }
            for (int i = 0; i < nc; i++) {
                Capture *c = &li->captures[i];
                Expr id;
                memset(&id, 0, sizeof(id));
                id.kind = EXPR_IDENT;
                id.name = c->name;
                id.line = e->line;
                id.file = e->file;
                char vb[32];
                char *v = gen_expr(lt, &id, vb, sizeof(vb));
                /* Kacis edebilen kapanislar icin string/liste/struct degerin
                   sahipli bir kopyasini yakala (sigmadan calisma zamani). */
                if (c->type == TYPE_STRING) {
                    int cp = new_tmp();
                    { ll_call_begin(ll_strf("%%t%d", cp), 'l', "$rapidc_strdup_nn"); ll_call_arg('l', ll_strf("%s", v)); ll_call_end(); }
                    snprintf(vb, sizeof(vb), "%%t%d", cp);
                    v = vb;
                } else if (is_list_type(c->type)) {
                    int cp = new_tmp();
                    if (c->type == TYPE_STRUCT_LIST) {
                        StructDef *csd2 = c->elem_struct_name ? struct_find(c->elem_struct_name) : NULL;
                        { ll_call_begin(ll_strf("%%t%d", cp), 'l', "$rapidc_glist_copy"); ll_call_arg('l', ll_strf("%s", v)); ll_call_arg('l', ll_strf("%d", csd2 && csd2->size > 0 ? csd2->size : 8)); ll_call_end(); }
                    } else {
                        { ll_call_begin(ll_strf("%%t%d", cp), 'l', ll_strf("$%s", list_copy_fn(c->type))); ll_call_arg('l', ll_strf("%s", v)); ll_call_end(); }
                    }
                    snprintf(vb, sizeof(vb), "%%t%d", cp);
                    v = vb;
                } else if (c->type == TYPE_STRUCT) {
                    StructDef *csd = c->struct_name ? struct_find(c->struct_name) : NULL;
                    int cp = new_tmp();
                    { ll_call_begin(ll_strf("%%t%d", cp), 'l', "$rapidc_alloc"); ll_call_arg('l', ll_strf("%d", csd && csd->size > 0 ? csd->size : 8)); ll_call_end(); }
                    char cbuf[32];
                    snprintf(cbuf, sizeof(cbuf), "%%t%d", cp);
                    emit_struct_copy_into(csd, cbuf, v);
                    snprintf(vb, sizeof(vb), "%%t%d", cp);
                    v = vb;
                }
                int addr = new_tmp();
                ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", env), ll_strf("%d", i * 8));
                char abuf[32];
                snprintf(abuf, sizeof(abuf), "%%t%d", addr);
                emit_store_typed(abuf, 0, c->type, v);
            }
            int base = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", base), 'l', "$rapidc_alloc"); ll_call_arg('l', "16"); ll_call_end(); }
            int code = new_tmp();
            ll_assign(ll_strf("%%t%d", code), 'l', "copy", 1, ll_strf("$f_%s", li ? li->fn_name : "__lambda_missing"));
            ll_store("storel", ll_strf("%%t%d", code), ll_strf("%%t%d", base));
            int a8 = new_tmp();
            ll_assign(ll_strf("%%t%d", a8), 'l', "add", 2, ll_strf("%%t%d", base), "8");
            ll_store("storel", ll_strf("%%t%d", env), ll_strf("%%t%d", a8));
            snprintf(buf, bufsz, "%%t%d", base);
            return buf;
        }
        case EXPR_CALL_INDIRECT: {
            /* Kapanis kaydi {kod, ortam}: kodu ve ortami yukle, cagriyi
               ilk arguman olarak ortam isaretcisiyle yap. */
            char calleebuf[32];
            char *callee = gen_expr(lt, e->lhs, calleebuf, sizeof(calleebuf));
            int code_t = new_tmp(), env_t = new_tmp(), c8 = new_tmp();
            ll_assign(ll_strf("%%t%d", code_t), 'l', "loadl", 1, ll_strf("%s", callee));
            ll_assign(ll_strf("%%t%d", c8), 'l', "add", 2, ll_strf("%s", callee), "8");
            ll_assign(ll_strf("%%t%d", env_t), 'l', "loadl", 1, ll_strf("%%t%d", c8));
            char codebuf[32];
            snprintf(codebuf, sizeof(codebuf), "%%t%d", code_t);
            char argbufs[16][32];
            char *argvals[16];
            char argcls[16];
            int n = 0;
            FnType *ft = e->fn_sig; /* M40: imza biliniyorsa sinif/dondurme dogru uretilir */
            for (ExprList *l = e->args; l && n < 16; l = l->next, n++) {
                argvals[n] = gen_expr(lt, l->expr, argbufs[n], sizeof(argbufs[n]));
                argcls[n] = 'l';
                if (ft && n < ft->param_count && n < 8 && type_is_float(ft->pt[n])) {
                    TypeKind at = static_type_of(lt, l->expr);
                    char want = type_qbe_class(ft->pt[n]);
                    argcls[n] = want;
                    if (type_is_float(at) && at != ft->pt[n]) {
                        int w = new_tmp();
                        if (want == 'd') ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", argvals[n]));
                        else             ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", argvals[n]));
                        snprintf(argbufs[n], sizeof(argbufs[n]), "%%t%d", w);
                        argvals[n] = argbufs[n];
                    }
                }
            }
            int is_void = ft && ft->ret == TYPE_VOID;
            char rcls = (ft && type_is_float(ft->ret)) ? type_qbe_class(ft->ret) : 'l';
            int t = -1;
            if (!is_void) t = new_tmp();
            ll_call_begin(is_void ? NULL : ll_strf("%%t%d", t),
                          is_void ? 0 : rcls, codebuf);
            ll_call_arg('l', ll_strf("%%t%d", env_t));
            for (int i = 0; i < n; i++) ll_call_arg(argcls[i], argvals[i]);
            ll_call_end();
            if (is_void) return NULL;
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_THREAD_SPAWN: {
            char abuf[32];
            char *fnv = gen_expr(lt, e->args->expr, abuf, sizeof(abuf));
            int t = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_thread_spawn"); ll_call_arg('l', ll_strf("%s", fnv)); ll_call_end(); }
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_THREAD_JOIN: {
            char abuf[32];
            char *hv = gen_expr(lt, e->args->expr, abuf, sizeof(abuf));
            int t = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_thread_join"); ll_call_arg('l', ll_strf("%s", hv)); ll_call_end(); }
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_FIELD: {
            /* M8: `p.f` — struct var's %v_<name> holds the stack base
               pointer; load the field from base + offset.
               BUG-01 fix: when the field is itself struct-typed, its
               "value" (mirroring how a struct variable's value is its
               base pointer, see STMT_VAR_DECL/EXPR_STRUCT_LITERAL) is the
               *address* of the nested struct's storage inside the parent
               — i.e. `addr` itself — not a scalar loaded through that
               address. Loading it as an `l` here previously handed the
               first 8 bytes of the nested struct's own contents back as
               if they were a pointer, so a later `.field` on that bogus
               "pointer" dereferenced garbage (crash or silent garbage
               value depending on what was there). */
            char bbuf[32];
            char *base = gen_expr(lt, e->lhs, bbuf, sizeof(bbuf));
            /* BUG-02 fix: struct_def_of_expr resolves the base's struct
               even when the base is itself a nested field (o.inner.a),
               not just a bare variable (o.inner). */
            StructDef *sd = struct_def_of_expr(e->lhs);
            Field *fd = struct_field_find(sd, e->name);
            int addr = new_tmp();
            ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", fd ? fd->offset : 0));
            if (fd && fd->type == TYPE_STRUCT) {
                snprintf(buf, bufsz, "%%t%d", addr);
                return buf;
            }
            char addrbuf[32];
            snprintf(addrbuf, sizeof(addrbuf), "%%t%d", addr);
            return emit_load_typed_addr(addrbuf, fd ? fd->type : TYPE_INT, buf, bufsz);
        }
        case EXPR_ENUM_LITERAL: {
            /* M8: enums are plain ints at runtime. Veri tasiyan enum birim
               varyanti ise {tag, payload...} struct'i olarak uretilir. */
            EnumDef *ed = e->enum_name ? enum_find(e->enum_name) : NULL;
            if (ed && ed->is_data) {
                StructDef *sd = struct_find(e->enum_name);
                int base = new_tmp();
                ll_assign(ll_strf("%%t%d", base), 'l', "alloc8", 1, ll_strf("%d", sd && sd->size > 0 ? sd->size : 8));
                char basebuf[32];
                snprintf(basebuf, sizeof(basebuf), "%%t%d", base);
                if (sd) emit_struct_zero(sd, basebuf);
                int v = enum_member_value(ed, e->member_name);
                int tg = new_tmp();
                ll_assign(ll_strf("%%t%d", tg), 'l', "copy", 1, ll_strf("%d", v));
                char tbuf[32];
                snprintf(tbuf, sizeof(tbuf), "%%t%d", tg);
                emit_store_typed(basebuf, 0, TYPE_INT, tbuf);
                snprintf(buf, bufsz, "%%t%d", base);
                return buf;
            }
            int v = ed ? enum_member_value(ed, e->member_name) : 0;
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("%d", v));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_ENUM_CTOR: {
            EnumDef *ed = e->enum_name ? enum_find(e->enum_name) : NULL;
            StructDef *sd = e->enum_name ? struct_find(e->enum_name) : NULL;
            EnumMember *m = ed ? enum_member_find(ed, e->member_name) : NULL;
            if (!sd || !m) {
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, "0");
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            int base = new_tmp();
            ll_assign(ll_strf("%%t%d", base), 'l', "alloc8", 1, ll_strf("%d", sd->size > 0 ? sd->size : 8));
            char basebuf[32];
            snprintf(basebuf, sizeof(basebuf), "%%t%d", base);
            emit_struct_zero(sd, basebuf);
            int tg = new_tmp();
            ll_assign(ll_strf("%%t%d", tg), 'l', "copy", 1, ll_strf("%d", m->tag));
            char tbuf[32];
            snprintf(tbuf, sizeof(tbuf), "%%t%d", tg);
            emit_store_typed(basebuf, 0, TYPE_INT, tbuf);
            Param *p = m->payload;
            int pi = 0;
            for (ExprList *l = e->args; l && p; l = l->next, p = p->next, pi++) {
                char fn[64];
                snprintf(fn, sizeof(fn), "__v%d_p%d", m->tag, pi);
                Field *fd = struct_field_find(sd, fn);
                char abuf[32];
                char *v = gen_expr(lt, l->expr, abuf, sizeof(abuf));
                TypeKind at = static_type_of(lt, l->expr);
                if (fd && (fd->type == TYPE_FLOAT || fd->type == TYPE_DOUBLE)) {
                    if (fd->type == TYPE_DOUBLE && at == TYPE_FLOAT) {
                        int w = new_tmp();
                        ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", v));
                        snprintf(abuf, sizeof(abuf), "%%t%d", w);
                        v = abuf;
                    } else if (fd->type == TYPE_FLOAT && at == TYPE_DOUBLE) {
                        int w = new_tmp();
                        ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", v));
                        snprintf(abuf, sizeof(abuf), "%%t%d", w);
                        v = abuf;
                    }
                }
                if (fd) emit_store_typed(basebuf, fd->offset, fd->type, v);
            }
            snprintf(buf, bufsz, "%%t%d", base);
            return buf;
        }
        case EXPR_STRUCT_LITERAL: {
            /* M8: allocate a fresh stack block, zero every field, then store
               each listed initializer at its field offset. The base pointer
               is the struct's "value". */
            /* BUG-2 fix: gen_struct_literal_into now recurses correctly
               when a field is itself struct-typed — it byte-copies the
               nested literal's fields into this field's slot (via
               emit_struct_copy_into) instead of storing the nested
               literal's base pointer as if it were a scalar value, which
               previously left nested fields holding uninitialized stack
               garbage. */
            StructDef *sd = e->name ? struct_find(e->name) : NULL;
            int base = new_tmp();
            ll_assign(ll_strf("%%t%d", base), 'l', "alloc8", 1, ll_strf("%d", sd && sd->size > 0 ? sd->size : 8));
            char basebuf[32];
            snprintf(basebuf, sizeof(basebuf), "%%t%d", base);
            gen_struct_literal_into(lt, e, sd, basebuf);
            snprintf(buf, bufsz, "%%t%d", base);
            return buf;
        }
        case EXPR_BINOP: {
            /* M68: fold constant integer operands to a single constant. */
            rc_i64 folded;
            if (fold_binop_const(lt, e, &folded)) {
                int ft = new_tmp();
                ll_assign(ll_strf("%%t%d", ft), 'l', "copy", 1, LL_STRF_I64(folded));
                char tb[32], nb[32];
                snprintf(tb, sizeof(tb), "%%t%d", ft);
                char *res = int_norm(static_type_of(lt, e), tb, nb, sizeof(nb));
                snprintf(buf, bufsz, "%s", res);
                return buf;
            }
            char lbuf[32], rbuf[32];
            TypeKind ltype = static_type_of(lt, e->lhs);
            TypeKind rtype = static_type_of(lt, e->rhs);
            /* SIMD: vektor-binop -> runtime rapidc_simd_<tip>_<islem> cagrisi. */
            if (type_is_vec(ltype)) {
                char *l = gen_expr(lt, e->lhs, lbuf, sizeof(lbuf));
                char *r = gen_expr(lt, e->rhs, rbuf, sizeof(rbuf));
                const char *opn = NULL;
                int is_cmp = 0;
                switch (e->op) {
                    case OP_ADD: opn = "add"; break;
                    case OP_SUB: opn = "sub"; break;
                    case OP_MUL: opn = "mul"; break;
                    case OP_DIV: opn = "div"; break;
                    case OP_BAND: opn = "and"; break;
                    case OP_BOR: opn = "or"; break;
                    case OP_BXOR: opn = "xor"; break;
                    case OP_SHL: opn = "shl"; break;
                    case OP_SHR: opn = "shr"; break;
                    case OP_EQ: opn = "eq"; is_cmp = 1; break;
                    case OP_NE: opn = "ne"; is_cmp = 1; break;
                    case OP_LT: opn = "lt"; is_cmp = 1; break;
                    case OP_LE: opn = "le"; is_cmp = 1; break;
                    case OP_GT: opn = "gt"; is_cmp = 1; break;
                    case OP_GE: opn = "ge"; is_cmp = 1; break;
                    default: opn = "add"; break;
                }
                if ((e->op == OP_SHL || e->op == OP_SHR) && !type_is_vec(rtype))
                    opn = (e->op == OP_SHL) ? "shls" : "shrs";
                char cls = type_qbe_class(ltype);
                char rcls = is_cmp ? type_qbe_class(type_vec_mask(ltype)) : cls;
                int t = new_tmp();
                ll_call_begin(ll_strf("%%t%d", t), rcls, ll_strf("$rapidc_simd_%s_%s", type_kind_name(ltype), opn));
                ll_call_arg(cls, l);
                ll_call_arg(type_is_vec(rtype) ? cls : 'l', r);
                ll_call_end();
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            char *l = gen_expr(lt, e->lhs, lbuf, sizeof(lbuf));
            char *r = gen_expr(lt, e->rhs, rbuf, sizeof(rbuf));
            int t = new_tmp();
            /* M25: if either operand is float-family, this is a floating
               binop. Pick a single common class (double wins over float,
               matching semantic.c's type_float_promote), widen whichever
               side is the narrower `s` with `exts` first (QBE's compare/
               arith instructions require both operands to already be the
               same class — there's no implicit float<->double promotion at
               the IL level the way C has). Comparisons still yield a plain
               `l` (0/1) result even though the *inputs* are s/d. */
            if (type_is_float(ltype) || type_is_float(rtype)) {
                char cls = (ltype == TYPE_DOUBLE || rtype == TYPE_DOUBLE) ? 'd' : 's';
                if (cls == 'd' && ltype == TYPE_FLOAT) {
                    int wl = new_tmp();
                    ll_assign(ll_strf("%%t%d", wl), 'd', "exts", 1, ll_strf("%s", l));
                    snprintf(lbuf, sizeof(lbuf), "%%t%d", wl);
                    l = lbuf;
                }
                if (cls == 'd' && rtype == TYPE_FLOAT) {
                    int wr = new_tmp();
                    ll_assign(ll_strf("%%t%d", wr), 'd', "exts", 1, ll_strf("%s", r));
                    snprintf(rbuf, sizeof(rbuf), "%%t%d", wr);
                    r = rbuf;
                }
                /* QBE, sabit sifira bolmeyi (ornegin `0.0 / 0.0`) "null divisor"
                   diye reddeder. Sabit sifir bolenli float bolme, IEEE sonucunu
                   veren runtime yardimcisina cagrilir (rapidc_fdiv_d/_s). */
                if (e->op == OP_DIV && e->rhs && e->rhs->kind == EXPR_FLOAT_LITERAL
                    && e->rhs->fnum == 0.0) {
                    { ll_call_begin(ll_strf("%%t%d", t), (char)(cls), ll_strf("$rapidc_fdiv_%c", cls)); ll_call_arg((char)(cls), ll_strf("%s", l)); ll_call_arg((char)(cls), ll_strf("%s", r)); ll_call_end(); }
                } else switch (e->op) {
                    case OP_EQ: ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("ceq%c", cls), 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_NE: ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("cne%c", cls), 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_LT: ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("clt%c", cls), 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_LE: ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("cle%c", cls), 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_GT: ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("cgt%c", cls), 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_GE: ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("cge%c", cls), 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_ADD: ll_assign(ll_strf("%%t%d", t), (char)(cls), "add", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_SUB: ll_assign(ll_strf("%%t%d", t), (char)(cls), "sub", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_MUL: ll_assign(ll_strf("%%t%d", t), (char)(cls), "mul", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_DIV: ll_assign(ll_strf("%%t%d", t), (char)(cls), "div", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                    case OP_POW:
                        /* Float power has no QBE instruction; lowered to a
                           runtime helper, same convention as string + via
                           rapidc_strcat below. `d`/`s` class picked by cls. */
                        if (cls == 'd') {
                            { ll_call_begin(ll_strf("%%t%d", t), 'd', "$rapidc_fpow"); ll_call_arg('d', ll_strf("%s", l)); ll_call_arg('d', ll_strf("%s", r)); ll_call_end(); }
                        } else {
                            { ll_call_begin(ll_strf("%%t%d", t), 's', "$rapidc_fpow_s"); ll_call_arg('s', ll_strf("%s", l)); ll_call_arg('s', ll_strf("%s", r)); ll_call_end(); }
                        }
                        break;
                    case OP_MOD: case OP_BAND: case OP_BOR: case OP_BXOR:
                    case OP_SHL: case OP_SHR:
                        /* unreachable: semantic.c restricts these to
                           integer operands, so this branch (float-family)
                           never sees them. */
                        break;
                }
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            switch (e->op) {
                case OP_EQ: case OP_NE: {
                    if (ltype == TYPE_STRING && rtype == TYPE_STRING) {
                        /* M36: string ==/!= artik ICERIK karsilastirir (onceden
                           pointer kimligi: "hello" == ("hel"+"lo") false idi).
                           Iki taraf da TYPE_STRING oldugunda strcmp'e iner;
                           `s == null` gibi (null TYPE_PTR'dir) durumlar eskisi
                           gibi pointer karsilastirmasi olarak kalir, cunku
                           strcmp(NULL, ...) cokerdi. */
                        int c = new_tmp();
                        { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_strcmp"); ll_call_arg('l', ll_strf("%s", l)); ll_call_arg('l', ll_strf("%s", r)); ll_call_end(); }
                        ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("%s", e->op == OP_EQ ? "ceql" : "cnel"), 2, ll_strf("%%t%d", c), "0");
                    } else if (e->op == OP_EQ) {
                        ll_assign(ll_strf("%%t%d", t), 'l', "ceql", 2, ll_strf("%s", l), ll_strf("%s", r));
                    } else {
                        ll_assign(ll_strf("%%t%d", t), 'l', "cnel", 2, ll_strf("%s", l), ll_strf("%s", r));
                    }
                    break;
                }
                case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                    if (ltype == TYPE_STRING) {
                        /* Lexicographic string comparison: lower to a
                           strcmp() call (returns <0/0/>0) and compare that
                           against 0, same runtime-helper convention as
                           string `+` (rapidc_strcat) above. Unlike `==`/
                           `!=`, which still compare pointer identity for
                           strings (a pre-existing limitation elsewhere in
                           this switch, not touched here), `<`/`<=`/`>`/`>=`
                           have no sensible pointer-identity reading at
                           all, so they go through content comparison from
                           the start. */
                        int c = new_tmp();
                        { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_strcmp"); ll_call_arg('l', ll_strf("%s", l)); ll_call_arg('l', ll_strf("%s", r)); ll_call_end(); }
                        char cbuf[32];
                        snprintf(cbuf, sizeof(cbuf), "%%t%d", c);
                        switch (e->op) {
                            case OP_LT: ll_assign(ll_strf("%%t%d", t), 'l', "csltl", 2, ll_strf("%s", cbuf), "0"); break;
                            case OP_LE: ll_assign(ll_strf("%%t%d", t), 'l', "cslel", 2, ll_strf("%s", cbuf), "0"); break;
                            case OP_GT: ll_assign(ll_strf("%%t%d", t), 'l', "csgtl", 2, ll_strf("%s", cbuf), "0"); break;
                            case OP_GE: ll_assign(ll_strf("%%t%d", t), 'l', "csgel", 2, ll_strf("%s", cbuf), "0"); break;
                            default: break;
                        }
                    } else {
                        int uc = int_cmp_unsigned(static_type_of(lt, e->lhs), static_type_of(lt, e->rhs));
                        emit_int_cmp(t, e->op == OP_LT, e->op == OP_LE, e->op == OP_GT, uc, l, r);
                    }
                    break;
                }
                case OP_ADD: {
                    if (ltype == TYPE_PTR || rtype == TYPE_PTR) {
                        /* M26: pointer arithmetic — `ptr + int` or `int + ptr`.
                           Scales the integer operand by the pointed-to type's
                           byte size so `p + 1` steps one element, not one byte,
                           matching C's PTRDIFF semantics (previously this was a
                           raw byte add, so `*(p+1)` read garbage). */
                        const char *ptr_val = (ltype == TYPE_PTR) ? l : r;
                        const char *off_val = (ltype == TYPE_PTR) ? r : l;
                        int sz = ptr_pointee_step(lt, (ltype == TYPE_PTR) ? e->lhs : e->rhs);
                        char offbuf[32];
                        if (sz == 1) {
                            snprintf(offbuf, sizeof(offbuf), "%s", off_val);
                        } else {
                            int s = new_tmp();
                            ll_assign(ll_strf("%%t%d", s), 'l', "mul", 2, ll_strf("%s", off_val), ll_strf("%d", sz));
                            snprintf(offbuf, sizeof(offbuf), "%%t%d", s);
                        }
                        ll_assign(ll_strf("%%t%d", t), 'l', "add", 2, ll_strf("%s", ptr_val), ll_strf("%s", offbuf));
                    } else if (ltype == TYPE_STRING) {
                        /* string + string = concatenation */
                        { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_strcat"); ll_call_arg('l', ll_strf("%s", l)); ll_call_arg('l', ll_strf("%s", r)); ll_call_end(); }
                        /* BUG-4 fix: track this heap allocation so the
                           end-of-statement cleanup can free it if it turns
                           out to be an intermediate (consumed by an outer
                           `+` rather than the statement's final value). */
                        strcat_tmp_record(t);
                    } else {
                        /* int+int, int*+int (byte offset), byte+int — all plain add */
                        ll_assign(ll_strf("%%t%d", t), 'l', "add", 2, ll_strf("%s", l), ll_strf("%s", r));
                    }
                    break;
                }
                case OP_SUB: {
                    if (ltype == TYPE_PTR && rtype == TYPE_PTR) {
                        /* M26: T* - T* → element difference (not byte
                           difference), matching C. Both sides share the same
                           pointee type (semantic.c already rejected a mismatch). */
                        int sz = ptr_pointee_step(lt, e->lhs);
                        int d = new_tmp();
                        ll_assign(ll_strf("%%t%d", d), 'l', "sub", 2, ll_strf("%s", l), ll_strf("%s", r));
                        char dbuf[32];
                        snprintf(dbuf, sizeof(dbuf), "%%t%d", d);
                        if (sz == 1) {
                            snprintf(buf, bufsz, "%s", dbuf);
                            return buf;
                        }
                        int qt = new_tmp();
                        ll_assign(ll_strf("%%t%d", qt), 'l', "copy", 1, ll_strf("%d", sz));
                        int q = new_tmp();
                        ll_assign(ll_strf("%%t%d", q), 'l', "div", 2, ll_strf("%s", dbuf), ll_strf("%%t%d", qt));
                        snprintf(buf, bufsz, "%%t%d", q);
                        return buf;
                    }
                    if (ltype == TYPE_PTR && type_is_integer(rtype)) {
                        /* M26: T* - int → T*, scaled by the element size. */
                        int sz = ptr_pointee_step(lt, e->lhs);
                        char offbuf[32];
                        if (sz == 1) {
                            snprintf(offbuf, sizeof(offbuf), "%s", r);
                        } else {
                            int s = new_tmp();
                            ll_assign(ll_strf("%%t%d", s), 'l', "mul", 2, ll_strf("%s", r), ll_strf("%d", sz));
                            snprintf(offbuf, sizeof(offbuf), "%%t%d", s);
                        }
                        ll_assign(ll_strf("%%t%d", t), 'l', "sub", 2, ll_strf("%s", l), ll_strf("%s", offbuf));
                    } else {
                        /* plain integer subtraction */
                        ll_assign(ll_strf("%%t%d", t), 'l', "sub", 2, ll_strf("%s", l), ll_strf("%s", r));
                    }
                    break;
                }
                case OP_MUL: ll_assign(ll_strf("%%t%d", t), 'l', "mul", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                case OP_DIV: case OP_MOD: {
                    rc_i64 dval;
                    int is_mod = (e->op == OP_MOD);
                    int is_uns = type_is_unsigned_int(static_type_of(lt, e));
                    if (!is_uns && fold_const_expr(lt, e->rhs, &dval) &&
                        dval >= 1 && dval <= 4503599627370496LL) {
                        emit_divmod_const(t, is_mod, l, dval);
                    } else {
                        emit_int_divmod(t, is_mod, is_uns, l, r);
                    }
                    break;
                }
                case OP_BAND: ll_assign(ll_strf("%%t%d", t), 'l', "and", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                case OP_BOR: ll_assign(ll_strf("%%t%d", t), 'l', "or", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                case OP_BXOR: ll_assign(ll_strf("%%t%d", t), 'l', "xor", 2, ll_strf("%s", l), ll_strf("%s", r)); break;
                case OP_SHL: emit_int_shift(t, 1, 0, l, r); break;
                case OP_SHR: emit_int_shift(t, 0, type_is_unsigned_int(static_type_of(lt, e->lhs)), l, r); break;
                case OP_POW: { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_ipow"); ll_call_arg('l', ll_strf("%s", l)); ll_call_arg('l', ll_strf("%s", r)); ll_call_end(); } break;
            }
            /* Dar sonuc tipi: kirp (wrap-around), sonra kanonik deger olarak kullan. */
            {
                char tb[32], nb[32];
                snprintf(tb, sizeof(tb), "%%t%d", t);
                char *res = int_norm(static_type_of(lt, e), tb, nb, sizeof(nb));
                snprintf(buf, bufsz, "%s", res);
            }
            return buf;
        }
        case EXPR_ERROR_LIT: { /* M43 */
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, LL_STRF_I64(e->num));
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_TRY: {
            /* M43: cagriyi yap; rapid_err != 0 ise ayni hata ile bu fonksiyondan cik. */
            char abuf[32];
            char *v = gen_expr(lt, e->arg, abuf, sizeof(abuf));
            TypeKind rt = static_type_of(lt, e->arg);
            int res = -1;
            if (v && rt != TYPE_VOID) {
                res = new_tmp();
                ll_assign(ll_strf("%%t%d", res), (char)(type_qbe_class(rt)), "copy", 1, ll_strf("%s", v));
            }
            int f = new_tmp();
            int lfail = new_label(), lok = new_label();
            ll_assign(ll_strf("%%t%d", f), 'l', "loadl", 1, "$rapid_err");
            ll_jnz(ll_strf("%%t%d", f), lfail, lok);
            ll_label(lfail);
            emit_zero_ret();
            ll_label(lok);
            if (res < 0) return NULL;
            snprintf(buf, bufsz, "%%t%d", res);
            return buf;
        }
        case EXPR_CATCH: {
            /* M43: hata varsa hatayi "son hata"ya tasi, temizle ve varsayilani degerlendir. */
            char abuf[32];
            char *v = gen_expr(lt, e->lhs, abuf, sizeof(abuf));
            TypeKind rt = static_type_of(lt, e->lhs);
            char cls = type_qbe_class(rt);
            int res = -1;
            if (v && rt != TYPE_VOID) {
                res = new_tmp();
                ll_assign(ll_strf("%%t%d", res), (char)(cls), "copy", 1, ll_strf("%s", v));
            }
            int f = new_tmp();
            int lerr = new_label(), lend = new_label();
            ll_assign(ll_strf("%%t%d", f), 'l', "loadl", 1, "$rapid_err");
            ll_jnz(ll_strf("%%t%d", f), lerr, lend);
            ll_label(lerr);
            ll_store("storel", ll_strf("%%t%d", f), "$rapid_last");
            ll_store("storel", "0", "$rapid_err");
            int saved_catch_lt = lt->count;
            if (e->name) {
                local_add(lt, e->name, TYPE_INT, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
                ll_assign(ll_strf("%%v_%s", e->name), 'l', "copy", 1, ll_strf("%%t%d", f));
            }
            char dbuf[32];
            char *d = gen_expr(lt, e->rhs, dbuf, sizeof(dbuf));
            if (e->name) lt->count = saved_catch_lt;
            if (res >= 0 && d) ll_assign(ll_strf("%%t%d", res), (char)(cls), "copy", 1, ll_strf("%s", d));
            ll_jmp(lend);
            ll_label(lend);
            if (res < 0) return NULL;
            snprintf(buf, bufsz, "%%t%d", res);
            return buf;
        }
        case EXPR_NOT: {
            /* !b : bool -> bool. QBE has no dedicated logical-not, so this
               lowers to `ceql b, 0` (bools are already a plain 0/1 `l`
               value, same representation the comparison ops above already
               produce). */
            char argbuf[32];
            char *v = gen_expr(lt, e->arg, argbuf, sizeof(argbuf));
            int t = new_tmp();
            ll_assign(ll_strf("%%t%d", t), 'l', "ceql", 2, ll_strf("%s", v), "0");
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
        case EXPR_LOGAND: {
            /* a && b, short-circuit: if a is false, skip evaluating b
               entirely and the result is false. Lowered with explicit
               branches (same @L/jnz/jmp vocabulary STMT_IF/STMT_WHILE
               already use below) rather than an eager `and`, so a's
               side effects run but b's don't when a is already false. */
            char lbuf[32];
            char *l = gen_expr_noreg(lt, e->lhs, lbuf, sizeof(lbuf));
            int result = new_tmp();
            int lrhs = new_label(), lfalse = new_label(), lend = new_label();
            ll_jnz(ll_strf("%s", l), lrhs, lfalse);
            ll_label(lrhs);
            char rbuf[32];
            char *r = gen_expr_noreg(lt, e->rhs, rbuf, sizeof(rbuf));
            ll_assign(ll_strf("%%t%d", result), 'l', "copy", 1, ll_strf("%s", r));
            ll_jmp(lend);
            ll_label(lfalse);
            ll_assign(ll_strf("%%t%d", result), 'l', "copy", 1, "0");
            ll_jmp(lend);
            ll_label(lend);
            snprintf(buf, bufsz, "%%t%d", result);
            return buf;
        }
        case EXPR_LOGOR: {
            /* a || b, short-circuit: if a is true, skip evaluating b
               entirely and the result is true. Mirrors EXPR_LOGAND above
               with the branch sense flipped. */
            char lbuf[32];
            char *l = gen_expr_noreg(lt, e->lhs, lbuf, sizeof(lbuf));
            int result = new_tmp();
            int ltrue = new_label(), lrhs = new_label(), lend = new_label();
            ll_jnz(ll_strf("%s", l), ltrue, lrhs);
            ll_label(lrhs);
            char rbuf[32];
            char *r = gen_expr_noreg(lt, e->rhs, rbuf, sizeof(rbuf));
            ll_assign(ll_strf("%%t%d", result), 'l', "copy", 1, ll_strf("%s", r));
            ll_jmp(lend);
            ll_label(ltrue);
            ll_assign(ll_strf("%%t%d", result), 'l', "copy", 1, "1");
            ll_jmp(lend);
            ll_label(lend);
            snprintf(buf, bufsz, "%%t%d", result);
            return buf;
        }
        case EXPR_CAST: {
            /* Acik donusum. Hedef tamsayi ise: kayan -> tamsayi (sifira dogru
               kesme; uint64 icin isaretsiz donusum) sonra hedef genisliğe kirp.
               Hedef kayan ise: tamsayi -> kayan (uint64 icin isaretsiz) ya da
               float <-> double genislik donusumu. */
            TypeKind to = e->elem_type;
            TypeKind from = static_type_of(lt, e->arg);
            char ab[32];
            char *v = gen_expr(lt, e->arg, ab, sizeof(ab));
            if (type_is_integer(to)) {
                if (type_is_float(from)) {
                    int t = new_tmp();
                    emit_fp_to_int_sat(t, from, to, v);
                    snprintf(ab, sizeof(ab), "%%t%d", t);
                    v = ab;
                }
                char nb[32];
                char *res = int_norm(to, v, nb, sizeof(nb));
                snprintf(buf, bufsz, "%s", res);
                return buf;
            }
            /* hedef kayan */
            if (type_is_float(from)) {
                if (from == to) { snprintf(buf, bufsz, "%s", v); return buf; }
                int t = new_tmp();
                if (to == TYPE_FLOAT) ll_assign(ll_strf("%%t%d", t), 's', "truncd", 1, ll_strf("%s", v));
                else                  ll_assign(ll_strf("%%t%d", t), 'd', "exts", 1, ll_strf("%s", v));
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            {
                int t = new_tmp();
                if (from == TYPE_UINT64) {
                    emit_u64_to_fp(t, to, v);
                } else {
                    ll_assign(ll_strf("%%t%d", t), ((to == TYPE_FLOAT) ? 's' : 'd'), "sltof", 1, ll_strf("%s", v));
                }
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
        }
        case EXPR_NEG: {
            TypeKind nt = static_type_of(lt, e->arg);
            if (type_is_vec(nt)) {
                char nb2[32];
                char *a = gen_expr(lt, e->arg, nb2, sizeof(nb2));
                char ncls = type_qbe_class(nt);
                int t = new_tmp();
                ll_call_begin(ll_strf("%%t%d", t), ncls, ll_strf("$rapidc_simd_%s_neg", type_kind_name(nt)));
                ll_call_arg(ncls, a);
                ll_call_end();
                snprintf(buf, bufsz, "%%t%d", t);
                return buf;
            }
            /* M68: fold negated integer constant (-5, -(2+3) is handled by
               the binop folder first, then this sees the literal). */
            rc_i64 nv;
            if (fold_const_expr(lt, e, &nv)) {
                int ft = new_tmp();
                ll_assign(ll_strf("%%t%d", ft), 'l', "copy", 1, LL_STRF_I64(nv));
                char tb[32], nb[32];
                snprintf(tb, sizeof(tb), "%%t%d", ft);
                char *res = int_norm(static_type_of(lt, e), tb, nb, sizeof(nb));
                snprintf(buf, bufsz, "%s", res);
                return buf;
            }
            /* M29: unary minus. QBE has no dedicated `neg` instruction, so
               this lowers to `sub` from a same-class zero — `0 - x` for
               int, `d_0 - x` / `s_0 - x` for double/float (QBE requires an
               explicit class suffix on a float-typed immediate, same
               convention codegen already uses elsewhere for float
               constants/returns, e.g. the `ret d_0`/`ret s_0` case). */
            char argbuf[32];
            char *v = gen_expr(lt, e->arg, argbuf, sizeof(argbuf));
            TypeKind at = static_type_of(lt, e->arg);
            int t = new_tmp();
            if (at == TYPE_DOUBLE) {
                ll_assign(ll_strf("%%t%d", t), 'd', "sub", 2, "d_0", ll_strf("%s", v));
            } else if (at == TYPE_FLOAT) {
                ll_assign(ll_strf("%%t%d", t), 's', "sub", 2, "s_0", ll_strf("%s", v));
            } else {
                ll_assign(ll_strf("%%t%d", t), 'l', "sub", 2, "0", ll_strf("%s", v));
            }
            snprintf(buf, bufsz, "%%t%d", t);
            return buf;
        }
    }
    return NULL;
}

/* Returns 1 if this statement terminates the block (return), so caller can stop emitting further code. */
static void flush_stmt_tmps(int base) {
    for (int i = g_stmt_tmp_n - 1; i >= base; i--) {
        if (g_stmt_tmp_type[i] == TYPE_STRUCT) {
            StructDef *tsd = g_stmt_tmp_sname[i] ? struct_find(g_stmt_tmp_sname[i]) : NULL;
            if (tsd && struct_has_lists(tsd)) emit_struct_list_frees(tsd, g_stmt_tmp_name[i]);
            { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%s", g_stmt_tmp_name[i])); ll_call_end(); }
        } else if (g_stmt_tmp_type[i] == TYPE_SLICE) {
            { ll_call_begin(NULL, 0, "$rapidc_slice_free"); ll_call_arg('l', ll_strf("%s", g_stmt_tmp_name[i])); ll_call_end(); }
        } else {
            ll_call_begin(NULL, 0, ll_strf("$%s", g_stmt_tmp_type[i] == TYPE_STRING ? "rapidc_free" : list_free_fn(g_stmt_tmp_type[i]))); ll_call_arg('l', ll_strf("%s", g_stmt_tmp_name[i])); ll_call_end();
        }
        free(g_stmt_tmp_name[i]);
        free(g_stmt_tmp_sname[i]);
        g_stmt_tmp_sname[i] = NULL;
    }
    g_stmt_tmp_n = base;
}
static void discard_stmt_tmps(int base) {
    for (int i = g_stmt_tmp_n - 1; i >= base; i--) {
        free(g_stmt_tmp_name[i]);
        free(g_stmt_tmp_sname[i]);
        g_stmt_tmp_sname[i] = NULL;
    }
    g_stmt_tmp_n = base;
}

static int gen_stmt_inner(LocalTable *lt, Stmt *s);
static int gen_stmt(LocalTable *lt, Stmt *s) {
    int base = g_stmt_tmp_n;
    int saved_base = g_stmt_base;
    Expr *saved_top = g_stmt_top;
    g_stmt_base = base;
    g_stmt_top = (s && (s->kind == STMT_VAR_DECL || s->kind == STMT_CONST_DECL ||
                        s->kind == STMT_ASSIGN || s->kind == STMT_RETURN || s->kind == STMT_EXPR))
                     ? s->expr : NULL;
    int r = gen_stmt_inner(lt, s);
    if (!r) flush_stmt_tmps(base);
    else discard_stmt_tmps(base); /* ulasilmayan kod: tanitim yok, yalniz derleyici belleği */
    g_stmt_base = saved_base;
    g_stmt_top = saved_top;
    return r;
}

/* Ust duzey degiskene atama: deger hesaplanir, sonra .data'daki yere
   yazilir. Float/double genislik donusumu yerel atamayla ayni kurali izler. */
static int gen_global_assign(LocalTable *lt, Stmt *s) {
    Stmt *gdecl = glob_find(s->name);
    TypeKind vt = gdecl->type;
    if (vt == TYPE_STRUCT) {
        /* Ust duzey struct: yerel struct atamasi ile ayni kopya kurali, hedef
           olarak globalin taban adresi (%gs_ad). */
        StructDef *sd = struct_find(gdecl->struct_name);
        char dst[32];
        snprintf(dst, sizeof(dst), "%%gs_%s", s->name);
        if (s->expr->kind == EXPR_STRUCT_LITERAL) {
            gen_struct_literal_into(lt, s->expr, sd, dst);
            return 0;
        }
        char vb[32];
        char *val = gen_expr(lt, s->expr, vb, sizeof(vb));
        emit_struct_copy_into(sd, dst, val);
        if (s->expr->kind == EXPR_CALL) { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
        return 0;
    }
    if (is_list_type(vt)) {
        /* Ust duzey liste: yeni deger (kopya ya da taze cagri sonucu) hazirlanir,
           eski liste serbest birakilir, sonra globalin yeri guncellenir. */
        int isb = (vt == TYPE_BYTE_LIST || vt == TYPE_BOOL_LIST);
        char vb[32];
        char *nv;
        if (s->expr->kind == EXPR_ARRAY_LITERAL) {
            /* Bos liste ([]) ya da (int icin) sabit eleman dizisi */
            int n = s->expr->elem_count;
            int c = new_tmp();
            if (vt == TYPE_STRING_LIST) {
                const char *litarg = "0";
                if (n > 0) litarg = gen_expr(lt, s->expr, vb, sizeof(vb));
                { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_slist_new"); ll_call_arg('l', ll_strf("%s", litarg)); ll_call_arg('l', ll_strf("%d", n)); ll_call_end(); }
            } else if (vt == TYPE_STRUCT_LIST) {
                const char *litarg = "0";
                if (n > 0) litarg = gen_expr(lt, s->expr, vb, sizeof(vb));
                StructDef *sgd2 = gdecl->elem_struct_name ? struct_find(gdecl->elem_struct_name) : NULL;
                { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_glist_new"); ll_call_arg('l', ll_strf("%s", litarg)); ll_call_arg('l', ll_strf("%d", n)); ll_call_arg('l', ll_strf("%d", sgd2 && sgd2->size > 0 ? sgd2->size : 8)); ll_call_end(); }
            } else if (isb || n == 0) {
                { ll_call_begin(ll_strf("%%t%d", c), 'l', ll_strf("$rapidc_%s", isb ? "blist_new" : "list_new")); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_end(); }
            } else {
                char *lit = gen_expr(lt, s->expr, vb, sizeof(vb));
                { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_list_new"); ll_call_arg('l', ll_strf("%s", lit)); ll_call_arg('l', ll_strf("%d", n)); ll_call_end(); }
            }
            snprintf(vb, sizeof(vb), "%%t%d", c);
            nv = vb;
        } else {
            char *val = gen_expr(lt, s->expr, vb, sizeof(vb));
            if (s->expr->kind == EXPR_CALL) {
                nv = val; /* taze sonuc: dogrudan sahiplenilir */
            } else if (vt == TYPE_STRUCT_LIST) {
                StructDef *sgd2 = gdecl->elem_struct_name ? struct_find(gdecl->elem_struct_name) : NULL;
                int c = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_glist_copy"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", sgd2 && sgd2->size > 0 ? sgd2->size : 8)); ll_call_end(); }
                snprintf(vb, sizeof(vb), "%%t%d", c);
                nv = vb;
            } else {
                int c = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", c), 'l', ll_strf("$%s", list_copy_fn(vt))); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
                snprintf(vb, sizeof(vb), "%%t%d", c);
                nv = vb;
            }
        }
        int old = new_tmp();
        ll_assign(ll_strf("%%t%d", old), 'l', "loadl", 1, ll_strf("$g_%s", s->name));
        { ll_call_begin(NULL, 0, ll_strf("$%s", list_free_fn(vt))); ll_call_arg('l', ll_strf("%%t%d", old)); ll_call_end(); }
        ll_store("storel", ll_strf("%s", nv), ll_strf("$g_%s", s->name));
        return 0;
    }
    if (vt == TYPE_SLICE) {
        /* Global struct dilimi: atama kendi basligini/verisini sahiplenir.
           Yerel/global dilim ya da gorunum atanirsa derin kopya alinir;
           boylece kaynak kapsamdan cikinca global sarkan isaretci tutmaz. */
        if (s->expr->kind == EXPR_IDENT && strcmp(s->expr->name, s->name) == 0) return 0;
        char vb[32];
        char *nv = gen_expr(lt, s->expr, vb, sizeof(vb));
        if (!(s->expr->kind == EXPR_CALL ||
              (s->expr->kind == EXPR_ARRAY_LITERAL && s->expr->slice_literal))) {
            StructDef *sd = gdecl->elem_struct_name ? struct_find(gdecl->elem_struct_name) : NULL;
            int esz = (sd && sd->size > 0) ? sd->size : type_size(gdecl->elem_type);
            int c = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_slice_copy_stride"); ll_call_arg('l', ll_strf("%s", nv)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_end(); }
            snprintf(vb, sizeof(vb), "%%t%d", c);
            nv = vb;
        }
        int old = new_tmp();
        ll_assign(ll_strf("%%t%d", old), 'l', "loadl", 1, ll_strf("$g_%s", s->name));
        { ll_call_begin(NULL, 0, "$rapidc_slice_free"); ll_call_arg('l', ll_strf("%%t%d", old)); ll_call_end(); }
        ll_store("storel", ll_strf("%s", nv), ll_strf("$g_%s", s->name));
        return 0;
    }
    if (vt == TYPE_STRING) {
        /* Global string: globalin sahip oldugu eski deger serbest birakilir,
           yeni deger (gerekiyorsa kopya) yazilir. Yerel string ile ayni kural. */
        Expr *sv_top = g_stmt_top;
        g_stmt_top = s->expr;
        char svb[32], sob[32];
        char *snv = gen_expr(lt, s->expr, svb, sizeof(svb));
        g_stmt_top = sv_top;
        snv = str_own(s->expr, snv, sob, sizeof(sob));
        int old = new_tmp();
        ll_assign(ll_strf("%%t%d", old), 'l', "loadl", 1, ll_strf("$g_%s", s->name));
        { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%%t%d", old)); ll_call_end(); }
        ll_store("storel", ll_strf("%s", snv), ll_strf("$g_%s", s->name));
        return 0;
    }
    char valbuf[32];
    char *val = gen_expr(lt, s->expr, valbuf, sizeof(valbuf));
    if (vt == TYPE_FLOAT || vt == TYPE_DOUBLE) {
        TypeKind rhs_t = static_type_of(lt, s->expr);
        if (vt == TYPE_DOUBLE && rhs_t == TYPE_FLOAT) {
            int w = new_tmp();
            ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
            snprintf(valbuf, sizeof(valbuf), "%%t%d", w); val = valbuf;
        } else if (vt == TYPE_FLOAT && rhs_t == TYPE_DOUBLE) {
            int w = new_tmp();
            ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
            snprintf(valbuf, sizeof(valbuf), "%%t%d", w); val = valbuf;
        }
        ll_store(ll_strf("%s", (vt == TYPE_FLOAT) ? "stores" : "stored"), ll_strf("%s", val), ll_strf("$g_%s", s->name));
    } else {
        char gnb[32];
        val = int_norm(vt, val, gnb, sizeof(gnb));   /* dar tip: kirp */
        ll_store("storel", ll_strf("%s", val), ll_strf("$g_%s", s->name));
    }
    return 0;
}

static int gen_global_incdec(Stmt *s, int delta) {
    TypeKind gt = glob_find(s->name)->type;
    if (type_is_float(gt)) {
        char cls = type_qbe_class(gt);
        const char *one = (cls == 's') ? "s_1.0" : "d_1.0";
        int t = new_tmp(), t2 = new_tmp();
        ll_assign(ll_strf("%%t%d", t), (char)(cls), ll_strf("%s", mem_load_op(gt)), 1, ll_strf("$g_%s", s->name));
        ll_assign(ll_strf("%%t%d", t2), (char)(cls), ll_strf("%s", delta > 0 ? "add" : "sub"), 2, ll_strf("%%t%d", t), ll_strf("%s", one));
        ll_store(ll_strf("%s", mem_store_op(gt)), ll_strf("%%t%d", t2), ll_strf("$g_%s", s->name));
        return 0;
    }
    int t = new_tmp(), t2 = new_tmp();
    ll_assign(ll_strf("%%t%d", t), 'l', "loadl", 1, ll_strf("$g_%s", s->name));
    ll_assign(ll_strf("%%t%d", t2), 'l', "add", 2, ll_strf("%%t%d", t), ll_strf("%d", delta));
    char tb[32], nb[32];
    snprintf(tb, sizeof(tb), "%%t%d", t2);
    char *nv = int_norm(gt, tb, nb, sizeof(nb));
    ll_store("storel", ll_strf("%s", nv), ll_strf("$g_%s", s->name));
    return 0;
}

/* ---- M73: sıcak döngü optimizasyonu — sınır denetimi eleme ----
   `while (i < n) { ... a[i] ... i++ }` kalıbında döngü girişinde bir kez
   `i >= 0 && n <= len(a) && hdr != 0` koruması yapılır. Koruma geçerse gövde
   sınır denetimi olmadan (hızlı sürüm), geçmezse eski denetimli sürüm
   çalışır. QBE arka ucunda da aynı dönüşüm vardır. */
#define LP_MAX 4
static int is_list_like_t(TypeKind t) {
    return t == TYPE_INT_LIST || t == TYPE_INT32_LIST || t == TYPE_INT64_LIST ||
           t == TYPE_UINT8_LIST || t == TYPE_BYTE_LIST || t == TYPE_BOOL_LIST;
}
typedef struct {
    int active;
    const char *idx_name;
    int n;
    const char *names[LP_MAX];
} LoopProven;
static LoopProven g_loop_proven = {0};
static int loop_proven_access(LocalTable *lt, Expr *arr_expr, Expr *idx_expr) {
    (void)lt;
    if (!g_loop_proven.active || !arr_expr || !idx_expr) return 0;
    if (arr_expr->kind != EXPR_IDENT || idx_expr->kind != EXPR_IDENT) return 0;
    if (!arr_expr->name || !idx_expr->name) return 0;
    if (strcmp(idx_expr->name, g_loop_proven.idx_name) != 0) return 0;
    for (int i = 0; i < g_loop_proven.n; i++)
        if (strcmp(arr_expr->name, g_loop_proven.names[i]) == 0) return 1;
    return 0;
}
typedef struct {
    LocalTable *lt;
    const char *idx;
    const char *bound;
    const char *names[LP_MAX];
    int n;
    int bad;
    Stmt *allow_last;
} LpScan;
static void lp_scan_expr(LpScan *sc, Expr *e) {
    if (!e || sc->bad) return;
    switch (e->kind) {
    case EXPR_ADDR_OF:
        if (e->arg && e->arg->kind == EXPR_IDENT && e->arg->name) {
            if (strcmp(e->arg->name, sc->idx) == 0) sc->bad = 1;
            if (sc->bound && strcmp(e->arg->name, sc->bound) == 0) sc->bad = 1;
        }
        lp_scan_expr(sc, e->arg);
        break;
    case EXPR_CALL:
        for (ExprList *a = e->args; a; a = a->next) {
            if (a->expr && a->expr->kind == EXPR_IDENT && a->expr->name) {
                for (int i = 0; i < sc->n; i++)
                    if (strcmp(a->expr->name, sc->names[i]) == 0) sc->bad = 1;
                if (strcmp(a->expr->name, sc->idx) == 0) sc->bad = 1;
            }
            lp_scan_expr(sc, a->expr);
        }
        break;
    case EXPR_CALL_INDIRECT:
    case EXPR_THREAD_SPAWN:
        lp_scan_expr(sc, e->lhs);
        for (ExprList *a = e->args; a; a = a->next) lp_scan_expr(sc, a->expr);
        break;
    case EXPR_INDEX:
        lp_scan_expr(sc, e->lhs);
        lp_scan_expr(sc, e->rhs);
        break;
    default:
        lp_scan_expr(sc, e->lhs); lp_scan_expr(sc, e->rhs); lp_scan_expr(sc, e->arg);
        for (ExprList *a = e->args; a; a = a->next) lp_scan_expr(sc, a->expr);
        for (ExprList *a = e->elements; a; a = a->next) lp_scan_expr(sc, a->expr);
        for (StructLiteralField *f = e->struct_fields; f; f = f->next) lp_scan_expr(sc, f->value);
        break;
    }
}
static void lp_scan_stmt_list(LpScan *sc, Stmt *body);
static void lp_scan_stmt(LpScan *sc, Stmt *s) {
    if (!s || sc->bad) return;
    if (s == sc->allow_last) return;
    switch (s->kind) {
    case STMT_VAR_DECL:
    case STMT_CONST_DECL:
        if (s->name) {
            if (strcmp(s->name, sc->idx) == 0) sc->bad = 1;
            if (sc->bound && strcmp(s->name, sc->bound) == 0) sc->bad = 1;
            for (int i = 0; i < sc->n; i++)
                if (strcmp(s->name, sc->names[i]) == 0) sc->bad = 1;
        }
        lp_scan_expr(sc, s->expr);
        break;
    case STMT_FOR_IN:
        if (s->name && strcmp(s->name, sc->idx) == 0) sc->bad = 1;
        lp_scan_expr(sc, s->expr);
        lp_scan_stmt_list(sc, s->body);
        break;
    case STMT_ASSIGN:
        if (s->name) {
            if (strcmp(s->name, sc->idx) == 0) sc->bad = 1;
            if (sc->bound && strcmp(s->name, sc->bound) == 0) sc->bad = 1;
            for (int i = 0; i < sc->n; i++)
                if (strcmp(s->name, sc->names[i]) == 0) sc->bad = 1;
        }
        lp_scan_expr(sc, s->expr);
        break;
    case STMT_INC:
    case STMT_DEC:
        if (s->name) {
            if (strcmp(s->name, sc->idx) == 0) sc->bad = 1;
            if (sc->bound && strcmp(s->name, sc->bound) == 0) sc->bad = 1;
            for (int i = 0; i < sc->n; i++)
                if (strcmp(s->name, sc->names[i]) == 0) sc->bad = 1;
        }
        break;
    case STMT_INDEX_ASSIGN:
        lp_scan_expr(sc, s->target); lp_scan_expr(sc, s->index); lp_scan_expr(sc, s->value);
        break;
    case STMT_FIELD_ASSIGN:
        lp_scan_expr(sc, s->target); lp_scan_expr(sc, s->value);
        break;
    case STMT_IF:
        lp_scan_expr(sc, s->expr);
        lp_scan_stmt_list(sc, s->then_body);
        lp_scan_stmt_list(sc, s->else_body);
        break;
    case STMT_WHILE:
    case STMT_DO_WHILE:
        lp_scan_expr(sc, s->expr);
        lp_scan_stmt_list(sc, s->body);
        break;
    case STMT_FOR:
        lp_scan_stmt_list(sc, s->init);
        lp_scan_expr(sc, s->expr);
        lp_scan_stmt_list(sc, s->post);
        lp_scan_stmt_list(sc, s->body);
        break;
    case STMT_SWITCH:
        lp_scan_expr(sc, s->expr);
        for (CaseClause *c = s->cases; c; c = c->next) {
            lp_scan_expr(sc, c->value);
            lp_scan_stmt_list(sc, c->body);
        }
        break;
    case STMT_DEFER:
        lp_scan_stmt_list(sc, s->body);
        break;
    default:
        lp_scan_expr(sc, s->expr); lp_scan_expr(sc, s->target);
        lp_scan_expr(sc, s->index); lp_scan_expr(sc, s->value);
        break;
    }
}
static void lp_scan_stmt_list(LpScan *sc, Stmt *body) {
    for (Stmt *s = body; s && !sc->bad; s = s->next) lp_scan_stmt(sc, s);
}
static void lp_collect_expr(LocalTable *lt, Expr *e, const char *idx, LpScan *sc) {
    if (!e || sc->bad) return;
    if (e->kind == EXPR_INDEX && e->lhs && e->lhs->kind == EXPR_IDENT &&
        e->rhs && e->rhs->kind == EXPR_IDENT && e->rhs->name &&
        strcmp(e->rhs->name, idx) == 0 && e->lhs->name) {
        int li = local_find(lt, e->lhs->name);
        if (li >= 0 && (lt->types[li] == TYPE_SLICE || is_list_like_t(lt->types[li]))) {
            int found = 0;
            for (int i = 0; i < sc->n; i++)
                if (strcmp(sc->names[i], e->lhs->name) == 0) found = 1;
            if (!found) {
                if (sc->n >= LP_MAX) sc->bad = 1;
                else sc->names[sc->n++] = e->lhs->name;
            }
        }
    }
    lp_collect_expr(lt, e->lhs, idx, sc); lp_collect_expr(lt, e->rhs, idx, sc);
    lp_collect_expr(lt, e->arg, idx, sc);
    for (ExprList *a = e->args; a; a = a->next) lp_collect_expr(lt, a->expr, idx, sc);
    for (ExprList *a = e->elements; a; a = a->next) lp_collect_expr(lt, a->expr, idx, sc);
    for (StructLiteralField *f = e->struct_fields; f; f = f->next) lp_collect_expr(lt, f->value, idx, sc);
}
static void lp_collect_stmt(LocalTable *lt, Stmt *s, const char *idx, LpScan *sc) {
    for (; s && !sc->bad; s = s->next) {
        lp_collect_expr(lt, s->expr, idx, sc);
        lp_collect_expr(lt, s->target, idx, sc);
        lp_collect_expr(lt, s->index, idx, sc);
        lp_collect_expr(lt, s->value, idx, sc);
        lp_collect_stmt(lt, s->then_body, idx, sc);
        lp_collect_stmt(lt, s->else_body, idx, sc);
        lp_collect_stmt(lt, s->body, idx, sc);
        lp_collect_stmt(lt, s->init, idx, sc);
        lp_collect_stmt(lt, s->post, idx, sc);
        for (CaseClause *c = s->cases; c && !sc->bad; c = c->next) {
            lp_collect_expr(lt, c->value, idx, sc);
            lp_collect_stmt(lt, c->body, idx, sc);
        }
    }
}
typedef struct {
    const char *idx_name;
    Expr *idx_expr;
    Expr *bound_expr;
    int n;
    const char *names[LP_MAX];
} LoopPlan;
static int lp_is_inc_of(Stmt *st, const char *idx) {
    if (!st) return 0;
    if (st->kind == STMT_INC && st->name && strcmp(st->name, idx) == 0) return 1;
    if (st->kind == STMT_ASSIGN && st->name && strcmp(st->name, idx) == 0 && st->expr &&
        st->expr->kind == EXPR_BINOP && st->expr->op == OP_ADD &&
        st->expr->lhs && st->expr->lhs->kind == EXPR_IDENT && st->expr->lhs->name &&
        strcmp(st->expr->lhs->name, idx) == 0 && st->expr->rhs &&
        st->expr->rhs->kind == EXPR_INT_LITERAL && st->expr->rhs->num == 1) return 1;
    return 0;
}
static int lp_plan_build(LocalTable *lt, Stmt *s, LoopPlan *pl) {
    memset(pl, 0, sizeof(*pl));
    if (!s || s->kind != STMT_WHILE || !s->expr || !s->body) return 0;
    Expr *c = s->expr;
    if (c->kind != EXPR_BINOP || c->op != OP_LT) return 0;
    if (!c->lhs || !c->rhs || c->lhs->kind != EXPR_IDENT || !c->lhs->name) return 0;
    int ii = local_find(lt, c->lhs->name);
    if (ii < 0 || lt->types[ii] != TYPE_INT || lt->addr_taken[ii]) return 0;
    if (c->rhs->kind == EXPR_IDENT) {
        int bi = local_find(lt, c->rhs->name);
        if (bi < 0 || bi == ii || lt->types[bi] != TYPE_INT || lt->addr_taken[bi]) return 0;
    } else if (c->rhs->kind != EXPR_INT_LITERAL) {
        return 0;
    }
    Stmt *last = s->body;
    while (last && last->next) last = last->next;
    if (!lp_is_inc_of(last, c->lhs->name)) return 0;
    LpScan sc; memset(&sc, 0, sizeof(sc));
    sc.lt = lt; sc.idx = c->lhs->name;
    sc.bound = (c->rhs->kind == EXPR_IDENT) ? c->rhs->name : NULL;
    sc.allow_last = last;
    lp_collect_stmt(lt, s->body, c->lhs->name, &sc);
    if (sc.bad || sc.n == 0) return 0;
    lp_scan_stmt_list(&sc, s->body);
    if (sc.bad) return 0;
    for (int i = 0; i < sc.n; i++) {
        int ci = local_find(lt, sc.names[i]);
        if (ci < 0 || lt->addr_taken[ci]) return 0;
        if (!(lt->types[ci] == TYPE_SLICE || is_list_like_t(lt->types[ci]))) return 0;
        pl->names[i] = sc.names[i];
    }
    pl->n = sc.n;
    pl->idx_name = c->lhs->name;
    pl->idx_expr = c->lhs;
    pl->bound_expr = c->rhs;
    return 1;
}
static int lp_cond_pure(Expr *e) {
    if (!e) return 0;
    switch (e->kind) {
    case EXPR_IDENT:
    case EXPR_INT_LITERAL:
    case EXPR_BOOL_LITERAL:
        return 1;
    case EXPR_BINOP:
        return lp_cond_pure(e->lhs) && lp_cond_pure(e->rhs);
    case EXPR_NEG:
    case EXPR_NOT:
    case EXPR_CAST:
        return lp_cond_pure(e->arg);
    default:
        return 0;
    }
}
static int gen_while_plain(LocalTable *lt, Stmt *s) {
    int lcond = new_label();
    int lbody = new_label();
    int lcont = new_label();
    int lend = new_label();
    int rotated = lp_cond_pure(s->expr);
    ll_jmp(lcond);
    ll_label(lcond);
    char condbuf[32];
    char *cond = gen_expr_noreg(lt, s->expr, condbuf, sizeof(condbuf));
    strcat_tmp_free_all_except(cond);
    ll_jnz(ll_strf("%s", cond), lbody, lend);
    ll_label(lbody);
    int ok_while = loop_depth_push_ok();
    if (ok_while) {
        loop_continue_label[loop_depth] = rotated ? lcont : lcond;
        loop_break_label[loop_depth] = lend;
        loop_block_depth[loop_depth] = g_block_depth;
        loop_is_for_in[loop_depth] = 0;
        loop_depth++;
    }
    int term = gen_block(lt, s->body);
    if (ok_while) loop_depth--;
    if (rotated) {
        if (!term) ll_jmp(lcont);
        ll_label(lcont);
        cond = gen_expr_noreg(lt, s->expr, condbuf, sizeof(condbuf));
        strcat_tmp_free_all_except(cond);
        ll_jnz(ll_strf("%s", cond), lbody, lend);
    } else {
        if (!term) ll_jmp(lcond);
    }
    ll_label(lend);
    return 0;
}

/* M73: ic bloklarda bildirilen yerelleri de on geciste LocalTable'a ekle
   (QBE arka ucundaki collect_locals_stmt ile ayni). Dongu optimizasyonu
   analizi ve tipli ic degiskenler bu tabloya guvenir. */
static void collect_local_decl(LocalTable *lt, Stmt *s) {
    if (!s) return;
    if (s->kind == STMT_VAR_DECL || s->kind == STMT_CONST_DECL) {
        if (local_find(lt, s->name) != -1) return;
        int len = 0;
        local_add(lt, s->name, s->type, len, s->elem_type,
                  s->elem_elem_type, s->elem_elem_elem_type);
        if (lt->count > 0) lt->elem_struct_names[lt->count - 1] = s->elem_struct_name;
    }
}
static void collect_locals_stmt(LocalTable *lt, Stmt *s) {
    for (; s; s = s->next) {
        collect_local_decl(lt, s);
        switch (s->kind) {
        case STMT_IF:
            collect_locals_stmt(lt, s->then_body);
            collect_locals_stmt(lt, s->else_body);
            break;
        case STMT_WHILE:
        case STMT_DO_WHILE:
        case STMT_FOR_IN:
            collect_locals_stmt(lt, s->body);
            break;
        case STMT_FOR:
            collect_locals_stmt(lt, s->init);
            collect_locals_stmt(lt, s->body);
            collect_locals_stmt(lt, s->post);
            break;
        case STMT_SWITCH:
            for (CaseClause *c = s->cases; c; c = c->next)
                collect_locals_stmt(lt, c->body);
            break;
        case STMT_MATCH:
            for (MatchArm *a = s->arms; a; a = a->next)
                collect_locals_stmt(lt, a->body);
            break;
        case STMT_DEFER:
            collect_locals_stmt(lt, s->body);
            break;
        default:
            break;
        }
    }
}

static int gen_stmt_inner(LocalTable *lt, Stmt *s) {
    /* String-concat leak fix: each statement starts with a clean slate of
       tracked strcat temps. gen_stmt is never re-entered mid-statement (the
       recursive calls it makes are for nested statements, e.g. an if-body,
       which get their own top-level gen_stmt call and their own reset), so
       resetting here cannot lose temps that belong to an enclosing
       statement still in progress. */
    strcat_tmp_reset();
    switch (s->kind) {
        case STMT_VAR_DECL:
        case STMT_CONST_DECL: {
            if (s->type == TYPE_STRUCT && s->struct_name) var_struct_map_set(s->name, s->struct_name);
            if (s->type == TYPE_PTR && s->elem_type == TYPE_STRUCT && s->elem_struct_name) var_struct_map_set(s->name, s->elem_struct_name);
            if (s->type == TYPE_SLICE && s->elem_type == TYPE_STRUCT && s->elem_struct_name) var_struct_map_set(s->name, s->elem_struct_name);
            if (s->type == TYPE_STRUCT_LIST && s->elem_struct_name) var_struct_map_set(s->name, s->elem_struct_name);
            /* A1: ic blok bildirimleri on geciste yerel tabloya eklenmez; liste
               bildirimi buraya ulastiginda kaydedilir ki sahiplik takip edilebilsin. */
            if ((is_list_type(s->type) || s->type == TYPE_STRING || s->type == TYPE_SLICE ||
                 (s->type == TYPE_PTR && auto_ptr_find(s->name))) && s->name &&
                local_find(lt, s->name) < 0 && lt->count < MAX_LOCALS) {
                local_add(lt, s->name, s->type, 0, s->elem_type, s->elem_elem_type, s->elem_elem_elem_type);
                if (s->type == TYPE_STRUCT_LIST && s->elem_struct_name) {
                    int li = local_find(lt, s->name);
                    if (li != -1) lt->elem_struct_names[li] = s->elem_struct_name;
                }
            }
            /* M8: struct-typed variables live on the stack; %v_<name> holds
               the base pointer (their "value"), fields are zero-initialized
               and then filled from the struct literal if one is given. */
            if (s->type == TYPE_STRUCT) {
                /* BUG-3 fix: reuse the slot hoist_struct_locals already
                   alloc8'd once in the prologue for this exact declaration
                   site, instead of alloc8'ing a brand-new block every time
                   this statement is reached (which is what made loops over
                   a struct var-decl grow the stack without bound). */
                int hoisted = hoisted_struct_find(s);
                char basebuf[32];
                if (hoisted >= 0) {
                    snprintf(basebuf, sizeof(basebuf), "%%t%d", hoisted);
                } else {
                    /* Fallback (shouldn't happen: hoist_struct_locals walks
                       every var-decl in the function) — allocate normally. */
                    StructDef *sd0 = s->struct_name ? struct_find(s->struct_name) : struct_of_var(s->name);
                    int base0 = new_tmp();
                    ll_assign(ll_strf("%%t%d", base0), 'l', "alloc8", 1, ll_strf("%d", sd0 && sd0->size > 0 ? sd0->size : 8));
                    snprintf(basebuf, sizeof(basebuf), "%%t%d", base0);
                }
                if (s->expr && s->expr->kind == EXPR_STRUCT_LITERAL) {
                    /* BUG-3 fix (cont.): when the initializer is a struct
                       literal directly (the common `var p: T = T{...};`
                       loop-body pattern from the bug report), generate its
                       fields straight into our hoisted slot instead of
                       going through gen_expr's own alloc8'd temp block —
                       that intermediate block would itself be a fresh,
                       never-freed allocation on every iteration even
                       though we then copy out of it into basebuf. */
                    StructDef *sd = s->struct_name ? struct_find(s->struct_name)
                                   : (s->expr->name ? struct_find(s->expr->name) : struct_of_var(s->name));
                    gen_struct_literal_into(lt, s->expr, sd, basebuf);
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", basebuf));
                    struct_decl_ownership(lt, s, basebuf);
                } else if (s->expr) {
                    char argbuf[32];
                    char *val = gen_expr(lt, s->expr, argbuf, sizeof(argbuf));
                    /* BUG-01 fix: `val` is a base pointer (either another
                       struct variable's, a struct-literal's fresh block, or
                       — since the EXPR_FIELD fix above — the address of a
                       nested struct field inside its parent). Assigning it
                       straight to %v_<name> would alias that storage rather
                       than giving this new variable independent value
                       semantics, so deep-copy into our (now reused) slot. */
                    StructDef *sd = s->struct_name ? struct_find(s->struct_name) : struct_of_var(s->name);
                    if (!sd && s->expr->kind == EXPR_IDENT) sd = struct_of_var(s->expr->name);
                    emit_struct_copy_into(sd, basebuf, val);
                    if (s->expr->kind == EXPR_CALL)  /* A4: cagri kabugu artik gereksiz */
                        { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", basebuf));
                    struct_decl_ownership(lt, s, basebuf);
                } else {
                    StructDef *sd = s->struct_name ? struct_find(s->struct_name) : struct_of_var(s->name);
                    emit_struct_zero(sd, basebuf);
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", basebuf));
                    struct_decl_ownership(lt, s, basebuf);
                }
                return 0;
            }
            char argbuf[32];
            char *val = s->expr
                ? gen_expr(lt, s->expr, argbuf, sizeof(argbuf))
                : NULL; /* unreachable for non-structs (semantic rejects) */
            if (type_is_vec(s->type)) {
                ll_assign(ll_strf("%%v_%s", s->name), type_qbe_class(s->type), "copy", 1, ll_strf("%s", val));
                return 0;
            }
            if (!val) {
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, "0");
                return 0;
            }
            /* M25: float/double declarations. semantic.c allows a float
               initializer for a double variable and vice versa (implicit
               widen/narrow, mirroring the int family) — but QBE itself has
               no implicit conversion between its `s` and `d` classes, so a
               width mismatch between the declared type and the initializer
               expression's actual type needs an explicit exts/truncd here. */
            if (s->type == TYPE_FLOAT || s->type == TYPE_DOUBLE) {
                TypeKind init_t = static_type_of(lt, s->expr);
                if (s->type == TYPE_DOUBLE && init_t == TYPE_FLOAT) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
                    snprintf(argbuf, sizeof(argbuf), "%%t%d", w);
                    val = argbuf;
                } else if (s->type == TYPE_FLOAT && init_t == TYPE_DOUBLE) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
                    snprintf(argbuf, sizeof(argbuf), "%%t%d", w);
                    val = argbuf;
                }
                char cls = type_qbe_class(s->type);
                int idxf = local_find(lt, s->name);
                if (idxf != -1 && lt->addr_taken[idxf]) {
                    int addr = new_tmp();
                    ll_assign(ll_strf("%%t%d", addr), 'l', "alloc8", 1, "8");
                    ll_store(ll_strf("%s", (s->type == TYPE_FLOAT) ? "stores" : "stored"), ll_strf("%s", val), ll_strf("%%t%d", addr));
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", addr));
                } else {
                    ll_assign(ll_strf("%%v_%s", s->name), (char)(cls), "copy", 1, ll_strf("%s", val));
                }
                return 0;
            }
            /* M9: `list<int> xs = [1, 2, 3];` — the initializer codegen'd as
               a fixed array-literal stack block (see EXPR_ARRAY_LITERAL);
               wrap it into a heap-backed, growable list header before it
               becomes the variable's value. `list<int> xs = ys;` /
               `= listCopy(ys);` already produce a list header, so only the
               array-literal case needs this extra step. */
            if ((s->type == TYPE_INT_LIST || s->type == TYPE_INT32_LIST || s->type == TYPE_INT64_LIST || s->type == TYPE_UINT8_LIST) && s->expr->kind == EXPR_ARRAY_LITERAL) {
                int n = s->expr->elem_count;
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_list_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", n)); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", hdr));
                mark_owned(lt, s->name);
                return 0;
            }
            /* M20: `list<byte> bs = [];` — semantic.c only allows this with
               an empty literal (no byte-array-literal syntax exists yet),
               so this always builds a fresh empty byte list. */
            if (s->type == TYPE_BYTE_LIST && s->expr->kind == EXPR_ARRAY_LITERAL) {
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_blist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', "0"); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", hdr));
                mark_owned(lt, s->name);
                return 0;
            }
            if (s->type == TYPE_BOOL_LIST && s->expr->kind == EXPR_ARRAY_LITERAL) {
                int n = s->expr->elem_count;
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_blist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", n)); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", hdr));
                mark_owned(lt, s->name);
                return 0;
            }
            if ((s->type == TYPE_FLOAT_LIST || s->type == TYPE_DOUBLE_LIST) && s->expr->kind == EXPR_ARRAY_LITERAL) {
                int n = s->expr->elem_count;
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_list_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", n)); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", hdr));
                mark_owned(lt, s->name);
                return 0;
            }
            if (s->type == TYPE_STRING_LIST && s->expr->kind == EXPR_ARRAY_LITERAL) {
                int n = s->expr->elem_count;
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_slist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", n)); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", hdr));
                mark_owned(lt, s->name);
                return 0;
            }
            if (s->type == TYPE_STRUCT_LIST && s->expr->kind == EXPR_ARRAY_LITERAL) {
                int n = s->expr->elem_count;
                StructDef *sgd = s->elem_struct_name ? struct_find(s->elem_struct_name) : NULL;
                int hdr = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_glist_new"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", n)); ll_call_arg('l', ll_strf("%d", sgd && sgd->size > 0 ? sgd->size : 8)); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", hdr));
                mark_owned(lt, s->name);
                return 0;
            }
            /* A5: dilim degeri sahiplenilir (literal/cagri taze, yerel
               ident icin D1 tasima / D2 gorunum / D3 kopya). */
            if (s->type == TYPE_SLICE && s->expr) {
                char slb[32];
                if (!s->expr->slice_conv)
                    val = slice_take(lt, s->expr, val, slb, sizeof(slb), s->name, g_block_depth);
                else
                    g_take_kind = 0;
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", val));
                if (g_take_kind != 3) mark_owned(lt, s->name);
                return 0;
            }
            /* A1: liste degeri yeni bir sahibe geciyor (bildirim). */
            char lobuf[32], sob[32];
            if (is_list_type(s->type) && s->expr) {
                val = list_take(lt, s->expr, s->type, val, lobuf, sizeof(lobuf), s->name, g_block_depth);
            }
            /* A4: string degeri sahiplenilir (taze ya da heap kopyasi).
               M73: salt-okunur string literal bildirimi kopyalanmaz. */
            int str_static_lit = 0;
            if (s->type == TYPE_STRING && s->expr) {
                if (s->expr->kind == EXPR_STRING_LITERAL && g_fn_body && s->name &&
                    sro_stmt_skip(g_fn_body, s->name, s))
                    str_static_lit = 1;
                else
                    val = str_own(s->expr, val, sob, sizeof(sob));
            }
            char nvb[32];
            /* dar tamsayi: kanonik degere kirp */
            val = int_norm(s->type, val, nvb, sizeof(nvb));
            int idx = local_find(lt, s->name);
            if (idx != -1 && lt->addr_taken[idx]) {
                /* Address-taken variable: allocate on stack */
                int addr = new_tmp();
                ll_assign(ll_strf("%%t%d", addr), 'l', "alloc8", 1, "8");
                ll_store(ll_strf("%s", mem_store_op(s->type)), ll_strf("%s", val), ll_strf("%%t%d", addr));
                /* Store the address as the variable's "value" for address-of */
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%%t%d", addr));
            } else {
                /* Normal variable: keep in SSA temp */
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", val));
            }
            if (is_list_type(s->type) && s->expr && g_take_kind != 3) mark_owned(lt, s->name);
            if (s->type == TYPE_STRING && s->expr) {
                mark_owned(lt, s->name);
                if (str_static_lit) lt->owned[local_find(lt, s->name)] = 2;
            }
            /* A5: kacis analizine gore guvenli ham alloc yereli sahiplenilir. */
            if (s->type == TYPE_PTR && auto_ptr_find(s->name)) mark_owned(lt, s->name);
            /* String-concat leak fix: `val` (now also owned by %v_<name>)
               survives; any other strcat intermediate from this
               initializer expression is unreachable and must be freed.
               Must run AFTER %v_<name> is bound to val, not before --
               val's underlying allocation must NOT be in the freed set. */
            strcat_tmp_free_all_except(val);
            return 0;
        }
        case STMT_DEFER: {
            if (g_defer_n < MAX_DEFERS) {
                g_defers[g_defer_n].body = s->body;
                g_defers[g_defer_n].block_depth = g_block_depth;
                g_defer_n++;
            }
            return 0;
        }
        case STMT_FAIL: { /* M43 */
            char argbuf[32];
            char *val = gen_expr(lt, s->expr, argbuf, sizeof(argbuf));
            { ll_call_begin(NULL, 0, "$rapidc_fail"); ll_call_arg('l', ll_strf("%s", val ? val : "1")); ll_call_end(); }
            emit_zero_ret();
            return 1;
        }
        case STMT_RETURN: {
            if (s->expr) {
                char argbuf[32];
                int sv_force = g_force_slice_copy;
                if (g_cur_ret_type == TYPE_SLICE) g_force_slice_copy = 1;
                char *val = gen_expr(lt, s->expr, argbuf, sizeof(argbuf));
                g_force_slice_copy = sv_force;
                /* The returned value escapes the function; free every
                   other tracked strcat intermediate, keeping val. */
                strcat_tmp_free_all_except(val);
                /* A1: liste dondurulurken: yerel sahipliyse o deger disari verilir
                   (ret_skip, serbest birakilmaz); sahipsizse (parametre) kopyalanir. */
                int ret_skip = -1;
                char rsb[32], rshell[32], rcbuf[32];
                if (g_cur_ret_type == TYPE_STRING && s->expr->kind == EXPR_IDENT) {
                    int xi = local_find(lt, s->expr->name);
                    if (xi >= 0 && lt->owned[xi] && lt->types[xi] == TYPE_STRING) ret_skip = xi;
                }
                if (g_cur_ret_type == TYPE_STRING && ret_skip < 0) {
                    val = str_own(s->expr, val, rsb, sizeof(rsb));
                }
                if (is_list_type(g_cur_ret_type) || g_cur_ret_type == TYPE_STRUCT) {
                    if (s->expr->kind == EXPR_IDENT) {
                        int xi = local_find(lt, s->expr->name);
                        if (xi >= 0 && lt->owned[xi] &&
                            (is_list_type(lt->types[xi]) || lt->types[xi] == TYPE_STRUCT)) ret_skip = xi;
                    }
                    if (is_list_type(g_cur_ret_type) && ret_skip < 0 &&
                        s->expr->kind != EXPR_CALL && s->expr->kind != EXPR_ARRAY_LITERAL) {
                        val = list_take(lt, s->expr, g_cur_ret_type, val, rcbuf, sizeof(rcbuf), NULL, 0);
                    }
                }
                if (g_cur_ret_type == TYPE_SLICE) {
                    /* A5: dilim donusu. Yerel sahipli ve gorunumsuz dilim
                       tasinir (ret_skip); parametre/gorunum/gecici ise kendi
                       verisini kopyalayan yeni bir dilim uretilir. Liste->dilim
                       donusumu yukarida g_force_slice_copy ile zaten kopyalandi. */
                    if (s->expr->kind == EXPR_IDENT) {
                        int xi = local_find(lt, s->expr->name);
                        if (xi >= 0 && lt->owned[xi] && lt->types[xi] == TYPE_SLICE && lt->views[xi] == 0)
                            ret_skip = xi;
                    }
                    if (ret_skip < 0 && !s->expr->slice_conv &&
                        !(s->expr->kind == EXPR_CALL ||
                          (s->expr->kind == EXPR_ARRAY_LITERAL && s->expr->slice_literal))) {
                        int esz = slice_elem_size(lt, s->expr);
                        int c = new_tmp();
                        { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_slice_copy_stride"); ll_call_arg('l', ll_strf("%s", val)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_end(); }
                        snprintf(rsb, sizeof(rsb), "%%t%d", c);
                        val = rsb;
                    }
                }
                if (g_cur_ret_type == TYPE_STRUCT && g_cur_ret_sd && s->expr->kind != EXPR_CALL) {
                    /* A4: yapi donusu: yerel yigin bellegi donulemez; heap kabuguna
                       kopyalanir. Yerel sahipli ise listeler tasinir (ret_skip);
                       aksi halde (parametre, alan) derin kopya alinir. Literal'in
                       listeleri zaten heap'te. */
                    int hb = new_tmp();
                    { ll_call_begin(ll_strf("%%t%d", hb), 'l', "$rapidc_alloc"); ll_call_arg('l', LL_STRF_I64((rc_i64)(g_cur_ret_sd->size > 0 ? g_cur_ret_sd->size : 8))); ll_call_end(); }
                    snprintf(rshell, sizeof(rshell), "%%t%d", hb);
                    emit_struct_copy_into(g_cur_ret_sd, rshell, val);
                    if (ret_skip < 0 && s->expr->kind != EXPR_STRUCT_LITERAL)
                        emit_struct_list_copies(g_cur_ret_sd, rshell);
                    val = rshell;
                }
                flush_stmt_tmps(g_stmt_base);
                emit_all_defers();
                emit_frees_from_depth(lt, 0, ret_skip);
                emit_scope_leave();
                /* M29 fix: an `efn` wrapping a void-returning call (e.g. a
                   keyword-rename forwarding wrapper over a void extern fn)
                   desugars to `return <void call expr>;` (see efn_new in
                   ast.c, which always builds a `return expr` node
                   regardless of the expr's inferred type). gen_expr returns
                   NULL for a void-typed expression (its value is not
                   meaningful/usable), so without this check the call below
                   printed the literal string "(null)" as the return value
                   ("ret (null)"), which QBE rejects as invalid IL. A NULL
                   value here always means the expression's type is void,
                   so the correct QBE return is the bare `ret` form (same
                   as the `!s->expr` branch), matching the void-return case
                   normal `fn` bodies already emit correctly on line 1144. */
                if (val) {
                    char rnb[32];
                    val = int_norm(g_cur_ret_type, val, rnb, sizeof(rnb));
                    ll_ret(0, ll_strf("%s", val));
                } else {
                    ll_ret(0, NULL);
                }
            } else {
                /* A1: cıplak `return;` de her canli sahipli listeyi serbest birakir. */
                emit_all_defers();
                emit_frees_from_depth(lt, 0, -1);
                emit_scope_leave();
                ll_ret(0, NULL);
            }
            return 1;
        }
        case STMT_EXPR: {
            char argbuf[32];
            char *sv = gen_expr(lt, s->expr, argbuf, sizeof(argbuf));
            /* A2: kullanilmayan liste sonucu (f(); gibi) hemen serbest birakilir.
               Yalnizca cagri sonuclari: `a;` gibi bir ifade, sahip olunan a'yi
               serbest birakmamali. */
            if (sv && s->expr->kind == EXPR_CALL && static_type_of(lt, s->expr) == TYPE_STRUCT) {
                StructDef *dsd = struct_def_of_expr(s->expr);
                if (dsd && struct_has_lists(dsd)) emit_struct_list_frees(dsd, sv);
                { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%s", sv)); ll_call_end(); }
            } else if (sv && s->expr->kind == EXPR_CALL && !is_static_str_call(s->expr)
                       && !(is_extern_call(s->expr) && static_type_of(lt, s->expr) == TYPE_STRING)) {
                TypeKind dt = static_type_of(lt, s->expr);
                if (dt == TYPE_STRING || is_list_type(dt) || dt == TYPE_SLICE) {
                    ll_call_begin(NULL, 0, ll_strf("$%s", dt == TYPE_STRING ? "rapidc_free"
                            : dt == TYPE_SLICE ? "rapidc_slice_free" : list_free_fn(dt))); ll_call_arg('l', ll_strf("%s", sv)); ll_call_end();
                }
            }
            /* A bare expression statement's value, if any, is always
               discarded -- nothing escapes this statement, so every
               tracked strcat result (including the outermost, top-level
               one) is dead. E.g. a lone `a + b;` statement, or a call
               whose argument expression built a throwaway concatenation
               that the call itself copies rather than takes ownership of. */
            strcat_tmp_free_all_except(NULL);
            return 0;
        }
        case STMT_IF: {
            char condbuf[32];
            char *cond = gen_expr(lt, s->expr, condbuf, sizeof(condbuf));
            /* The condition result (always a bool/int comparison, never
               itself a bare strcat result) is used below by `jnz`; any
               strcat intermediate that fed into computing it is now dead. */
            strcat_tmp_free_all_except(cond);

            int lthen = new_label();
            int lelse = new_label();
            int lend = new_label();

            ll_jnz(ll_strf("%s", cond), lthen, lelse);

            ll_label(lthen);
            int then_term = gen_block(lt, s->then_body);
            if (!then_term) ll_jmp(lend);

            ll_label(lelse);
            int else_term = 0;
            if (s->else_body) {
                if (s->else_body->kind == STMT_IF && s->else_body->next == NULL) {
                    else_term = gen_stmt(lt, s->else_body);
                } else {
                    else_term = gen_block(lt, s->else_body);
                }
            }
            if (!else_term) ll_jmp(lend);

            if (then_term && else_term) {
                /* both branches return; @L%d is unreachable, but QBE requires
                   every block to end in a jump/return, and a label must start
                   a new block. Emit a dead block so @Lend is well-formed. */
                ll_label_hlt(lend);
                return 1;
            }

            ll_label(lend);
            return 0;
        }
        case STMT_ASSIGN: {
            if (s->is_global && glob_find(s->name)) return gen_global_assign(lt, s);
            int idx_pre = local_find(lt, s->name);
            TypeKind vt_pre = (idx_pre != -1) ? lt->types[idx_pre] : TYPE_INT;
            if (type_is_vec(vt_pre)) {
                char vbuf[32];
                char *nv = gen_expr(lt, s->expr, vbuf, sizeof(vbuf));
                ll_assign(ll_strf("%%v_%s", s->name), type_qbe_class(vt_pre), "copy", 1, ll_strf("%s", nv));
                return 0;
            }
            if (vt_pre == TYPE_STRUCT && s->expr->kind == EXPR_STRUCT_LITERAL) {
                /* BUG-5 fix: like the BUG-3 fix in STMT_VAR_DECL, a struct
                   literal assigned to an *existing* variable (`tmp = T{...};`,
                   as opposed to `var tmp: T = T{...};`) inside a loop body
                   still went through gen_expr's general EXPR_STRUCT_LITERAL
                   path, which alloc8's its own fresh block every time it's
                   evaluated — QBE never frees it, so a loop doing `tmp =
                   T{...};` every iteration grew the stack without bound
                   exactly like the original BUG-3, just reached through
                   plain assignment instead of a var-decl. Generate the
                   literal's fields directly into tmp's own existing slot
                   (%v_tmp, stable since tmp's declaration) instead of
                   through an intermediate temp block. */
                StructDef *sd = struct_of_var(s->name);
                if (!sd && s->expr->name) sd = struct_find(s->expr->name);
                char dstbuf[32];
                snprintf(dstbuf, sizeof(dstbuf), "%%v_%s", s->name);
                gen_struct_literal_into(lt, s->expr, sd, dstbuf);
                return 0;
            }
            if (idx_pre >= 0 && lt->types[idx_pre] == TYPE_STRING) {
                /* A4: string yeniden atamasi: yeni deger once kopyalanir/alinir
                   (kaynak eskiyi kullanabilir), sonra sahipli eski deger serbest
                   birakilir. Her string yerel sahiplidir (bkz. str_own). */
                Expr *sv_top = g_stmt_top;
                g_stmt_top = s->expr;
                char svb[32], sob2[32];
                char *snv = gen_expr(lt, s->expr, svb, sizeof(svb));
                g_stmt_top = sv_top;
                snv = str_own(s->expr, snv, sob2, sizeof(sob2));
                { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%%v_%s", s->name)); ll_call_end(); }
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", snv));
                return 0;
            }
            if (idx_pre >= 0 && is_list_type(lt->types[idx_pre])) {
                /* A1: liste yeniden atamasi: yeni deger once hesaplanir (kaynak
                   tasinmadan once), sonra sahipli eski deger serbest birakilir. */
                char lvbuf[32];
                char *nv = gen_expr(lt, s->expr, lvbuf, sizeof(lvbuf));
                int same = (s->expr->kind == EXPR_IDENT && strcmp(s->expr->name, s->name) == 0);
                if (!same) {
                    char nbuf[32];
                    nv = list_take(lt, s->expr, lt->types[idx_pre], nv, nbuf, sizeof(nbuf),
                                   s->name, lt->decl_depth[idx_pre]);
                    int new_kind = g_take_kind;
                    int was_owned = lt->owned[idx_pre];
                    if (was_owned) emit_list_free_var(lt, idx_pre);
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", nv));
                    /* gorunum (3) sahip degildir; diger durumda eski sahiplik korunur */
                    lt->owned[idx_pre] = (new_kind == 3) ? 0 : (was_owned || is_param_index(lt, idx_pre));
                }
                return 0;
            }
            if (idx_pre >= 0 && lt->types[idx_pre] == TYPE_SLICE) {
                /* A5: dilim yeniden atamasi: yeni deger alinir, eski sahipli
                   dilim serbest birakilir, sahiplik yeni degere gecer. */
                char lvbuf[32];
                char *nv = gen_expr(lt, s->expr, lvbuf, sizeof(lvbuf));
                int same = (s->expr->kind == EXPR_IDENT && strcmp(s->expr->name, s->name) == 0);
                if (!same) {
                    char nbuf[32];
                    if (!s->expr->slice_conv)
                        nv = slice_take(lt, s->expr, nv, nbuf, sizeof(nbuf),
                                        s->name, lt->decl_depth[idx_pre]);
                    else
                        g_take_kind = 0;
                    int new_kind = g_take_kind;
                    int was_owned = lt->owned[idx_pre];
                    if (was_owned) emit_slice_free_var(lt, idx_pre);
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", nv));
                    lt->owned[idx_pre] = (new_kind == 3) ? 0 : 1;
                }
                return 0;
            }
            char valbuf[32];
            char *val = gen_expr(lt, s->expr, valbuf, sizeof(valbuf));
            /* String-concat leak fix: val (about to be stored into
               %v_<name>, replacing whatever that variable held before)
               survives; every other tracked strcat intermediate from this
               RHS expression is dead and must be freed. Note: this does
               NOT free the variable's *previous* value (`x = x + y;`
               overwrites %v_x without freeing the old string it pointed
               to) -- that is a separate, pre-existing use-after-assign
               leak class (the old value, not an unreachable temp), not
               part of this fix. */
            strcat_tmp_free_all_except(val);
            int idx = local_find(lt, s->name);
            TypeKind vt = (idx != -1) ? lt->types[idx] : TYPE_INT;
            if (vt == TYPE_STRUCT) {
                /* BUG-4 fix: `b = a;` (plain re-assignment of an existing
                   struct variable, as opposed to `var b: T = a;`) used to
                   emit a raw `%v_b =l copy val`, repointing b's "value" at
                   a's storage instead of copying into b's own existing
                   block — after that, b and a alias the same memory, so
                   mutating one silently corrupts the other. b's `%v_b`
                   already holds a stable base pointer from its original
                   declaration; byte-copy the RHS's fields into that
                   existing block (same convention STMT_VAR_DECL and
                   STMT_FIELD_ASSIGN already use for struct-by-value
                   semantics) instead of repointing it. */
                StructDef *sd = struct_of_var(s->name);
                if (!sd && s->expr->kind == EXPR_IDENT) sd = struct_of_var(s->expr->name);
                char dstbuf[32];
                snprintf(dstbuf, sizeof(dstbuf), "%%v_%s", s->name);
                {   /* A4: eski liste alanlari (sahipliyse) serbest; sonra kopya ve kaynak muamelesi */
                    int di = local_find(lt, s->name);
                    int dst_owned = di >= 0 && lt->owned[di];
                    if (dst_owned && sd && struct_has_lists(sd)) emit_struct_list_frees(sd, dstbuf);
                    emit_struct_copy_into(sd, dstbuf, val);
                    if (s->expr->kind == EXPR_CALL) {
                        { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%s", val)); ll_call_end(); }
                    } else if (sd && struct_has_lists(sd) && s->expr->kind != EXPR_STRUCT_LITERAL) {
                        emit_struct_list_copies(sd, dstbuf);
                    }
                }
                return 0;
            }
            if (vt == TYPE_FLOAT || vt == TYPE_DOUBLE) {
                /* M25: same exts/truncd width-matching as STMT_VAR_DECL. */
                TypeKind rhs_t = static_type_of(lt, s->expr);
                if (vt == TYPE_DOUBLE && rhs_t == TYPE_FLOAT) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
                    snprintf(valbuf, sizeof(valbuf), "%%t%d", w);
                    val = valbuf;
                } else if (vt == TYPE_FLOAT && rhs_t == TYPE_DOUBLE) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
                    snprintf(valbuf, sizeof(valbuf), "%%t%d", w);
                    val = valbuf;
                }
                if (idx != -1 && lt->addr_taken[idx]) {
                    ll_store(ll_strf("%s", (vt == TYPE_FLOAT) ? "stores" : "stored"), ll_strf("%s", val), ll_strf("%%v_%s", s->name));
                } else {
                    ll_assign(ll_strf("%%v_%s", s->name), (char)(type_qbe_class(vt)), "copy", 1, ll_strf("%s", val));
                }
                return 0;
            }
            char nvb[32];
            /* dar tamsayi: kanonik degere kirp */
            val = int_norm(vt, val, nvb, sizeof(nvb));
            if (idx != -1 && lt->addr_taken[idx]) {
                /* Address-taken variable: store to stack address */
                ll_store(ll_strf("%s", mem_store_op(vt)), ll_strf("%s", val), ll_strf("%%v_%s", s->name));
            } else {
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", val));
            }
            return 0;
        }
        case STMT_INDEX_ASSIGN: {
            char arrbuf[32], idxbuf[32], valbuf[32], sownbuf[32];
            char *arr = gen_expr(lt, s->target, arrbuf, sizeof(arrbuf));
            char *idx = gen_expr(lt, s->index, idxbuf, sizeof(idxbuf));
            TypeKind ct_pre = static_type_of(lt, s->target);
            char ptr_addr_pre[32];
            int ptr_target = (ct_pre == TYPE_PTR);
            if (ptr_target) {
                int psz = ptr_pointee_step(lt, s->target);
                emit_ptr_checked_idx(arr, idx, psz, "pointer index", ptr_addr_pre, sizeof(ptr_addr_pre));
            }
            /* A4: string elemani: konteyner kendi kopyasini sahiplenir. Taze
               deger (cagri/birlestirme) dogrudan sahiplenilir: bu yuzden bu
               ifade deyimin dolayisiz degeri sayilir. */
            int str_store = ((ct_pre == TYPE_PTR &&
                             static_elem_type_of(lt, s->target) == TYPE_STRING) || ct_pre == TYPE_STRING_LIST);
            Expr *sv_top = g_stmt_top;
            if (str_store) g_stmt_top = s->value;
            char *val = gen_expr(lt, s->value, valbuf, sizeof(valbuf));
            g_stmt_top = sv_top;
            if (str_store) val = str_own(s->value, val, sownbuf, sizeof(sownbuf));
            /* val is stored in every branch below (never discarded), so
               one cleanup here (keeping val) covers them all. */
            strcat_tmp_free_all_except(val);
            TypeKind container_type = static_type_of(lt, s->target);
            if (container_type == TYPE_STRING) {
                /* M16: s[i] = b — bounds-check via strlen, then same
                   1-byte pointer arithmetic as the EXPR_INDEX read path,
                   but storeb instead of loadub. */
                gen_string_bounds_check_store(arr, idx);
                int addr = new_tmp();
                ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", arr), ll_strf("%s", idx));
                ll_store("storeb", ll_strf("%s", val), ll_strf("%%t%d", addr));
                return 0;
            }
            if (container_type == TYPE_BYTE_LIST || container_type == TYPE_BOOL_LIST) {
                /* M20: bs[i] = b — header + packed 1-byte elements */
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, 1, loop_proven_access(lt, s->target, s->index), addrbuf, sizeof(addrbuf));
                ll_store("storeb", ll_strf("%s", val), ll_strf("%s", addr));
                return 0;
            }
            if (container_type == TYPE_FLOAT_LIST || container_type == TYPE_DOUBLE_LIST) {
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, 8, loop_proven_access(lt, s->target, s->index), addrbuf, sizeof(addrbuf));
                TypeKind elem = list_elem_type(container_type);
                TypeKind vt = static_type_of(lt, s->value);
                char cbuf[32];
                if (elem == TYPE_DOUBLE && vt == TYPE_FLOAT) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
                    snprintf(cbuf, sizeof(cbuf), "%%t%d", w); val = cbuf;
                } else if (elem == TYPE_FLOAT && vt == TYPE_DOUBLE) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
                    snprintf(cbuf, sizeof(cbuf), "%%t%d", w); val = cbuf;
                }
                ll_store(elem == TYPE_FLOAT ? "stores" : "stored", ll_strf("%s", val), ll_strf("%s", addr));
                return 0;
            }
            if (container_type == TYPE_STRING_LIST) {
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, 8, loop_proven_access(lt, s->target, s->index), addrbuf, sizeof(addrbuf));
                ll_store("storel", ll_strf("%s", val), ll_strf("%s", addr));
                return 0;
            }
            if (container_type == TYPE_STRUCT_LIST) {
                char addrbuf[32];
                char *addr = gen_elem_addr_ex(container_type, arr, idx, list_stride_for(lt, s->target, container_type), loop_proven_access(lt, s->target, s->index), addrbuf, sizeof(addrbuf));
                StructDef *vsd = struct_def_of_value(lt, s->value);
                if (!vsd) {
                    const char *sn = static_list_elem_struct_of(lt, s->target);
                    vsd = sn ? struct_find(sn) : NULL;
                }
                emit_struct_copy_into(vsd, addr, val);
                return 0;
            }
            if (container_type == TYPE_SLICE) {
                TypeKind elem = static_slice_elem_of(lt, s->target);
                char addrbuf[32];
                char *addr = gen_slice_elem_addr(lt, s->target, arr, idx, s->bounds_proven || loop_proven_access(lt, s->target, s->index), addrbuf, sizeof(addrbuf));
                TypeKind vt = static_type_of(lt, s->value);
                char cbuf[32];
                if (elem == TYPE_DOUBLE && vt == TYPE_FLOAT) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
                    snprintf(cbuf, sizeof(cbuf), "%%t%d", w);
                    val = cbuf;
                } else if (elem == TYPE_FLOAT && vt == TYPE_DOUBLE) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
                    snprintf(cbuf, sizeof(cbuf), "%%t%d", w);
                    val = cbuf;
                }
                if (elem == TYPE_STRUCT) {
                    StructDef *vsd = struct_def_of_value(lt, s->value);
                    if (!vsd) {
                        const char *sn = static_slice_elem_struct_of(lt, s->target);
                        vsd = sn ? struct_find(sn) : NULL;
                    }
                    emit_struct_copy_into(vsd, addr, val);
                    return 0;
                }
                ll_store(ll_strf("%s", store_op_for(elem)), ll_strf("%s", val), ll_strf("%s", addr));
                return 0;
            }
            if (container_type == TYPE_PTR) {
                /* M26-add: p[i] = v — checked address comes from the runtime
                   pointer check (base + i*sizeof(T), bounds/liveness verified). */
                TypeKind elem = static_elem_type_of(lt, s->target);
                char addrbuf[32];
                snprintf(addrbuf, sizeof(addrbuf), "%s", ptr_target ? ptr_addr_pre : arr);
                if (elem == TYPE_STRUCT) {
                    /* p[i] = v: v'nin bayt icerigini elemanin adresine kopyala. */
                    StructDef *vsd = struct_def_of_value(lt, s->value);
                    if (vsd) {
                        emit_struct_copy_into(vsd, addrbuf, val);
                        return 0;
                    }
                }
                const char *storeop;
                switch (elem) {
                    case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL:
                        storeop = "storeb"; break;
                    case TYPE_INT16: case TYPE_UINT16:
                        storeop = "storeh"; break;
                    case TYPE_INT32: case TYPE_UINT32:
                        storeop = "storew"; break;
                    case TYPE_FLOAT:
                        storeop = "stores"; break;
                    case TYPE_DOUBLE:
                        storeop = "stored"; break;
                    default:
                        storeop = "storel"; break; /* TYPE_INT/TYPE_STRUCT/TYPE_PTR */
                }
                ll_store(ll_strf("%s", storeop), ll_strf("%s", val), ll_strf("%s", addrbuf));
                return 0;
            }
            char addrbuf[32];
            char *addr = gen_elem_addr_ex(container_type, arr, idx, list_stride_for(lt, s->target, container_type), loop_proven_access(lt, s->target, s->index), addrbuf, sizeof(addrbuf));
            ll_store("storel", ll_strf("%s", val), ll_strf("%s", addr));
            return 0;
        }
        case STMT_DEREF_ASSIGN: {
            /* M26: *p = x — store width/opcode picked from p's pointee
               elem_type (storeb/storeh/storew for the narrow integer
               widths — QBE has no signed/unsigned distinction on stores,
               only on loads — storel for 64-bit int/uint/struct/ptr, and
               stores/stored for float/double). */
            char targbuf[32], valbuf[32], pchk[32];
            char *target = gen_expr(lt, s->target, targbuf, sizeof(targbuf));
            TypeKind elem = static_elem_type_of(lt, s->target);
            target = emit_ptr_checked_addr(target, ptr_access_width(lt, s->target, elem), "pointer dereference", pchk, sizeof(pchk));
            char *val = gen_expr(lt, s->value, valbuf, sizeof(valbuf));
            /* Struct pointee: hedefe yapinin bayt icerigini kopyala (struct
               degiskenler adres olarak gecer, bkz. emit_struct_copy_into).
               Onceden storel ile yapinin ADRESI yaziliyordu. */
            if (elem == TYPE_STRUCT) {
                StructDef *vsd = struct_def_of_value(lt, s->value);
                if (vsd) {
                    emit_struct_copy_into(vsd, target, val);
                    return 0;
                }
            }
            /* M26: same exts/truncd width-matching as STMT_VAR_DECL — the
               value expression's own QBE class (s or d) may not match the
               pointee's class (e.g. a bare float-literal RHS is always
               generated as TYPE_DOUBLE by static_type_of/gen_expr, per
               M25's documented default, but the pointee here is float*). */
            if (elem == TYPE_FLOAT || elem == TYPE_DOUBLE) {
                TypeKind val_t = static_type_of(lt, s->value);
                if (elem == TYPE_DOUBLE && val_t == TYPE_FLOAT) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 'd', "exts", 1, ll_strf("%s", val));
                    snprintf(valbuf, sizeof(valbuf), "%%t%d", w);
                    val = valbuf;
                } else if (elem == TYPE_FLOAT && val_t == TYPE_DOUBLE) {
                    int w = new_tmp();
                    ll_assign(ll_strf("%%t%d", w), 's', "truncd", 1, ll_strf("%s", val));
                    snprintf(valbuf, sizeof(valbuf), "%%t%d", w);
                    val = valbuf;
                }
            }
            const char *storeop;
            switch (elem) {
                case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL:
                    storeop = "storeb"; break;
                case TYPE_INT16: case TYPE_UINT16:
                    storeop = "storeh"; break;
                case TYPE_INT32: case TYPE_UINT32:
                    storeop = "storew"; break;
                case TYPE_FLOAT:
                    storeop = "stores"; break;
                case TYPE_DOUBLE:
                    storeop = "stored"; break;
                default:
                    storeop = "storel"; break; /* TYPE_INT/TYPE_INT64/TYPE_UINT64/TYPE_STRUCT/TYPE_PTR */
            }
            ll_store(ll_strf("%s", storeop), ll_strf("%s", val), ll_strf("%s", target));
            /* val now lives in *target and survives; free any other
               tracked strcat intermediate from this statement's exprs. */
            strcat_tmp_free_all_except(val);
            return 0;
        }
        case STMT_FIELD_ASSIGN: {
            {   /* A4: string alanina atama: deger kopyalanir ve yapiya ait olur */
                StructDef *fsd1 = struct_def_of_expr(s->target);
                Field *sf = fsd1 ? struct_field_find(fsd1, s->field) : NULL;
                if (sf && sf->type == TYPE_STRING) {
                    char bb1[32], vb1[32], sb1[32];
                    char *base1 = gen_expr(lt, s->target, bb1, sizeof(bb1));
                    char bcopy1[32];
                    snprintf(bcopy1, sizeof(bcopy1), "%s", base1);
                    Expr *sv_top = g_stmt_top;
                    g_stmt_top = s->value;
                    char *v1 = gen_expr(lt, s->value, vb1, sizeof(vb1));
                    g_stmt_top = sv_top;
                    v1 = str_own(s->value, v1, sb1, sizeof(sb1));
                    /* eski deger: kok yerel sahipliyse serbest birakilir (yeni deger once alindi) */
                    {
                        int ridx1 = (s->target->kind == EXPR_IDENT) ? local_find(lt, s->target->name) : -1;
                        if (ridx1 >= 0 && lt->owned[ridx1]) {
                            int oa = new_tmp(), ov = new_tmp();
                            ll_assign(ll_strf("%%t%d", oa), 'l', "add", 2, ll_strf("%s", bcopy1), ll_strf("%d", sf->offset));
                            ll_assign(ll_strf("%%t%d", ov), 'l', "loadl", 1, ll_strf("%%t%d", oa));
                            { ll_call_begin(NULL, 0, "$rapidc_free"); ll_call_arg('l', ll_strf("%%t%d", ov)); ll_call_end(); }
                        }
                    }
                    emit_store_at(bcopy1, sf->offset, v1);
                    /* v1 artik alanin sahibi: birlestirme gecicileri arasindan koru */
                    strcat_tmp_free_all_except(v1);
                    return 0;
                }
            }
            {   /* A3: liste alanina atama: yeni deger once alinir, eski sahipli deger serbest birakilir */
                StructDef *fsd0 = struct_def_of_expr(s->target);
                Field *lf = fsd0 ? struct_field_find(fsd0, s->field) : NULL;
                if (lf && is_list_type(lf->type)) {
                    char bb0[32], vb0[32], nb0[32];
                    char *bse = gen_expr(lt, s->target, bb0, sizeof(bb0));
                    char bcopy[32];
                    snprintf(bcopy, sizeof(bcopy), "%s", bse);
                    Expr *sv_top = g_stmt_top;
                    g_stmt_top = s->value;
                    char *nv = gen_expr(lt, s->value, vb0, sizeof(vb0));
                    g_stmt_top = sv_top;
                    nv = list_take(lt, s->value, lf->type, nv, nb0, sizeof(nb0), NULL, 0);
                    int aa = new_tmp(), old = new_tmp();
                    ll_assign(ll_strf("%%t%d", aa), 'l', "add", 2, ll_strf("%s", bcopy), ll_strf("%d", lf->offset));
                    ll_assign(ll_strf("%%t%d", old), 'l', "loadl", 1, ll_strf("%%t%d", aa));
                    int ridx = (s->target->kind == EXPR_IDENT) ? local_find(lt, s->target->name) : -1;
                    if (ridx >= 0 && lt->owned[ridx])
                        { ll_call_begin(NULL, 0, ll_strf("$%s", list_free_fn(lf->type))); ll_call_arg('l', ll_strf("%%t%d", old)); ll_call_end(); }
                    ll_store("storel", ll_strf("%s", nv), ll_strf("%%t%d", aa));
                    return 0;
                }
            }
            /* M8: `p.f = expr;` — store through the struct's base pointer
               at the field's offset.
               BUG-03 fix: target used to be required to be a bare
               EXPR_IDENT (`return 0` no-op'd anything else away, so
               `o.inner.a = 7;` silently compiled to nothing); target may
               now be any struct-typed expression (e.g. the EXPR_FIELD
               `o.inner`), whose address gen_expr already computes correctly
               (see EXPR_FIELD above), and struct_def_of_expr resolves its
               struct definition the same way.
               Also BUG-03: when the field itself is struct-typed (`o.inner
               = i;`), `val` from gen_expr(s->value) is i's base *pointer*
               (BUG-01's struct-by-value convention) — storing that pointer
               directly into the field slot would alias o.inner with i's
               storage instead of copying i's bytes in, so that case must
               go through emit_struct_copy_into (word-for-word copy into
               the field's own already-existing storage) instead of a
               single scalar store. */
            char bbuf[32], valbuf[32];
            char *base = gen_expr(lt, s->target, bbuf, sizeof(bbuf));
            StructDef *sd = struct_def_of_expr(s->target);
            Field *fd = struct_field_find(sd, s->field);
            if (fd && fd->type == TYPE_STRUCT) {
                int addr = new_tmp();
                ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", fd->offset));
                char addrbuf[32];
                snprintf(addrbuf, sizeof(addrbuf), "%%t%d", addr);
                StructDef *field_sd = struct_find(fd->struct_name);
                if (s->value->kind == EXPR_STRUCT_LITERAL) {
                    /* BUG-5-adjacent fix: same leak as STMT_ASSIGN's
                       struct-literal case — generate the literal directly
                       into the field's slot instead of through gen_expr's
                       own alloc8'd temp block, which loop bodies doing
                       `o.inner = T{...};` every iteration would otherwise
                       leak one block of per iteration. */
                    StructDef *lit_sd = field_sd ? field_sd : (s->value->name ? struct_find(s->value->name) : NULL);
                    gen_struct_literal_into(lt, s->value, lit_sd, addrbuf);
                } else {
                    char *val = gen_expr(lt, s->value, valbuf, sizeof(valbuf));
                    emit_struct_copy_into(field_sd, addrbuf, val);
                    strcat_tmp_free_all_except(val);
                }
                return 0;
            }
            char *val = gen_expr(lt, s->value, valbuf, sizeof(valbuf));
            emit_store_typed(base, fd ? fd->offset : 0, fd ? fd->type : TYPE_INT, val);
            strcat_tmp_free_all_except(val);
            return 0;
        }
        case STMT_INC: {
            if (s->is_global && glob_find(s->name)) return gen_global_incdec(s, 1);
            int idx = local_find(lt, s->name);
            if (idx != -1 && type_is_float(lt->types[idx])) {
                TypeKind ft = lt->types[idx];
                char cls = type_qbe_class(ft);
                const char *one = (cls == 's') ? "s_1.0" : "d_1.0";
                int sum = new_tmp();
                if (lt->addr_taken[idx]) {
                    int ld = new_tmp();
                    ll_assign(ll_strf("%%t%d", ld), (char)(cls), ll_strf("%s", mem_load_op(ft)), 1, ll_strf("%%v_%s", s->name));
                    ll_assign(ll_strf("%%t%d", sum), (char)(cls), "add", 2, ll_strf("%%t%d", ld), ll_strf("%s", one));
                    ll_store(ll_strf("%s", mem_store_op(ft)), ll_strf("%%t%d", sum), ll_strf("%%v_%s", s->name));
                } else {
                    ll_assign(ll_strf("%%t%d", sum), (char)(cls), "add", 2, ll_strf("%%v_%s", s->name), ll_strf("%s", one));
                    ll_assign(ll_strf("%%v_%s", s->name), (char)(cls), "copy", 1, ll_strf("%%t%d", sum));
                }
                return 0;
            }
            if (idx != -1 && lt->addr_taken[idx]) {
                /* Address-taken variable: load, add, store */
                TypeKind tkind = lt->types[idx];
                /* M26-add: pointer ++ advances by the pointed-to type's size
                   (1 for byte*), not by 1 byte. */
                int step = (tkind == TYPE_PTR) ? local_ptr_step(lt, idx) : 1;
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("%s", mem_load_op(tkind)), 1, ll_strf("%%v_%s", s->name));
                ll_assign(ll_strf("%%t%d", t), 'l', "add", 2, ll_strf("%%t%d", t), ll_strf("%d", step));
                char tb2[32], nb2[32];
                snprintf(tb2, sizeof(tb2), "%%t%d", t);
                char *nv2 = int_norm(tkind, tb2, nb2, sizeof(nb2));
                ll_store(ll_strf("%s", mem_store_op(tkind)), ll_strf("%s", nv2), ll_strf("%%v_%s", s->name));
            } else {
                TypeKind tkind = (idx != -1) ? lt->types[idx] : TYPE_INT;
                int step = (tkind == TYPE_PTR) ? local_ptr_step(lt, idx) : 1;
                int sum = new_tmp();
                ll_assign(ll_strf("%%t%d", sum), 'l', "add", 2, ll_strf("%%v_%s", s->name), ll_strf("%d", step));
                char tb[32], snb[32];
                snprintf(tb, sizeof(tb), "%%t%d", sum);
                char *nv = int_norm(tkind, tb, snb, sizeof(snb));   /* dar tip: kirp */
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", nv));
            }
            return 0;
        }
        case STMT_DEC: {
            if (s->is_global && glob_find(s->name)) return gen_global_incdec(s, -1);
            int idx = local_find(lt, s->name);
            if (idx != -1 && type_is_float(lt->types[idx])) {
                TypeKind ft = lt->types[idx];
                char cls = type_qbe_class(ft);
                const char *one = (cls == 's') ? "s_1.0" : "d_1.0";
                int diff = new_tmp();
                if (lt->addr_taken[idx]) {
                    int ld = new_tmp();
                    ll_assign(ll_strf("%%t%d", ld), (char)(cls), ll_strf("%s", mem_load_op(ft)), 1, ll_strf("%%v_%s", s->name));
                    ll_assign(ll_strf("%%t%d", diff), (char)(cls), "sub", 2, ll_strf("%%t%d", ld), ll_strf("%s", one));
                    ll_store(ll_strf("%s", mem_store_op(ft)), ll_strf("%%t%d", diff), ll_strf("%%v_%s", s->name));
                } else {
                    ll_assign(ll_strf("%%t%d", diff), (char)(cls), "sub", 2, ll_strf("%%v_%s", s->name), ll_strf("%s", one));
                    ll_assign(ll_strf("%%v_%s", s->name), (char)(cls), "copy", 1, ll_strf("%%t%d", diff));
                }
                return 0;
            }
            if (idx != -1 && lt->addr_taken[idx]) {
                TypeKind tkind = lt->types[idx];
                int step = (tkind == TYPE_PTR) ? local_ptr_step(lt, idx) : 1;
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'l', ll_strf("%s", mem_load_op(tkind)), 1, ll_strf("%%v_%s", s->name));
                ll_assign(ll_strf("%%t%d", t), 'l', "sub", 2, ll_strf("%%t%d", t), ll_strf("%d", step));
                char tb3[32], nb3[32];
                snprintf(tb3, sizeof(tb3), "%%t%d", t);
                char *nv3 = int_norm(tkind, tb3, nb3, sizeof(nb3));
                ll_store(ll_strf("%s", mem_store_op(tkind)), ll_strf("%s", nv3), ll_strf("%%v_%s", s->name));
            } else {
                TypeKind tkind = (idx != -1) ? lt->types[idx] : TYPE_INT;
                int step = (tkind == TYPE_PTR) ? local_ptr_step(lt, idx) : 1;
                int dsum = new_tmp();
                ll_assign(ll_strf("%%t%d", dsum), 'l', "sub", 2, ll_strf("%%v_%s", s->name), ll_strf("%d", step));
                char dtb[32], dnb[32];
                snprintf(dtb, sizeof(dtb), "%%t%d", dsum);
                char *dnv = int_norm(tkind, dtb, dnb, sizeof(dnb));   /* dar tip: kirp */
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", dnv));
            }
            return 0;
        }
        case STMT_MATCH: {
            char subjbuf[32];
            char *subj = gen_expr(lt, s->expr, subjbuf, sizeof(subjbuf));
            StructDef *sd = struct_def_of_value(lt, s->expr);
            EnumDef *ed = sd ? enum_find(sd->name) : NULL;
            int n = 0;
            for (MatchArm *a = s->arms; a; a = a->next) n++;
            int *labels = malloc(sizeof(int) * (n > 0 ? n : 1));
            int i = 0;
            for (MatchArm *a = s->arms; a; a = a->next) labels[i++] = new_label();
            int tag = new_tmp();
            ll_assign(ll_strf("%%t%d", tag), 'l', "loadl", 1, ll_strf("%s", subj));
            int lend = new_label();
            int wild_label = -1, last_variant_label = -1;
            i = 0;
            for (MatchArm *a = s->arms; a; a = a->next, i++) {
                if (a->is_wildcard) { wild_label = labels[i]; continue; }
                last_variant_label = labels[i];
                int c = new_tmp();
                ll_assign(ll_strf("%%t%d", c), 'w', "ceql", 2, ll_strf("%%t%d", tag), ll_strf("%d", a->tag));
                int nextl = new_label();
                ll_jnz(ll_strf("%%t%d", c), labels[i], nextl);
                ll_label(nextl);
            }
            /* Kapsayici match'te son etiket zaten ulasilabilir; varsayilan dal
               oraya gider. Boylece ulasilamayan bir son blok gerekmez. */
            if (wild_label >= 0) ll_jmp(wild_label);
            else if (last_variant_label >= 0) ll_jmp(last_variant_label);
            else ll_jmp(lend);
            int all_term = 1;
            i = 0;
            for (MatchArm *a = s->arms; a; a = a->next, i++) {
                ll_label(labels[i]);
                EnumMember *m = (ed && !a->is_wildcard) ? enum_member_find(ed, a->variant) : NULL;
                if (m) {
                    Param *p = m->payload;
                    for (int bi = 0; bi < a->binding_count && p; bi++, p = p->next) {
                        char *bn = a->bindings[bi];
                        if (!bn || strcmp(bn, "_") == 0) continue;
                        char fn[64];
                        snprintf(fn, sizeof(fn), "__v%d_p%d", m->tag, bi);
                        Field *fd = struct_field_find(sd, fn);
                        if (!fd) continue;
                        int li = local_find(lt, bn);
                        if (li == -1) {
                            local_add(lt, bn, p->type, 0, p->elem_type, p->elem_elem_type, p->elem_elem_elem_type);
                            li = local_find(lt, bn);
                        }
                        int addr = new_tmp();
                        ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%s", subj), ll_strf("%d", fd->offset));
                        char abuf[32];
                        snprintf(abuf, sizeof(abuf), "%%t%d", addr);
                        char vbuf[32];
                        char *val = emit_load_typed_addr(abuf, p->type, vbuf, sizeof(vbuf));
                        if (li != -1 && lt->addr_taken[li])
                            ll_store(ll_strf("%s", mem_store_op(p->type)), ll_strf("%s", val), ll_strf("%%v_%s", bn));
                        else
                            ll_assign(ll_strf("%%v_%s", bn), (char)(type_qbe_class(p->type)), "copy", 1, ll_strf("%s", val));
                    }
                }
                int term = gen_block(lt, a->body);
                if (!term) {
                    ll_jmp(lend);
                    all_term = 0;
                }
            }
            free(labels);
            if (!all_term) ll_label(lend);
            return all_term;
        }
        case STMT_WHILE: {
            LoopPlan pl;
            if (!lp_plan_build(lt, s, &pl)) return gen_while_plain(lt, s);
            int lslow = new_label(), ldone = new_label();
            char bbuf[32], ibuf[32];
            char *bval = gen_expr(lt, pl.bound_expr, bbuf, sizeof(bbuf));
            strcat_tmp_free_all_except(bval);
            char *ival = gen_expr(lt, pl.idx_expr, ibuf, sizeof(ibuf));
            int bad = new_tmp(), lg0 = new_label();
            ll_assign(ll_strf("%%t%d", bad), 'l', "csltl", 2, ll_strf("%s", ival), "0");
            ll_jnz(ll_strf("%%t%d", bad), lslow, lg0);
            ll_label(lg0);
            for (int i = 0; i < pl.n; i++) {
                int nz = new_tmp(), over = new_tmp();
                int lnz = new_label(), lgo = new_label();
                ll_assign(ll_strf("%%t%d", nz), 'l', "cnel", 2, ll_strf("%%v_%s", pl.names[i]), "0");
                ll_jnz(ll_strf("%%t%d", nz), lnz, lslow);
                ll_label(lnz);
                int len = new_tmp();
                ll_assign(ll_strf("%%t%d", len), 'l', "loadl", 1, ll_strf("%%v_%s", pl.names[i]));
                ll_assign(ll_strf("%%t%d", over), 'l', "csgtl", 2, ll_strf("%s", bval), ll_strf("%%t%d", len));
                ll_jnz(ll_strf("%%t%d", over), lslow, lgo);
                ll_label(lgo);
            }
            memset(&g_loop_proven, 0, sizeof(g_loop_proven));
            g_loop_proven.active = 1;
            g_loop_proven.idx_name = pl.idx_name;
            g_loop_proven.n = pl.n;
            for (int i = 0; i < pl.n; i++) g_loop_proven.names[i] = pl.names[i];
            gen_while_plain(lt, s);
            g_loop_proven.active = 0;
            ll_jmp(ldone);
            ll_label(lslow);
            gen_while_plain(lt, s);
            ll_jmp(ldone);
            ll_label(ldone);
            return 0;
        }
        case STMT_DO_WHILE: {
            /* do { body } while (cond); — body runs once unconditionally
               before the first condition check, then loops back to the
               body (not to a separate cond-check-first block) as long as
               cond holds. Structurally the same three-label shape as
               STMT_WHILE, just with the unconditional entry jump landing
               on lbody instead of lcond, and lcond placed after the body
               so `continue` still lands on the condition check rather than
               skipping it. */
            int lbody = new_label();
            int lcond = new_label();
            int lend = new_label();

            ll_jmp(lbody);
            ll_label(lbody);
            int ok_dowhile = loop_depth_push_ok();
            if (ok_dowhile) {
                loop_continue_label[loop_depth] = lcond;
                loop_break_label[loop_depth] = lend;
                loop_block_depth[loop_depth] = g_block_depth;
                loop_is_for_in[loop_depth] = 0;
                loop_depth++;
            }
            int term = gen_block(lt, s->body);
            if (ok_dowhile) loop_depth--;
            if (!term) ll_jmp(lcond);

            ll_label(lcond);
            char condbuf[32];
            char *cond = gen_expr_noreg(lt, s->expr, condbuf, sizeof(condbuf));
            strcat_tmp_free_all_except(cond);
            ll_jnz(ll_strf("%s", cond), lbody, lend);

            ll_label(lend);
            return 0;
        }
        case STMT_FOR: {
            int lcond = new_label();
            int lbody = new_label();
            int lpost = new_label();
            int lend = new_label();

            gen_stmt(lt, s->init);

            ll_jmp(lcond);
            ll_label(lcond);
            char condbuf[32];
            char *cond = gen_expr_noreg(lt, s->expr, condbuf, sizeof(condbuf));
            strcat_tmp_free_all_except(cond);
            ll_jnz(ll_strf("%s", cond), lbody, lend);

            ll_label(lbody);
            int ok_for = loop_depth_push_ok();
            if (ok_for) {
                loop_continue_label[loop_depth] = lpost;
                loop_break_label[loop_depth] = lend;
                loop_block_depth[loop_depth] = g_block_depth;
                loop_is_for_in[loop_depth] = 0;
                loop_depth++;
            }
            int term = gen_block(lt, s->body);
            if (ok_for) loop_depth--;
            if (!term) ll_jmp(lpost);

            ll_label(lpost);
            gen_stmt(lt, s->post);
            ll_jmp(lcond);

            ll_label(lend);
            return 0;
        }
        case STMT_FOR_IN: {
            /* Desugars to: i = 0; while (i < len) { x = arr[i]; body; i++; } */
            char arrbuf[32];
            char *arr = gen_expr(lt, s->expr, arrbuf, sizeof(arrbuf));
            int arr_t = new_tmp();
            ll_assign(ll_strf("%%t%d", arr_t), 'l', "copy", 1, ll_strf("%s", arr));

            TypeKind container_type = static_type_of(lt, s->expr);

            /* M9: dynamic lists don't have a compile-time-known length —
               query it once via the runtime at loop entry. Fixed arrays
               keep the old compile-time-constant path. */
            char lenbuf[32];
            if (container_type == TYPE_INT_LIST || container_type == TYPE_INT32_LIST || container_type == TYPE_INT64_LIST || container_type == TYPE_UINT8_LIST) {
                int lt_tmp = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", lt_tmp), 'l', "$rapidc_list_len"); ll_call_arg('l', ll_strf("%%t%d", arr_t)); ll_call_end(); }
                snprintf(lenbuf, sizeof(lenbuf), "%%t%d", lt_tmp);
            } else if (container_type == TYPE_BYTE_LIST || container_type == TYPE_BOOL_LIST) {
                int lt_tmp = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", lt_tmp), 'l', "$rapidc_blist_len"); ll_call_arg('l', ll_strf("%%t%d", arr_t)); ll_call_end(); }
                snprintf(lenbuf, sizeof(lenbuf), "%%t%d", lt_tmp);
            } else if (is_list_type(container_type)) {
                int lt_tmp = new_tmp();
                { ll_call_begin(ll_strf("%%t%d", lt_tmp), 'l', "$rapidc_list_len"); ll_call_arg('l', ll_strf("%%t%d", arr_t)); ll_call_end(); }
                snprintf(lenbuf, sizeof(lenbuf), "%%t%d", lt_tmp);
            } else if (container_type == TYPE_SLICE) {
                int lt_tmp = new_tmp();
                if (!g_reclaim) {
                    int nz = new_tmp(), z = new_tmp(), lv = new_tmp();
                    int lnu = new_label(), lnn = new_label(), ldn = new_label();
                    ll_assign(ll_strf("%%t%d", nz), 'l', "cnel", 2, ll_strf("%%t%d", arr_t), "0");
                    ll_jnz(ll_strf("%%t%d", nz), lnn, lnu);
                    ll_label(lnu);
                    ll_assign(ll_strf("%%t%d", z), 'l', "copy", 1, "0");
                    ll_jmp(ldn);
                    ll_label(lnn);
                    ll_assign(ll_strf("%%t%d", lv), 'l', "loadl", 1, ll_strf("%%t%d", arr_t));
                    ll_jmp(ldn);
                    ll_label(ldn);
                    ll_assign(ll_strf("%%t%d", lt_tmp), 'l', "phi", 4, ll_strf("@L%d", lnu), ll_strf("%%t%d", z), ll_strf("@L%d", lnn), ll_strf("%%t%d", lv));
                } else {
                    ll_call_begin(ll_strf("%%t%d", lt_tmp), 'l', "$rapidc_slice_len");
                    ll_call_arg('l', ll_strf("%%t%d", arr_t));
                    ll_call_end();
                }
                snprintf(lenbuf, sizeof(lenbuf), "%%t%d", lt_tmp);
            } else {
                int len = 0;
                if (s->expr->kind == EXPR_IDENT) {
                    int idx = local_find(lt, s->expr->name);
                    if (idx != -1) len = lt->array_len[idx];
                } else if (s->expr->kind == EXPR_ARRAY_LITERAL) {
                    len = s->expr->elem_count;
                }
                snprintf(lenbuf, sizeof(lenbuf), "%d", len);
            }

            int idx_local = new_tmp(); /* hidden index counter, not a named local */
            ll_assign(ll_strf("%%hi%d", idx_local), 'l', "copy", 1, "0");

            int lcond = new_label();
            int lbody = new_label();
            int lend = new_label();

            ll_jmp(lcond);
            ll_label(lcond);
            int cmpt = new_tmp();
            ll_assign(ll_strf("%%t%d", cmpt), 'l', "csltl", 2, ll_strf("%%hi%d", idx_local), ll_strf("%s", lenbuf));
            ll_jnz(ll_strf("%%t%d", cmpt), lbody, lend);

            ll_label(lbody);
            /* Scope: the loop variable is visible only inside this loop
               (semantic.c does the same with saved_count). Without popping
               it below, every for-in leaked one LocalTable slot for the rest
               of the function, and local_find() kept returning the stale
               earlier entry for a re-used name (wrong type). */
            int for_in_saved_count = lt->count;
            char idxvalbuf[32], addrbuf[32];
            snprintf(idxvalbuf, sizeof(idxvalbuf), "%%hi%d", idx_local);
            char arrvalbuf[32];
            snprintf(arrvalbuf, sizeof(arrvalbuf), "%%t%d", arr_t);
            char *addr = gen_scaled_idx_addr(lt, container_type, s->expr, arrvalbuf, idxvalbuf, addrbuf, sizeof(addrbuf));
            if (container_type == TYPE_SLICE) {
                TypeKind se = static_slice_elem_of(lt, s->expr);
                if (se == TYPE_STRUCT) {
                    ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", addr));
                    local_add(lt, s->name, TYPE_STRUCT, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
                    if (lt->count > 0) {
                        const char *sn = static_slice_elem_struct_of(lt, s->expr);
                        lt->elem_struct_names[lt->count - 1] = (char *)sn;
                        if (sn) var_struct_map_set(s->name, sn);
                    }
                } else {
                    ll_assign(ll_strf("%%v_%s", s->name), (char)(type_qbe_class(se)), ll_strf("%s", load_op_for(se)), 1, ll_strf("%s", addr));
                    local_add(lt, s->name, se, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
                }
            } else if (container_type == TYPE_BYTE_LIST || container_type == TYPE_BOOL_LIST || container_type == TYPE_STRING) {
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "loadub", 1, ll_strf("%s", addr));
                local_add(lt, s->name, TYPE_BYTE, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
            } else if (container_type == TYPE_INT_LIST || container_type == TYPE_INT32_LIST || container_type == TYPE_INT64_LIST || container_type == TYPE_UINT8_LIST) {
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "loadl", 1, ll_strf("%s", addr));
                local_add(lt, s->name, TYPE_INT, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
            } else if (container_type == TYPE_FLOAT_LIST || container_type == TYPE_DOUBLE_LIST || container_type == TYPE_STRING_LIST) {
                TypeKind elem = list_elem_type(container_type);
                char cls = type_qbe_class(elem);
                const char *loadop = elem == TYPE_FLOAT ? "loads" : elem == TYPE_DOUBLE ? "loadd" : "loadl";
                ll_assign(ll_strf("%%v_%s", s->name), (char)(cls), ll_strf("%s", loadop), 1, ll_strf("%s", addr));
                local_add(lt, s->name, elem, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
            } else if (container_type == TYPE_STRUCT_LIST) {
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "copy", 1, ll_strf("%s", addr));
                local_add(lt, s->name, TYPE_STRUCT, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
                if (lt->count > 0) {
                    const char *sn = static_list_elem_struct_of(lt, s->expr);
                    lt->elem_struct_names[lt->count - 1] = (char *)sn;
                    if (sn) var_struct_map_set(s->name, sn);
                }
            } else if (container_type == TYPE_PTR) {
                /* M35: semantic.c's STMT_FOR_IN check now only accepts
                   list<int>/list<byte>, so TYPE_PTR (and the old TYPE_ARRAY)
                   are unreachable here post-semantic-check; branch kept,
                   now PTR-only, as a defensive fallback rather than deleted
                   outright, mirroring the same conservative treatment as
                   the other TYPE_ARRAY sites in this file. */
                TypeKind elem = static_elem_type_of(lt, s->expr);
                char cls = type_qbe_class(elem);
                const char *loadop;
                switch (elem) {
                    case TYPE_INT8:  loadop = "loadsb"; break;
                    case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: loadop = "loadub"; break;
                    case TYPE_INT16:  loadop = "loadsh"; break;
                    case TYPE_UINT16: loadop = "loaduh"; break;
                    case TYPE_INT32:  loadop = "loadsw"; break;
                    case TYPE_UINT32: loadop = "loaduw"; break;
                    default: loadop = "loadl"; break;
                }
                ll_assign(ll_strf("%%v_%s", s->name), (char)(cls), ll_strf("%s", loadop), 1, ll_strf("%s", addr));
                local_add(lt, s->name, elem, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
            } else {
                ll_assign(ll_strf("%%v_%s", s->name), 'l', "loadl", 1, ll_strf("%s", addr));
                local_add(lt, s->name, TYPE_INT, 0, TYPE_VOID, TYPE_VOID, TYPE_VOID);
            }

            int ok_forin = loop_depth_push_ok();
            if (ok_forin) {
                loop_continue_label[loop_depth] = lcond;
                loop_break_label[loop_depth] = lend;
                loop_block_depth[loop_depth] = g_block_depth;
                loop_is_for_in[loop_depth] = 1;
                loop_for_in_idx_tmp[loop_depth] = idx_local;
                loop_depth++;
            }
            int term = gen_block(lt, s->body);
            if (ok_forin) loop_depth--;
            if (!term) {
                ll_assign(ll_strf("%%hi%d", idx_local), 'l', "add", 2, ll_strf("%%hi%d", idx_local), "1");
                ll_jmp(lcond);
            }

            ll_label(lend);
            lt->count = for_in_saved_count;
            return 0;
        }
        case STMT_BREAK: {
            emit_defers_depth_gt(loop_block_depth[loop_depth - 1]);
            emit_frees_from_depth(lt, loop_block_depth[loop_depth - 1], -1);
            ll_jmp(loop_break_label[loop_depth - 1]);
            return 1; /* rest of the current block is unreachable */
        }
        case STMT_CONTINUE: {
            int d = loop_depth - 1;
            emit_defers_depth_gt(loop_block_depth[d]);
            emit_frees_from_depth(lt, loop_block_depth[d], -1);
            if (loop_is_for_in[d]) {
                /* for-in: bump the hidden index before re-checking the condition */
                int idx_local = loop_for_in_idx_tmp[d];
                ll_assign(ll_strf("%%hi%d", idx_local), 'l', "add", 2, ll_strf("%%hi%d", idx_local), "1");
            }
            ll_jmp(loop_continue_label[d]);
            return 1; /* rest of the current block is unreachable */
        }
        case STMT_SWITCH: {
            char subjbuf[32];
            char *subj = gen_expr(lt, s->expr, subjbuf, sizeof(subjbuf));
            int subj_t = new_tmp();
            ll_assign(ll_strf("%%t%d", subj_t), 'l', "copy", 1, ll_strf("%s", subj));
            strcat_tmp_free_all_except(subj);

            int n = 0;
            for (CaseClause *c = s->cases; c; c = c->next) n++;
            int *case_labels = malloc(sizeof(int) * (n + 1));
            int lend = new_label();
            int default_idx = -1;

            /* First pass: allocate a label per clause and find the chain of
               comparisons needed to dispatch (case values only). */
            CaseClause *c = s->cases;
            for (int i = 0; i < n; i++, c = c->next) {
                case_labels[i] = new_label();
                if (!c->value) default_idx = i;
            }

            /* Dispatch: chain of compare+jnz, in source order, falling to
               the next comparison on mismatch; default (if any) is the
               final fallback target, otherwise skip straight to end. */
            int is_str_switch = (static_type_of(lt, s->expr) == TYPE_STRING);
            c = s->cases;
            for (int i = 0; i < n; i++, c = c->next) {
                if (!c->value) continue; /* default handled via fallback */
                char valbuf[32];
                char *val = gen_expr(lt, c->value, valbuf, sizeof(valbuf));
                int cmpt = new_tmp();
                if (is_str_switch) {
                    int rtmp = new_tmp();
                    ll_call_begin(ll_strf("%%t%d", rtmp), 'l', "$rapidc_strcmp");
                    ll_call_arg('l', ll_strf("%s", subj));
                    ll_call_arg('l', ll_strf("%s", val));
                    ll_call_end();
                    ll_assign(ll_strf("%%t%d", cmpt), 'l', "ceql", 2, ll_strf("%%t%d", rtmp), ll_strf("0"));
                } else {
                    ll_assign(ll_strf("%%t%d", cmpt), 'l', "ceql", 2, ll_strf("%%t%d", subj_t), ll_strf("%s", val));
                }
                int lnext = new_label();
                ll_jnz(ll_strf("%%t%d", cmpt), case_labels[i], lnext);
                ll_label(lnext);
            }
            if (default_idx != -1) {
                ll_jmp(case_labels[default_idx]);
            } else {
                ll_jmp(lend);
            }

            /* Bodies, in source order, falling through to the next clause's
               body when a case has no `break` (C semantics). */
            c = s->cases;
            int ok_switch = loop_depth_push_ok();
            if (ok_switch) {
                loop_break_label[loop_depth] = lend; /* break exits the switch */
                loop_block_depth[loop_depth] = g_block_depth;
                loop_depth++;
            }
            for (int i = 0; i < n; i++, c = c->next) {
                ll_label(case_labels[i]);
                int term = gen_block(lt, c->body);
                if (!term) {
                    int target = (i + 1 < n) ? case_labels[i + 1] : lend;
                    ll_jmp(target);
                }
            }
            if (ok_switch) loop_depth--;

            ll_label(lend);
            free(case_labels);
            return 0;
        }
    }
    return 0;
}

static void gen_function(Function *f) {
    LocalTable lt;
    memset(&lt, 0, sizeof(lt));
    lt.count = 0;
    lt.cap = 0;

    /* M25: return/param QBE class must match the type (s/d for float/
       double, l for everything else — the historical default). */
    g_cur_ret_type = f->ret_type; /* M43 */
    g_cur_ret_sd = (f->ret_type == TYPE_STRUCT && f->ret_struct_name) ? struct_find(f->ret_struct_name) : NULL;
    char retcls = type_qbe_class(f->ret_type);
    const char *qret = (f->ret_type == TYPE_VOID) ? "" : (retcls == 's') ? "s " : (retcls == 'd') ? "d " : "l ";
    (void)qret;
    {
        char pcls_arr[24];
        const char *pslots[24];
        int np = 0;
        for (Param *p = f->params; p && np < 24; p = p->next) {
            pcls_arr[np] = type_qbe_class(p->type);
            pslots[np] = ll_strf("v_%s", p->name);
            np++;
        }
        ll_func_begin(ll_strf("f_%s", f->name), (f->ret_type == TYPE_VOID) ? 0 : retcls, 1, np, pcls_arr, pslots);
        ll_func_start();
    }
    /* Dar tamsayi parametreleri girişte kanonik degere kirpilir: cagiran
       tarafin (ornegin int 300) degeri int8 parametreye gelince sarmalanir. */
    for (Param *p = f->params; p; p = p->next) {
        const char *nop = int_norm_op(p->type);
        if (nop) ll_assign(ll_strf("%%v_%s", p->name), 'l', ll_strf("%s", nop), 1, ll_strf("%%v_%s", p->name));
    }
    /* Ust duzey struct'larin taban adresi: globalin kendi yeri, bu fonksiyonda
       %gs_<ad> adiyla gorunur (alan erisimi ve atamalar buradan calisir). */
    for (Stmt *g = g_glob_list; g; g = g->next)
        if (g->type == TYPE_STRUCT) ll_assign(ll_strf("%%gs_%s", g->name), 'l', "copy", 1, ll_strf("$g_%s", g->name));
    /* A1: son referans tablosu ve blok yigini bu fonksiyon icin hazirlanir;
       govde, blok yiginindaki en dis blok olarak baslar. */
    lr_count = 0;
    lr_overflow = 0;
    g_auto_ptr_n = 0;
    g_defer_n = 0;
    lr_walk_stmt(f->body);
    ak_check_allocs(f->body);
    g_fn_body = f->body;
    g_stmt_tmp_n = 0;
    g_cur_lt = &lt;
    g_fn_nparams = 0;
    for (Param *p = f->params; p; p = p->next) g_fn_nparams++;
    g_block_depth = 1;
    g_block_stack[0] = f->body;

    /* M36: struct haritasi artik fonksiyon-yerel. semantic.c her govdeyi
       kontrol ederken haritayi doldurup bir sonrakinde temizliyor, yani
       codegen calisirken harita SON fonksiyonun durumunu tasir. Burada bu
       fonksiyonun parametrelerini yeniden kaydediyoruz; yerel `var`'lar
       asagidaki ilk gecisten once yeniden kaydedilir (bkz. asagi). */
    var_struct_map_clear();
    for (Stmt *g = g_glob_list; g; g = g->next) {
        if (g->type == TYPE_STRUCT && g->struct_name) var_struct_map_set(g->name, g->struct_name);
        if (g->type == TYPE_PTR && g->elem_type == TYPE_STRUCT && g->elem_struct_name) var_struct_map_set(g->name, g->elem_struct_name);
        if (g->type == TYPE_SLICE && g->elem_type == TYPE_STRUCT && g->elem_struct_name) var_struct_map_set(g->name, g->elem_struct_name);
        if (g->type == TYPE_STRUCT_LIST && g->elem_struct_name) var_struct_map_set(g->name, g->elem_struct_name);
    }
    for (Param *p = f->params; p; p = p->next) {
        local_add(&lt, p->name, p->type, 0, p->elem_type, p->elem_elem_type, p->elem_elem_elem_type);
        if (lt.count > 0) lt.elem_struct_names[lt.count - 1] = p->elem_struct_name;
        if (p->struct_name) var_struct_map_set(p->name, p->struct_name);
        if (p->type == TYPE_PTR && p->elem_type == TYPE_STRUCT && p->elem_struct_name) var_struct_map_set(p->name, p->elem_struct_name);
        if (p->type == TYPE_SLICE && p->elem_type == TYPE_STRUCT && p->elem_struct_name) var_struct_map_set(p->name, p->elem_struct_name);
        if (p->type == TYPE_STRUCT_LIST && p->elem_struct_name) var_struct_map_set(p->name, p->elem_struct_name);
    }
    if (f->is_lambda && f->lam) {
        LambdaInfo *li = f->lam;
        for (int i = 0; i < li->capture_count; i++) {
            Capture *c = &li->captures[i];
            local_add(&lt, c->name, c->type, 0, c->elem_type, c->elem_elem_type, c->elem_elem_elem_type);
            if (c->name && c->struct_name) var_struct_map_set(c->name, c->struct_name);
            if (c->name && c->type == TYPE_PTR && c->elem_type == TYPE_STRUCT && c->elem_struct_name) var_struct_map_set(c->name, c->elem_struct_name);
            if (c->name && c->type == TYPE_SLICE && c->elem_type == TYPE_STRUCT && c->elem_struct_name) var_struct_map_set(c->name, c->elem_struct_name);
            if (c->name && c->type == TYPE_STRUCT_LIST && c->elem_struct_name) var_struct_map_set(c->name, c->elem_struct_name);
            if (c->name && c->type == TYPE_STRUCT_LIST && c->elem_struct_name && lt.count > 0) lt.elem_struct_names[lt.count - 1] = c->elem_struct_name;
        }
    }

    /* A1: govdesinde degistirilen liste parametresi (push / yeniden atama)
       cagirana ait degildir: giriste bir kopyasi alinir ve bu kopya bize ait
       olur. Degistirilmeyen parametreler odunc kalir (kopya yok). */
    for (Param *p = f->params; p; p = p->next) {
        if (!is_list_type(p->type)) continue;
        int pi = local_find(&lt, p->name);
        if (pi < 0 || !param_mutated(f->body, p->name)) continue;
        int c = new_tmp();
        if (p->type == TYPE_STRUCT_LIST) {
            StructDef *psd2 = p->elem_struct_name ? struct_find(p->elem_struct_name) : NULL;
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_glist_copy"); ll_call_arg('l', ll_strf("%%v_%s", p->name)); ll_call_arg('l', ll_strf("%d", psd2 && psd2->size > 0 ? psd2->size : 8)); ll_call_end(); }
        } else {
            { ll_call_begin(ll_strf("%%t%d", c), 'l', ll_strf("$%s", list_copy_fn(p->type))); ll_call_arg('l', ll_strf("%%v_%s", p->name)); ll_call_end(); }
        }
        ll_assign(ll_strf("%%v_%s", p->name), 'l', "copy", 1, ll_strf("%%t%d", c));
        lt.owned[pi] = 1;
        lt.decl_depth[pi] = 1; /* govde blok derinligi */
    }

    /* A4: atanan string parametresi giriste kopyalanir ve bize ait olur. */
    for (Param *p = f->params; p; p = p->next) {
        if (p->type != TYPE_STRING) continue;
        int pi = local_find(&lt, p->name);
        if (pi < 0 || !param_mutated(f->body, p->name)) continue;
        int c = new_tmp();
        { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_strcat"); ll_call_arg('l', ll_strf("%%v_%s", p->name)); ll_call_arg('l', "0"); ll_call_end(); }
        ll_assign(ll_strf("%%v_%s", p->name), 'l', "copy", 1, ll_strf("%%t%d", c));
        lt.owned[pi] = 1;
        lt.decl_depth[pi] = 1;
    }

    /* A3: yapi parametresinin liste alanlari degistiriliyorsa (alan atamasi ya da
       push(p.f, ...)) giriste derin kopya alinir; cagiranin yapisina dokunulmaz. */
    for (Param *p = f->params; p; p = p->next) {
        if (p->type != TYPE_STRUCT || !p->struct_name) continue;
        StructDef *psd = struct_find(p->struct_name);
        int pi = local_find(&lt, p->name);
        if (!psd || !struct_has_lists(psd) || pi < 0 || !sp_mutated(f->body, p->name)) continue;
        int nb = new_tmp();
        ll_assign(ll_strf("%%t%d", nb), 'l', "alloc8", 1, ll_strf("%d", psd->size > 0 ? psd->size : 8));
        char nbs[32], pv[80];
        snprintf(nbs, sizeof(nbs), "%%t%d", nb);
        snprintf(pv, sizeof(pv), "%%v_%s", p->name);
        emit_struct_copy_into(psd, nbs, pv);
        emit_struct_list_copies(psd, nbs);
        ll_assign(ll_strf("%%v_%s", p->name), 'l', "copy", 1, ll_strf("%s", nbs));
        lt.owned[pi] = 1;
        lt.decl_depth[pi] = 1;
        lt.elem_struct_names[pi] = (char *)p->struct_name;
    }

    /* First pass: collect local variable declarations (including nested
       block/loop declarations) and mark address-taken. */
    collect_locals_stmt(&lt, f->body);
    mark_addr_taken(&lt, f->body);

    /* Lambda: yakalanan degerleri ortam parametresinden (%v___env) yukle. */
    if (f->is_lambda && f->lam) {
        LambdaInfo *li = f->lam;
        if (li->capture_count > 0) lt.has_addr_of = 1;
        for (int i = 0; i < li->capture_count; i++) {
            Capture *c = &li->captures[i];
            int ci = local_find(&lt, c->name);
            if (ci != -1) {
                /* Yakalanan degisken ortam yuvasinda yasar: adres alinmis
                   bir yerel gibi davranir, boylece okuma/yazma ortam
                   uzerinden yapilir ve closure cagrilari arasinda kalici olur. */
                lt.addr_taken[ci] = 1;
            }
            ll_assign(ll_strf("%%v_%s", c->name), 'l', "add", 2, "%v___env", ll_strf("%d", i * 8));
        }
    }

    /* BUG-3 fix: pre-allocate stable stack slots (once) for every
       struct-typed var-decl anywhere in the function, including inside
       loop bodies — see hoist_struct_locals_stmt for why. */
    hoisted_struct_count = 0;
    hoist_struct_locals(f->body);

    /* M66: kapsam yigin kaydi yalnizca adresi alinabilen yerel/alan iceren
       fonksiyonlarda gerekir; diger fonksiyonlarda gereksiz runtime cagrisi
       ve QBE register baskisi olusturmamak icin yayilmaz. */
    g_scope_track = lt.has_addr_of;
    if (g_scope_track) { ll_call_begin(NULL, 0, "$rapidc_scope_enter"); ll_call_end(); }

    /* Second pass: emit code with proper stack allocation for address-taken variables */
    int terminated = 0;
    for (Stmt *s = f->body; s; s = s->next) {
        if (gen_stmt(&lt, s)) {
            terminated = 1;
            break;
        }
    }
    /* A function whose body falls off the end (e.g. a void fn without a
       trailing `return`) still needs its last block to end in a ret —
       otherwise qbe rejects the IL ("last block misses jump"). */
    if (!terminated) {
        emit_all_defers();
        emit_frees_from_depth(&lt, 0, -1);
        emit_scope_leave();
        if (f->ret_type == TYPE_VOID) {
            ll_ret(0, NULL);
        } else if (f->ret_type == TYPE_FLOAT) {
            /* M25: QBE floating constants need the s_/d_ prefix even for a
               plain 0 — "ret 0" would be parsed as an integer literal in an
               `s`-typed function and rejected. */
            ll_ret(0, "s_0");
        } else if (f->ret_type == TYPE_DOUBLE) {
            ll_ret(0, "d_0");
        } else {
            ll_ret(0, "0");
        }
    }
    ll_func_end();
}

/* Resets all codegen global/static state to its initial (pre-main) values,
   so codegen_emit() can be called repeatedly from the same process (e.g. an
   embedding library, LSP, watch-mode or build-server) without state leaking
   or leaking memory between runs. Must run before any other codegen call. */
void codegen_llvm_set_freestanding(int on) { g_freestanding = on; }
void codegen_llvm_set_reclaim(int on) { g_reclaim = on; }

void codegen_llvm_reset(void) {
    /* g_strings[] entries are heap-owned (strdup'd in string_label()); free
       them before forgetting the count, or repeated runs leak one string
       table's worth of memory per call. */
    for (int i = 0; i < g_string_count; i++) {
        free(g_strings[i]);
        g_strings[i] = NULL;
    }

    out = NULL;
    tmp_counter = 0;
    label_counter = 0;
    had_fmt_int = 0;
    had_fmt_uint = 0;
    had_fmt_str = 0;
    had_fmt_byte = 0;
    had_fmt_double = 0;
    g_string_count = 0;
    g_func_count = 0;
    loop_depth = 0;
    g_codegen_error = 0;
    hoisted_struct_count = 0;
    g_cur_ret_type = TYPE_VOID;
    g_cur_ret_sd = NULL;
    g_expr_depth = 0;
}

/* Literal (sabit) baslaticiyi derleme zamaninda degere cevirir. */
static void glob_lit(Expr *e, rc_i64 *iv, double *dv, int *isf, int neg) {
    if (e->kind == EXPR_NEG) { glob_lit(e->arg, iv, dv, isf, !neg); return; }
    if (e->kind == EXPR_FLOAT_LITERAL) { *dv = neg ? -e->fnum : e->fnum; *isf = 1; return; }
    *iv = neg ? -e->num : e->num;
    *isf = 0;
}

/* Ust duzey struct dilimi elemani icin sabit struct literal alanlarini
   bellege yazar (main icinde ayrilan veri bloguna). */
static void emit_global_struct_lit_llvm(StructDef *sd, Expr *lit, const char *base) {
    if (!sd) return;
    emit_struct_zero(sd, base);
    if (!lit || lit->kind != EXPR_STRUCT_LITERAL) return;
    for (Field *f = sd->fields; f; f = f->next) {
        StructLiteralField *sf = NULL;
        for (StructLiteralField *q = lit->struct_fields; q; q = q->next)
            if (strcmp(q->field, f->name) == 0) { sf = q; break; }
        if (!sf) continue;
        if (f->type == TYPE_STRUCT) {
            StructDef *nsd = f->struct_name ? struct_find(f->struct_name) : NULL;
            int x = new_tmp();
            ll_assign(ll_strf("%%t%d", x), 'l', "add", 2, ll_strf("%s", base), ll_strf("%d", f->offset));
            char ab[32];
            snprintf(ab, sizeof(ab), "%%t%d", x);
            emit_global_struct_lit_llvm(nsd, sf->value, ab);
        } else {
            rc_i64 iv = 0; double dv = 0; int isf = 0;
            glob_lit(sf->value, &iv, &dv, &isf, 0);
            char vb[32];
            if (f->type == TYPE_FLOAT) {
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 's', "copy", 1, ll_strf("s_%.9g", isf ? dv : (double)iv));
                snprintf(vb, sizeof(vb), "%%t%d", t);
            } else if (f->type == TYPE_DOUBLE) {
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'd', "copy", 1, ll_strf("d_%.17g", isf ? dv : (double)iv));
                snprintf(vb, sizeof(vb), "%%t%d", t);
            } else {
                int t = new_tmp();
                ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, LL_STRF_I64(iv));
                snprintf(vb, sizeof(vb), "%%t%d", t);
            }
            emit_store_typed(base, f->offset, f->type, vb);
        }
    }
}

/* Ust duzey degiskenlerin .data karsiliklari (baslaticisiz olanlar sifir). */
static void emit_globals_data(Program *prog) {
    for (Stmt *s = prog->globals; s; s = s->next) {
        rc_i64 iv = 0; double dv = 0; int isf = 0;
        if (s->expr) glob_lit(s->expr, &iv, &dv, &isf, 0);
        if (s->type == TYPE_STRUCT) {
            StructDef *sd = s->struct_name ? struct_find(s->struct_name) : NULL;
            if (!sd) { g_codegen_error = 1; continue; }
            if (!s->expr || s->expr->kind != EXPR_STRUCT_LITERAL) {
                ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
                ll_gzero(sd->size > 0 ? sd->size : 8);
                ll_gend();
                continue;
            }
            ll_gbegin(ll_strf("g_%s", s->name), sd->align > 0 ? sd->align : 8, 0);
            int bad = 0;
            rc_i64 cur = 0;
            for (Field *f = sd->fields; f; f = f->next) {
                StructLiteralField *sf = NULL;
                for (StructLiteralField *q = s->expr->struct_fields; q; q = q->next)
                    if (strcmp(q->field, f->name) == 0) sf = q;
                rc_i64 fiv = 0; double fdv = 0; int fisf = 0;
                if (sf) glob_lit(sf->value, &fiv, &fdv, &fisf, 0);
                if (f->type == TYPE_STRUCT) {
                    fprintf(stderr, "rapidc: top-level struct '%s': field '%s' type is not supported in an initializer\n", s->name, f->name);
                    g_codegen_error = 1;
                    bad = 1;
                    break;
                }
                if (f->offset > cur) ll_gzero(f->offset - cur);
                if (f->type == TYPE_STRING || is_list_type(f->type)) {
                    ll_gint(64, 0);
                    cur = f->offset + 8;
                    continue;
                }
                int fsz = type_prim_size(f->type);
                if (f->type == TYPE_FLOAT) ll_gfloat(fisf ? fdv : (double)fiv);
                else if (f->type == TYPE_DOUBLE) ll_gdouble(fisf ? fdv : (double)fiv);
                else if (fsz == 1) ll_gint(8, fiv);
                else if (fsz == 2) ll_gint(16, fiv);
                else if (fsz == 4) ll_gint(32, fiv);
                else ll_gint(64, fiv);
                cur = f->offset + fsz;
            }
            if (!bad && sd->size > cur) ll_gzero(sd->size - cur);
            ll_gend();
        } else if ((s->type == TYPE_INT_LIST || s->type == TYPE_INT32_LIST || s->type == TYPE_INT64_LIST || s->type == TYPE_UINT8_LIST) && s->expr && s->expr->kind == EXPR_ARRAY_LITERAL && s->expr->elem_count > 0) {
            ll_gbegin(ll_strf("glel_%s", s->name), 8, 0);
            for (ExprList *x = s->expr->elements; x; x = x->next) {
                rc_i64 xiv = 0; double xdv = 0; int xisf = 0;
                glob_lit(x->expr, &xiv, &xdv, &xisf, 0);
                ll_gint(64, xiv);
            }
            ll_gend();
            ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
            ll_gint(64, 0);
            ll_gend();
        } else if (s->type == TYPE_SLICE) {
            ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
            ll_gint(64, 0);
            ll_gend();
        } else if (s->type == TYPE_STRING || is_list_type(s->type)) {
            ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
            ll_gint(64, 0);
            ll_gend();
        } else if (s->type == TYPE_FLOAT) {
            ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
            ll_gfloat(isf ? dv : (double)iv);
            ll_gend();
        } else if (s->type == TYPE_DOUBLE) {
            ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
            ll_gdouble(isf ? dv : (double)iv);
            ll_gend();
        } else {
            ll_gbegin(ll_strf("g_%s", s->name), 8, 0);
            ll_gint(64, iv);
            ll_gend();
        }
    }
}

/* M69: bir fonksiyonun govdesi tam olarak
   `return rapidc_list_len(p);` veya `return rapidc_blist_len(p);` mi?
   Oyleyse cagri yerinde baslik uzunlugunu yuklemek (loadl) ayni anlama
   gelir ve iki katmanli cagri (len__ovN -> rapidc_*_len) kalkar. Yalnizca
   govde gercekten bu tek satirsa eslesir; kullanici tanimli farkli len
   govdeleri etkilenmez. */
static int detect_inline_len_function(Function *f) {
    if (!f || f->is_extern || f->param_count != 1 || !f->params || !f->body) return 0;
    if (!f->name) return 0;
    if (strncmp(f->name, "len", 3) != 0) return 0;
    if (f->name[3] != '\0' && strncmp(f->name + 3, "__ov", 4) != 0) return 0;
    if (f->ret_type != TYPE_INT) return 0;
    Stmt *s = f->body;
    if (!s || s->next || s->kind != STMT_RETURN || !s->expr) return 0;
    Expr *e = s->expr;
    if (e->kind != EXPR_CALL || !e->name) return 0;
    int kind = 0;
    if (strcmp(e->name, "rapidc_list_len") == 0 ||
        strcmp(e->name, "rapidc_blist_len") == 0 ||
        strcmp(e->name, "rapidc_list_len_float") == 0 ||
        strcmp(e->name, "rapidc_list_len_double") == 0 ||
        strcmp(e->name, "rapidc_list_len_string") == 0) kind = 1;
    else if (strncmp(e->name, "rapidc_slice_len_", 17) == 0) kind = 2;
    else if (strcmp(e->name, "rapidc_strlen") == 0) kind = 3;
    if (!kind) return 0;
    if (!e->args || e->args->next) return 0;
    Expr *a = e->args->expr;
    if (!a || a->kind != EXPR_IDENT || !a->name) return 0;
    if (!f->params->name || strcmp(a->name, f->params->name) != 0) return 0;
    return kind;
}

/* M77: bir liste literalinin ogelerinden global/macro init icin liste kurar;
   sonuc basligin temp numarasini dondurur. */
static int emit_global_list_from_literal(TypeKind ltype, const char *esn, ExprList *el, int n) {
    (void)n;
    int hdr = new_tmp();
    if (ltype == TYPE_BYTE_LIST || ltype == TYPE_BOOL_LIST) {
        { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_blist_new"); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_end(); }
    } else if (ltype == TYPE_STRING_LIST) {
        { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_slist_new"); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_end(); }
    } else if (ltype == TYPE_STRUCT_LIST) {
        StructDef *sd = esn ? struct_find(esn) : NULL;
        { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_glist_new"); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_arg('l', ll_strf("%d", sd && sd->size > 0 ? sd->size : 8)); ll_call_end(); }
    } else {
        { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_list_new"); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_end(); }
    }
    for (ExprList *x = el; x; x = x->next) {
        int nh = new_tmp();
        if (ltype == TYPE_STRING_LIST) {
            int si = string_intern(x->expr->str ? x->expr->str : "");
            { ll_call_begin(ll_strf("%%t%d", nh), 'l', "$rapidc_slist_push"); ll_call_arg('l', ll_strf("%%t%d", hdr)); ll_call_arg('l', ll_strf("$str%d", si)); ll_call_end(); }
        } else if (ltype == TYPE_FLOAT_LIST || ltype == TYPE_DOUBLE_LIST) {
            rc_i64 iv = 0; double dv = 0; int isf = 0;
            glob_lit(x->expr, &iv, &dv, &isf, 0);
            int valt = new_tmp();
            if (ltype == TYPE_FLOAT_LIST) {
                ll_assign(ll_strf("%%t%d", valt), 's', "copy", 1, ll_strf("s_%.9g", isf ? dv : (double)iv));
                { ll_call_begin(ll_strf("%%t%d", nh), 'l', "$rapidc_flist_push"); ll_call_arg('l', ll_strf("%%t%d", hdr)); ll_call_arg('s', ll_strf("%%t%d", valt)); ll_call_end(); }
            } else {
                ll_assign(ll_strf("%%t%d", valt), 'd', "copy", 1, ll_strf("d_%.17g", isf ? dv : (double)iv));
                { ll_call_begin(ll_strf("%%t%d", nh), 'l', "$rapidc_dlist_push"); ll_call_arg('l', ll_strf("%%t%d", hdr)); ll_call_arg('d', ll_strf("%%t%d", valt)); ll_call_end(); }
            }
        } else if (ltype == TYPE_STRUCT_LIST) {
            StructDef *sd = esn ? struct_find(esn) : NULL;
            int esz = sd && sd->size > 0 ? sd->size : 8;
            int st = new_tmp();
            ll_assign(ll_strf("%%t%d", st), 'l', "alloc8", 1, ll_strf("%d", esz));
            char adb[32];
            snprintf(adb, sizeof(adb), "%%t%d", st);
            emit_global_struct_lit_llvm(sd, x->expr, adb);
            { ll_call_begin(ll_strf("%%t%d", nh), 'l', "$rapidc_glist_push"); ll_call_arg('l', ll_strf("%%t%d", hdr)); ll_call_arg('l', ll_strf("%%t%d", st)); ll_call_arg('l', ll_strf("%d", esz)); ll_call_end(); }
        } else {
            rc_i64 iv = 0; double dv = 0; int isf = 0;
            glob_lit(x->expr, &iv, &dv, &isf, 0);
            int valt = new_tmp();
            ll_assign(ll_strf("%%t%d", valt), 'l', "copy", 1, LL_STRF_I64(iv));
            const char *fn = (ltype == TYPE_BYTE_LIST || ltype == TYPE_BOOL_LIST) ? "$rapidc_blist_push" : "$rapidc_list_push";
            { ll_call_begin(ll_strf("%%t%d", nh), 'l', ll_strf("%s", fn)); ll_call_arg('l', ll_strf("%%t%d", hdr)); ll_call_arg('l', ll_strf("%%t%d", valt)); ll_call_end(); }
        }
        hdr = nh;
    }
    return hdr;
}

int codegen_emit_llvm(Program *prog, const char *out_path) {
    codegen_llvm_reset();
    g_glob_list = prog->globals;

    for (Function *f = prog->functions; f; f = f->next) {
        if (g_func_count >= g_funcs_cap) {
            int nc = g_funcs_cap ? g_funcs_cap*2 : 256;
            g_funcs = realloc(g_funcs, nc*sizeof(FuncInfo*));
            g_funcs_cap = nc;
        }
        g_funcs[g_func_count] = calloc(1, sizeof(FuncInfo));
        FuncInfo *fi = g_funcs[g_func_count++];
        fi->name = f->name;
        fi->ret_type = f->ret_type;
        fi->ret_elem_type = f->ret_elem_type; /* M26 */
        fi->ret_elem_elem_type = f->ret_elem_elem_type; /* M32 */
        fi->ret_elem_elem_type = f->ret_elem_elem_type;
        fi->ret_elem_elem_elem_type = f->ret_elem_elem_elem_type;
        fi->ret_elem_struct_name = f->ret_elem_struct_name;
        fi->param_count = f->param_count;
        fi->is_extern = f->is_extern;     /* M27 */
        fi->is_variadic = f->is_variadic; /* M27 */
        fi->inline_len = detect_inline_len_function(f);
    }
    for (Function *f = prog->lambdas; f; f = f->next) {
        if (g_func_count >= g_funcs_cap) {
            int nc = g_funcs_cap ? g_funcs_cap*2 : 256;
            g_funcs = realloc(g_funcs, nc*sizeof(FuncInfo*));
            g_funcs_cap = nc;
        }
        g_funcs[g_func_count] = calloc(1, sizeof(FuncInfo));
        FuncInfo *fi = g_funcs[g_func_count++];
        fi->name = f->name;
        fi->ret_type = f->ret_type;
        fi->ret_elem_type = f->ret_elem_type;
        fi->ret_elem_elem_type = f->ret_elem_elem_type;
        fi->ret_elem_elem_elem_type = f->ret_elem_elem_elem_type;
        fi->param_count = f->param_count;
        fi->is_extern = 0;
        fi->is_variadic = 0;
    }

    for (Function *f = prog->functions; f; f = f->next)
        if (!f->is_extern) ll_register_func(ll_strf("f_%s", f->name), type_qbe_class(f->ret_type), 0, NULL);
    for (Function *f = prog->lambdas; f; f = f->next)
        ll_register_func(ll_strf("f_%s", f->name), type_qbe_class(f->ret_type), 0, NULL);
    for (Function *f = prog->functions; f; f = f->next) {
        /* M27: extern functions have no body — nothing to emit, they're
           resolved at link time against libc (or whatever the linker sees). */
        if (f->is_extern) continue;
        gen_function(f);
    }
    for (Function *f = prog->lambdas; f; f = f->next) gen_function(f);
    /* Fonksiyon degerleri icin ince gecisler: (ortam, args...) -> f(args...).
       M69: yalnizca adresi alinan fonksiyonlar icin uretilir; aksi halde her
       fonksiyona referans verilir ve --gc-sections kullanilmayan std
       fonksiyonlarini atamaz. */
    for (Function *f = prog->functions; f; f = f->next) {
        FuncInfo *cfi = func_info_find(f->name);
        if (!cfi || !cfi->addr_taken) continue;
        char retcls = type_qbe_class(f->ret_type);
        {
            char pcls_arr[24];
            const char *pslots[24];
            int np = 0;
            pcls_arr[np] = 'l'; pslots[np] = "__env"; np++;
            for (Param *p = f->params; p && np < 24; p = p->next) {
                pcls_arr[np] = type_qbe_class(p->type);
                pslots[np] = ll_strf("v_%s", p->name);
                np++;
            }
            ll_func_begin(ll_strf("f_%s__clos", f->name), (f->ret_type == TYPE_VOID) ? 0 : retcls, 0, np, pcls_arr, pslots);
            ll_func_start();
        }
        int t = new_tmp();
        const char *sym = f->is_extern ? "$" : "$f_";
        int is_void_ret = (f->ret_type == TYPE_VOID);
        ll_call_begin(is_void_ret ? NULL : ll_strf("%%t%d", t),
                      is_void_ret ? 0 : retcls,
                      ll_strf("%s%s", sym, f->name));
        for (Param *p = f->params; p; p = p->next)
            ll_call_arg(type_qbe_class(p->type), ll_strf("%%v_%s", p->name));
        ll_call_end();
        if (is_void_ret) ll_ret(0, NULL);
        else ll_ret(0, ll_strf("%%t%d", t));
        ll_func_end();
    }

    /* Real process entry point: every user function is emitted as $f_<name>
       (so user code can freely call a function named e.g. "main" as a value
       without colliding with C's `main`); this wrapper is the actual `main`
       the linker looks for, and just forwards to $f_main. */
    /* Hosted: argc/argv runtime'a aktarilir (std/sys.rapid: argc(), argv(i)).
       Freestanding: _start argumansiz main cagirir, bu yuzden imza degismez. */
    if (g_freestanding) {
        ll_func_begin("main", 'w', 1, 0, NULL, NULL);
        ll_func_start();
    } else {
        char mpcls[2] = {'w', 'l'};
        const char *mpslots[2] = {"argc", "argv"};
        ll_func_begin("main", 'w', 1, 2, mpcls, mpslots);
        ll_func_start();
        { ll_call_begin(NULL, 0, "$rapidc_set_args"); ll_call_arg('w', "%argc"); ll_call_arg('l', "%argv"); ll_call_end(); }
    }
    if (g_reclaim && !g_freestanding) { ll_call_begin(NULL, 0, "$rapidc_set_reclaim"); ll_call_arg('l', "1"); ll_call_end(); }
    /* String globaller: her biri bagimsiz (heap) bir kopyayla baslar; boylece
       sonraki atamada eski deger guvenle serbest birakilabilir. */
    for (Stmt *g = prog->globals; g; g = g->next) {
        int c = new_tmp();
        if (g->type == TYPE_STRING) {
            int idx = string_intern(g->expr ? g->expr->str : "");
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_strdup_nn"); ll_call_arg('l', ll_strf("$str%d", idx)); ll_call_end(); }
        } else if (g->type == TYPE_STRUCT) {
            StructDef *gsd = g->struct_name ? struct_find(g->struct_name) : NULL;
            if (!gsd || !struct_has_lists(gsd)) continue;
            int base = new_tmp();
            ll_assign(ll_strf("%%t%d", base), 'l', "copy", 1, ll_strf("$g_%s", g->name));
            char bbuf[32];
            snprintf(bbuf, sizeof(bbuf), "%%t%d", base);
            for (Field *f = gsd->fields; f; f = f->next) {
                StructLiteralField *sf = NULL;
                if (g->expr && g->expr->kind == EXPR_STRUCT_LITERAL)
                    for (StructLiteralField *q = g->expr->struct_fields; q; q = q->next)
                        if (strcmp(q->field, f->name) == 0) sf = q;
                if (f->type == TYPE_STRING) {
                    const char *sv = (sf && sf->value && sf->value->kind == EXPR_STRING_LITERAL) ? sf->value->str : "";
                    int si = string_intern(sv);
                    int t = new_tmp();
                    { ll_call_begin(ll_strf("%%t%d", t), 'l', "$rapidc_strdup_nn"); ll_call_arg('l', ll_strf("$str%d", si)); ll_call_end(); }
                    emit_store_typed(bbuf, f->offset, TYPE_STRING, ll_strf("%%t%d", t));
                } else if (is_list_type(f->type)) {
                    ExprList *el = (sf && sf->value && sf->value->kind == EXPR_ARRAY_LITERAL) ? sf->value->elements : NULL;
                    int hdr = emit_global_list_from_literal(f->type, f->elem_struct_name, el, 0);
                    emit_store_typed(bbuf, f->offset, f->type, ll_strf("%%t%d", hdr));
                }
            }
            continue;
        } else if (g->type == TYPE_FLOAT_LIST || g->type == TYPE_DOUBLE_LIST || g->type == TYPE_STRING_LIST || g->type == TYPE_STRUCT_LIST) {
            ExprList *el = NULL;
            if (g->expr && g->expr->kind == EXPR_ARRAY_LITERAL) el = g->expr->elements;
            int hdr = emit_global_list_from_literal(g->type, g->elem_struct_name, el, 0);
            ll_store("storel", ll_strf("%%t%d", hdr), ll_strf("$g_%s", g->name));
            continue;
        } else if ((g->type == TYPE_INT_LIST || g->type == TYPE_INT32_LIST || g->type == TYPE_INT64_LIST || g->type == TYPE_UINT8_LIST) && g->expr && g->expr->kind == EXPR_ARRAY_LITERAL && g->expr->elem_count > 0) {
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_list_new"); ll_call_arg('l', ll_strf("$glel_%s", g->name)); ll_call_arg('l', ll_strf("%d", g->expr->elem_count)); ll_call_end(); }
        } else if (g->type == TYPE_INT_LIST || g->type == TYPE_INT32_LIST || g->type == TYPE_INT64_LIST || g->type == TYPE_UINT8_LIST) {
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_list_new"); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_end(); }
        } else if (g->type == TYPE_BYTE_LIST || g->type == TYPE_BOOL_LIST) {
            { ll_call_begin(ll_strf("%%t%d", c), 'l', "$rapidc_blist_new"); ll_call_arg('l', "0"); ll_call_arg('l', "0"); ll_call_end(); }
        } else if (g->type == TYPE_SLICE) {
            StructDef *sd = g->elem_struct_name ? struct_find(g->elem_struct_name) : NULL;
            TypeKind elemk = g->elem_type;
            int esz = (elemk == TYPE_STRUCT && sd && sd->size > 0) ? sd->size : type_size(elemk);
            if (esz <= 0) esz = 8;
            int n = (g->expr && g->expr->kind == EXPR_ARRAY_LITERAL) ? g->expr->elem_count : 0;
            int data = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", data), 'l', "$rapidc_slice_data_alloc"); ll_call_arg('l', ll_strf("%d", n > 0 ? n * esz : 8)); ll_call_end(); }
            int i = 0;
            ExprList *el = (g->expr && g->expr->kind == EXPR_ARRAY_LITERAL) ? g->expr->elements : NULL;
            for (; el; el = el->next, i++) {
                if (elemk == TYPE_STRUCT) {
                    int addr;
                    if (i == 0) addr = data;
                    else { addr = new_tmp(); ll_assign(ll_strf("%%t%d", addr), 'l', "add", 2, ll_strf("%%t%d", data), ll_strf("%d", i * esz)); }
                    char ab[32];
                    snprintf(ab, sizeof(ab), "%%t%d", addr);
                    emit_global_struct_lit_llvm(sd, el->expr, ab);
                } else if (elemk == TYPE_STRING) {
                    int idx = string_intern(el->expr->str ? el->expr->str : "");
                    int t = new_tmp();
                    ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, ll_strf("$str%d", idx));
                    emit_store_typed(ll_strf("%%t%d", data), i * esz, TYPE_STRING, ll_strf("%%t%d", t));
                } else {
                    rc_i64 iv = 0; double dv = 0; int isf = 0;
                    glob_lit(el->expr, &iv, &dv, &isf, 0);
                    char vb[32];
                    if (elemk == TYPE_FLOAT) {
                        int t = new_tmp();
                        ll_assign(ll_strf("%%t%d", t), 's', "copy", 1, ll_strf("s_%.9g", isf ? dv : (double)iv));
                        snprintf(vb, sizeof(vb), "%%t%d", t);
                    } else if (elemk == TYPE_DOUBLE) {
                        int t = new_tmp();
                        ll_assign(ll_strf("%%t%d", t), 'd', "copy", 1, ll_strf("d_%.17g", isf ? dv : (double)iv));
                        snprintf(vb, sizeof(vb), "%%t%d", t);
                    } else {
                        int t = new_tmp();
                        ll_assign(ll_strf("%%t%d", t), 'l', "copy", 1, LL_STRF_I64(iv));
                        snprintf(vb, sizeof(vb), "%%t%d", t);
                    }
                    emit_store_typed(ll_strf("%%t%d", data), i * esz, elemk, vb);
                }
            }
            int hdr = new_tmp();
            { ll_call_begin(ll_strf("%%t%d", hdr), 'l', "$rapidc_slice_alloc"); ll_call_arg('l', ll_strf("%%t%d", data)); ll_call_arg('l', ll_strf("%d", n)); ll_call_arg('l', "1"); ll_call_end(); }
            ll_store("storel", ll_strf("%%t%d", hdr), ll_strf("$g_%s", g->name));
            continue;
        } else {
            continue;
        }
        ll_store("storel", ll_strf("%%t%d", c), ll_strf("$g_%s", g->name));
    }
    { ll_call_begin(NULL, 0, "$f_main"); ll_call_end(); }
    { ll_call_begin(NULL, 0, "$rapidc_mem_shutdown"); ll_call_end(); }
    ll_ret(0, "0");
    ll_func_end();

    if (had_fmt_uint) { ll_gbegin("fmt_uint", 1, 0); ll_gbytes("%llu\n", (int)strlen("%llu\n"), 1); ll_gend(); }
    if (had_fmt_int)  { ll_gbegin("fmt_int", 1, 0);  ll_gbytes("%lld\n", (int)strlen("%lld\n"), 1); ll_gend(); }
    if (had_fmt_str)  { ll_gbegin("fmt_str", 1, 0);  ll_gbytes("%s\n", (int)strlen("%s\n"), 1); ll_gend(); }
    if (had_fmt_byte) { ll_gbegin("fmt_byte", 1, 0); ll_gbytes("%c\n", (int)strlen("%c\n"), 1); ll_gend(); }
    if (had_fmt_double) { ll_gbegin("fmt_double", 1, 0); ll_gbytes("%g\n", (int)strlen("%g\n"), 1); ll_gend(); }
    emit_globals_data(prog);
    /* M43: hata adi tablosu (rapidc_errname icin). Kod 1 = Unknown her zaman var. */
    {
        int n = error_count();
        for (int i = 1; i <= n; i++) {
            const char *en = error_name_of(i);
            ll_gbegin(ll_strf("rapid_en%d", i), 1, 0);
            ll_gbytes(en, (int)strlen(en), 1);
            ll_gend();
        }
        ll_gbegin("rapid_errcount", 8, 1);
        ll_gint(64, n);
        ll_gend();
        ll_gbegin("rapid_errnames", 8, 1);
        ll_gptr_zero();
        for (int i = 1; i <= n; i++) ll_gsym(ll_strf("rapid_en%d", i));
        ll_gend();
    }
    for (int i = 0; i < g_string_count; i++) {
        const char *ss = g_strings[i];
        ll_gbegin(ll_strf("str%d", i), 1, 0);
        ll_gbytes(ss, (int)strlen(ss), 1);
        ll_gend();
    }

    ll_finish(out_path);
    return g_codegen_error ? 0 : 1;
}
