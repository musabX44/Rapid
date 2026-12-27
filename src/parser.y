%{
#include "ast.h"
#include <stdio.h>
#include <string.h>
#include "diag.h" /* Rust-tarzi ayrintili tani ciktisi; bkz. yyerror() */

int yylex(void);
void yyerror(const char *msg);
extern int yylineno;
extern const char *g_src_file;
static int g_syntax_error_count = 0;
static int g_fn_fallible = 0, g_fail_saved = 0; /* M43 */

/* M8: source name of the most recently parsed `type` when it was a
   user-defined struct/enum identifier (NULL for builtin types). The var/const
   declaration actions read it right after their type is reduced to remember
   which struct a variable belongs to. */
static char *g_last_type_name = NULL;

/* M26: pointee type of the most recently parsed `type` when it was a
   pointer (`type STAR`). TYPE_VOID when the most recent type was not a
   pointer (mirrors g_last_type_name's NULL-when-not-applicable convention).
   Consumed the same way g_last_type_name is: immediately after a `type` is
   reduced, by whichever grammar action needs to stash it onto the AST node
   it just built (var/const decl, param, field, function return type). */
static TypeKind g_last_elem_type = TYPE_VOID;

/* M32: pointee-of-the-pointee of the most recently parsed `type` when it
   was a pointer-to-pointer (`base_type STAR STAR`). TYPE_VOID whenever
   g_last_elem_type != TYPE_PTR (mirrors g_last_elem_type's own
   not-applicable convention). Same stash-then-consume convention as
   g_last_type_name/g_last_elem_type. */
static TypeKind g_last_elem_elem_type = TYPE_VOID;
static TypeKind g_last_elem_elem_elem_type = TYPE_VOID;
/* S* tipinde pointee struct adi (elem_type == TYPE_STRUCT iken). Tip kurallari
   bunu, g_last_type_name'den ayri bir kanal olarak doldurur. */
static char *g_last_elem_struct_name = NULL;

/* Su an ayristirilan fonksiyonun tip parametreleri (NULL = jenerik degil).
   base_type IDENT kurali bu listede bir ad gorurse onu bir yer tutucu olarak
   kaydeder (TYPE_STRUCT, struct_name = ad); semantic orneklendirmede bunu
   somut tipe cevirir. */
static Param *g_cur_tparams = NULL;


/* Ifade/deyim dugumlerine ilk token konumunu (@1) yazar. Satir, yylineno'dan
   (dugumun olusturuldugu andaki lookahead'in satiri olabilir) daha dogru
   oldugu icin buradan alinir; sutun ise yalnizca diag icin tutulur. */
/* cheader.c: `header "x.h";` -- C prototiplerinden extern fn listesi. */
Function *cheader_load(const char *path, const char *source_file, char *err, size_t errsz);
Function *cheader_append(Function *a, Function *b);

/* lexer.l: acik '{' yigini ve bir onceki anlamli token (hata ipuclari icin). */
int lex_unclosed_brace(const char **file, int *line);
void lex_prev_sig_token(int *line, int *endcol);

static void expr_setpos(Expr *e, int first_line, int first_col) {
    if (!e) return;
    if (first_line > 0) e->line = first_line;
    e->col = first_col;
}
static void stmt_setpos(Stmt *s, int first_line, int first_col) {
    if (!s) return;
    if (first_line > 0) s->line = first_line;
    s->col = first_col;
}

/* ---- jenerik struct (monomorfizasyon) ----
   struct Box<T> {...} bir sablon olarak kaydedilir. Box<int> gibi her somut
   kullanim bir istek olur; program ayristirildiktan sonra her istek, alanlari
   somut tipe cevrilmis bir StructDef olarak uretilir (adi Box__int). */
typedef struct GenTmpl {
    char *name;
    Param *tparams;
    Field *fields;
    struct GenTmpl *next;
} GenTmpl;
typedef struct GenReq {
    char *mangled;
    GenTmpl *t;
    Param *args;
    struct GenReq *next;
} GenReq;
static GenTmpl *g_gen_tmpls = NULL;

/* Turbofish literal'i (Box::<int> {...}) tip argumanlarini ayristirirken tip
   globallerini ezer; bildirimin struct adi (ve diger tip durumu) literal
   bitince geri yuklenmeli. Yigin: ic ice literal'ler icin. */
typedef struct GenSave { char *tn; TypeKind et, eet, eeet; char *esn; } GenSave;
static GenSave g_gen_saves[32];
static int g_gen_save_n = 0;
static void gen_save_globals(void) {
    if (g_gen_save_n < 32) {
        g_gen_saves[g_gen_save_n].tn = g_last_type_name;
        g_gen_saves[g_gen_save_n].et = g_last_elem_type;
        g_gen_saves[g_gen_save_n].eet = g_last_elem_elem_type;
        g_gen_saves[g_gen_save_n].eeet = g_last_elem_elem_elem_type;
        g_gen_saves[g_gen_save_n].esn = g_last_elem_struct_name;
    }
    g_gen_save_n++;
}
static void gen_restore_globals(void) {
    if (g_gen_save_n <= 0) return;
    g_gen_save_n--;
    if (g_gen_save_n < 32) {
        g_last_type_name = g_gen_saves[g_gen_save_n].tn;
        g_last_elem_type = g_gen_saves[g_gen_save_n].et;
        g_last_elem_elem_type = g_gen_saves[g_gen_save_n].eet;
        g_last_elem_elem_elem_type = g_gen_saves[g_gen_save_n].eeet;
        g_last_elem_struct_name = g_gen_saves[g_gen_save_n].esn;
    }
}
static GenReq *g_gen_reqs = NULL, *g_gen_reqs_tail = NULL;

static GenTmpl *gen_tmpl_find(const char *name) {
    for (GenTmpl *t = g_gen_tmpls; t; t = t->next)
        if (strcmp(t->name, name) == 0) return t;
    return NULL;
}

static const char *gen_tag(Param *a) {
    switch (a->type) {
        case TYPE_STRUCT:
        case TYPE_ENUM: return a->struct_name ? a->struct_name : "x";
        case TYPE_INT_LIST: return "list_int";
        case TYPE_BYTE_LIST: return "list_byte";
        default: return type_kind_name(a->type);
    }
}

/* Box<int> kullanimini (ad + tip argumanlari) somut struct adina cevirir ve
   istegi kaydeder. Ayni somut kullanim tekrar kaydedilmez. */
static char *gen_request_name(const char *name, Param *args) {
    GenTmpl *t = gen_tmpl_find(name);
    if (!t) {
        yyerror("unknown generic struct");
        return strdup(name);
    }
    int nargs = 0, ntp = 0;
    for (Param *a = args; a; a = a->next) nargs++;
    for (Param *p = t->tparams; p; p = p->next) ntp++;
    if (nargs != ntp) {
        yyerror("wrong number of type arguments for generic struct");
        return strdup(name);
    }
    size_t cap = strlen(name) + 1;
    for (Param *a = args; a; a = a->next) cap += strlen(gen_tag(a)) + 2;
    char *m = malloc(cap);
    strcpy(m, name);
    for (Param *a = args; a; a = a->next) {
        strcat(m, "__");
        strcat(m, gen_tag(a));
    }
    for (GenReq *r = g_gen_reqs; r; r = r->next)
        if (strcmp(r->mangled, m) == 0) return m;
    GenReq *r = calloc(1, sizeof(GenReq));
    r->mangled = strdup(m);
    r->t = t;
    r->args = args;
    if (g_gen_reqs_tail) g_gen_reqs_tail->next = r; else g_gen_reqs = r;
    g_gen_reqs_tail = r;
    return m;
}

/* Istekleri sirayla somut yapilara donusturur. Ic ice kullanimlar (Box<Box<int>>)
   once kaydedildigi icin once tanimlanir; struct_def_new bunu bekler. */
static void gen_process_all(void) {
    for (GenReq *r = g_gen_reqs; r; r = r->next) {
        if (struct_find(r->mangled)) continue;
        Field *head = NULL, *tail = NULL;
        for (Field *f = r->t->fields; f; f = f->next) {
            Field *n = calloc(1, sizeof(Field));
            *n = *f;
            n->next = NULL;
            if (f->type == TYPE_STRUCT && f->struct_name) {
                Param *a = r->args;
                for (Param *p = r->t->tparams; p && a; p = p->next, a = a->next) {
                    if (strcmp(p->name, f->struct_name) == 0) {
                        n->type = a->type;
                        n->struct_name = (a->type == TYPE_STRUCT || a->type == TYPE_ENUM)
                                             ? a->struct_name : NULL;
                        break;
                    }
                }
            }
            if (tail) tail->next = n; else head = n;
            tail = n;
        }
        struct_def_new(strdup(r->mangled), head);
    }
}

/* struct tanimi bitti: sablon ise kaydedilir, degilse hemen tanimlanir. */
static void gen_struct_finish(char *name, Field *fields) {
    if (g_cur_tparams) {
        GenTmpl *t = calloc(1, sizeof(GenTmpl));
        t->name = name;
        t->tparams = g_cur_tparams;
        t->fields = fields;
        t->next = g_gen_tmpls;
        g_gen_tmpls = t;
    } else {
        struct_def_new(name, fields);
    }
    g_cur_tparams = NULL;
}

static int tparam_is(const char *name) {
    for (Param *p = g_cur_tparams; p; p = p->next)
        if (strcmp(p->name, name) == 0) return 1;
    return 0;
}

/* Fonksiyon kurali bittiginde cagrilir: tip parametrelerini fonksiyona
   baglar ve durumu sifirlar (sonraki struct/fonksiyon tanimlari etkilenmesin). */
static Function *fn_done(Function *f) {
    if (g_cur_tparams) {
        f->tparams = g_cur_tparams;
    }
    g_cur_tparams = NULL;
    return f;
}

/* sizeof(T) bir tip ayristirir; bu tip kurali g_last_* globallerini ezer. Bu
   globaller, sizeof'tan once reduce edilmis bir `var x: T* = ...;` tip bilgisini
   tasiyor olabilir, bu yuzden sizeof'un tipi okunmadan once kaydedilip sonra
   geri yuklenir. Bir tip ifade icermez, dolayisiyla bu kayit tek seviyelidir. */
static char *sv_type_name = NULL;
static TypeKind sv_elem_type = TYPE_VOID, sv_elem_elem_type = TYPE_VOID, sv_elem_elem_elem_type = TYPE_VOID;
static char *sv_elem_struct_name = NULL;
static void sizeof_save_globals(void) {
    sv_type_name = g_last_type_name;
    sv_elem_type = g_last_elem_type;
    sv_elem_elem_type = g_last_elem_elem_type;
    sv_elem_elem_elem_type = g_last_elem_elem_elem_type;
    sv_elem_struct_name = g_last_elem_struct_name;
}
static void sizeof_restore_globals(void) {
    g_last_type_name = sv_type_name;
    g_last_elem_type = sv_elem_type;
    g_last_elem_elem_type = sv_elem_elem_type;
    g_last_elem_elem_elem_type = sv_elem_elem_elem_type;
    g_last_elem_struct_name = sv_elem_struct_name;
}

/* M40: en son parse edilen `fn(...): R` tipinin imzasi (TYPE_FN degilse anlamsiz;
   tuketen taraf yalniz tip TYPE_FN iken okur). */
static FnType *g_last_fn_type = NULL;

/* M27: set while reducing extern_param_list_opt when the param list ended
   in a trailing `, ...` (e.g. `extern fn printf(fmt: string, ...): int;`).
   Consumed immediately by the extern_decl action, same stash-then-consume
   convention as g_last_type_name/g_last_elem_type above. */
static int g_last_is_variadic = 0;

/* Compound-assignment desugaring helpers: `x OP= e` -> `x = x OP e`, etc.
   for the IDENT / IDENT[expr] / expr.IDENT target shapes. Kept as macros
   (not functions) since each needs the surrounding rule's own $$/$1../$n
   symbols and strdup'd copies of shared name/index/base pointers — same
   evaluate-more-than-once tradeoff already accepted by the plain four
   (+=, -=, *=, /=) compound-assign rules already in this grammar. */
#define ASSIGN_OP_IDENT(name, op, val) \
    stmt_new_assign((name), expr_new_binop((op), expr_new_ident(strdup(name)), (val)))
#define ASSIGN_OP_INDEX(name, idx, op, val) \
    stmt_new_index_assign(expr_new_ident(strdup(name)), (idx), \
        expr_new_binop((op), expr_new_index(expr_new_ident(strdup(name)), (idx)), (val)))
#define ASSIGN_OP_FIELD(base, field, op, val) \
    stmt_new_field_assign((base), (field), \
        expr_new_binop((op), expr_new_field((base), strdup(field)), (val)))
static Stmt *g_glob_head = NULL, *g_glob_tail = NULL; /* ust duzey var/const listesi */
static void glob_append(Stmt *s) {
    s->next = NULL;
    if (g_glob_tail) g_glob_tail->next = s; else g_glob_head = s;
    g_glob_tail = s;
}
%}

%union {
    long num;
    double fnum;
    char *str;
    Expr *expr;
    Stmt *stmt;
    TypeKind type;
    BinOpKind opkind;
    ExprList *exprlist;
    Param *param;
    CaseClause *caseclause;
    StructLiteralField *structlit;
    Function *func;
    Field *field;
    EnumMember *enummember;
    MatchArm *matcharm;
    GenRef *genref;
}

%locations
%define parse.error verbose
%token EXTERN "'extern'" ELLIPSIS "'...'" LINK "'link'" HEADER "'header'"
%token PURE "'pure'" VOLATILE "'volatile'" MEMORY "'memory'"
%token TRY "'try'" CATCH "'catch'" FAIL "'fail'" DEFER "'defer'" THREAD "'thread'"
%token <str> ERRNAME "error name"
%token FN "'fn'" EFN "'efn'" VAR "'var'" CONST "'const'" RETURN "'return'" VOID "'void'" NULLTOK "'null'" SIZEOF "'sizeof'" INT_TYPE "'int'" BOOL_TYPE "'bool'" STRING_TYPE "'string'" BYTE_TYPE "'byte'" CHAR_TYPE "'char'"
%token INT8_TYPE "'int8'" INT16_TYPE "'int16'" INT32_TYPE "'int32'" INT64_TYPE "'int64'" UINT8_TYPE "'uint8'" UINT16_TYPE "'uint16'" UINT32_TYPE "'uint32'" UINT64_TYPE "'uint64'"
%token F32X8_TYPE "'f32x8'" F64X4_TYPE "'f64x4'" F64X8_TYPE "'f64x8'" I32X8_TYPE "'i32x8'" I64X4_TYPE "'i64x4'" I64X8_TYPE "'i64x8'" U32X8_TYPE "'u32x8'" U8X32_TYPE "'u8x32'"
%token FLOAT_TYPE "'float'" DOUBLE_TYPE "'double'"
%token STRUCT "'struct'" ENUM "'enum'" DOT "'.'" LIST "'list'"
%token IF "'if'" ELSE "'else'" WHILE "'while'" DO "'do'" FOR "'for'" IN "'in'" BREAK "'break'" CONTINUE "'continue'" SWITCH "'switch'" MATCH "'match'" CASE "'case'" DEFAULT "'default'"
%token IO "'io'" COLONCOLON "'::'"
%token USE "'use'" AS "'as'" PRIVATE "'private'"
%token EQ "'=='" NE "'!='" LT "'<'" LE "'<='" GT "'>'" GE "'>='" INC "'++'" DEC "'--'" PLUS "'+'" MINUS "'-'" STAR "'*'" SLASH "'/'" AMPERSAND "'&'" UMINUS "unary minus"
%token LPAREN "'('" RPAREN "')'" LBRACE "'{'" RBRACE "'}'" LBRACKET "'['" RBRACKET "']'" COLON "':'" SEMICOLON "';'" ASSIGN "'='" COMMA "','" FATARROW "'=>'"
%token ANDAND "'&&'" OROR "'||'" BANG "'!'" PERCENT "'%'" CARET "'^'" PIPE "'|'" SHL "'<<'" SHR "'>>'" POW "'**'"
%token PLUSEQ "'+='" MINUSEQ "'-='" STAREQ "'*='" SLASHEQ "'/='"
%token PERCENTEQ "'%='" AMPEQ "'&='" PIPEEQ "'|='" CARETEQ "'^='" SHLEQ "'<<='" SHREQ "'>>='" POWEQ "'**='"

%token <num> UBIG_LITERAL "integer literal (uint64)" INT_OVERFLOW_LITERAL "integer literal too large"
%token <num> INT_LITERAL "integer literal" CHAR_LITERAL "character literal" BOOL_LITERAL "boolean literal"
%token <fnum> FLOAT_LITERAL "float literal"
%token <str> STRING_LITERAL "string literal"
%token <str> IDENT "identifier"

%right ASSIGN
%left CATCH
%left OROR
%left ANDAND
%left PIPE
%left CARET
%left AMPERSAND
%nonassoc EQ NE LT LE GT GE
%left SHL SHR
%left PLUS MINUS
%left STAR SLASH PERCENT
%right UMINUS BANG
%right POW
/* Indexing (`expr[expr]`) is a postfix operator and must bind tighter than
   every other operator above it (including unary `*`/`&`), so `*p[i]` means
   `*(p[i])` and `a + b[i]` means `a + (b[i])`, matching normal C-like
   convention. Previously LBRACKET had no precedence at all here, which left
   `expr LBRACKET expr RBRACKET` to be resolved only by bison's blind
   shift-preferred default — it happened to produce the right parse, but
   silently, and any future grammar change could have flipped it. Declaring
   it explicitly (highest, above UMINUS/AMPERSAND) removes the ambiguity
   instead of relying on that default. */
%left LBRACKET
/* BUG-02/BUG-03 fix: `expr DOT IDENT` (nested field access, e.g. `o.inner.a`)
   is a postfix operator like `expr LBRACKET expr RBRACKET` above, and needs
   the same explicit precedence treatment for the same reason: left bare, it
   only reduces after a `%prec`-annotated attempt, `expr DOT IDENT` conflicts
   with every other `expr ... expr` binary rule because a DOT can always be
   read as extending the last expr just reduced (see `expr PLUS expr . DOT
   IDENT`-shaped conflicts). Declaring DOT here and above LBRACKET makes it
   bind tightest of all the postfix/binary operators (field access before
   indexing, e.g. `a.b[0]` and `a[0].b` both read the natural way), and
   resolves shift over reduce, which is what field-chaining needs anyway:
   `o.inner.a` must shift through both DOTs before reducing, not reduce
   `o.inner` early and get stuck. */
%left DOT

%type <expr> expr expr_raw
%type <genref> gen_ref
%type <stmt> stmt stmt_raw stmt_list block else_clause for_init for_post case_body
%type <type> type base_type ret_type
%type <param> type_list type_list_opt
%type <exprlist> expr_list expr_list_opt
%type <param> param_list param_list_opt tparam_list targ_list targ
%type <param> efn_param_list efn_param_list_opt
%type <str> fn_head struct_head
%type <caseclause> case_list
%type <func> function function_list
%type <func> struct_def enum_def
%type <func> use_decl extern_decl link_decl header_decl
%type <param> extern_param_list_opt extern_param_list
%type <field> struct_field_list struct_field
%type <enummember> enum_member_list enum_member
%type <param> enum_payload_list
%type <matcharm> match_arms match_arm
%type <exprlist> match_bindings
%type <structlit> struct_literal_fields struct_literal_field
%type <opkind> compound_op

%%

program:
      function_list
        {
            /* Jenerik sablonlar normal fonksiyon listesine girmez: semantic
               onlari cagrildiklari yerde somut tiplerle orneklendirir. */
            gen_process_all(); /* jenerik struct istekleri: tum struct'lar tanimli olduktan sonra */
            g_program.globals = g_glob_head;
            g_program.functions = NULL;
            g_program.templates = NULL;
            {
                Function *tail = NULL, *ttail = NULL;
                for (Function *f = $1; f; ) {
                    Function *nxt = f->next;
                    f->next = NULL;
                    if (f->tparams) {
                        if (ttail) ttail->next = f; else g_program.templates = f;
                        ttail = f;
                    } else {
                        if (tail) tail->next = f; else g_program.functions = f;
                        tail = f;
                    }
                    f = nxt;
                }
            }
            g_program.main_fn = NULL;
            for (Function *f = g_program.functions; f; f = f->next) {
                if (strcmp(f->name, "main") == 0) g_program.main_fn = f;
            }
            for (Function *f = g_program.templates; f; f = f->next) {
                if (strcmp(f->name, "main") == 0) yyerror("main cannot be generic");
            }
            if (!g_program.main_fn) {
                yyerror("no main function found");
            }
            if (g_syntax_error_count > 0) {
                /* Error recovery let us keep parsing past earlier syntax
                   errors to surface as many as possible, but the parse as
                   a whole must still be reported as failed once we reach
                   the end — YYABORT makes yyparse() return nonzero here,
                   same as it would have on an unrecovered error. */
                YYABORT;
            }
        }
    ;

/* M6: a program is one or more functions; builds the list in source order
   (right recursion + prepend-at-return would reverse it, so we thread it
   forward by returning the head and letting the caller attach `next`).
   M20: `use "file";` import directives are consumed here too. By the time
   the parser runs, the module resolver (main.c) has already inlined every
   imported file's content and rewritten private-symbol names to be
   file-unique, so a `use` line left in the merged source is purely
   documentation at this point and produces no AST node. */
function_list:
      function                    { $$ = $1; }
    | function function_list      { $1->next = $2; $$ = $1; }
    | struct_def function_list    { $$ = $2; }
    | global_decl function_list   { $$ = $2; }
    | enum_def function_list      { $$ = $2; }
    | use_decl function_list      { $$ = $2; }
    | extern_decl function_list   { $1->next = $2; $$ = $1; }
    | link_decl function_list     { $$ = $2; }
    | header_decl function_list   { $$ = cheader_append($1, $2); }
    | error RBRACE function_list
        {
            /* Top-level error recovery: a malformed function/struct/enum/
               decl is skipped up to its closing `}` so the rest of the
               file is still parsed and can surface its own errors, instead
               of one bad top-level construct aborting the whole file. */
            $$ = $3;
        }
    | error SEMICOLON function_list
        {
            /* Same, for malformed decl-style top-level constructs that end
               in `;` instead of `}` (extern/link/header/use). */
            $$ = $3;
        }
    ;

/* Ust duzey degiskenler: `var x: T [= literal];` ve `const X: T = literal;`.
   Baslatici yalnizca sabit literal olabilir (semantic dogrular); degerler
   derleyici tarafindan .data bolumune yazilir. */
global_decl:
      opt_private VAR IDENT COLON type SEMICOLON
        { Stmt *s = stmt_new_var_decl($3, $5, NULL); s->fn_type = ($5 == TYPE_FN) ? g_last_fn_type : NULL; s->struct_name = g_last_type_name; s->elem_type = g_last_elem_type; s->elem_elem_type = g_last_elem_elem_type; s->elem_elem_elem_type = g_last_elem_elem_elem_type; s->elem_struct_name = g_last_elem_struct_name; glob_append(s); }
    | opt_private VAR IDENT COLON type ASSIGN expr SEMICOLON
        { Stmt *s = stmt_new_var_decl($3, $5, $7); s->fn_type = ($5 == TYPE_FN) ? g_last_fn_type : NULL; s->struct_name = g_last_type_name; s->elem_type = g_last_elem_type; s->elem_elem_type = g_last_elem_elem_type; s->elem_elem_elem_type = g_last_elem_elem_elem_type; s->elem_struct_name = g_last_elem_struct_name; glob_append(s); }
    | opt_private CONST IDENT COLON type ASSIGN expr SEMICOLON
        { Stmt *s = stmt_new_const_decl($3, $5, $7); s->fn_type = ($5 == TYPE_FN) ? g_last_fn_type : NULL; s->struct_name = g_last_type_name; s->elem_type = g_last_elem_type; s->elem_elem_type = g_last_elem_elem_type; s->elem_elem_elem_type = g_last_elem_elem_elem_type; s->elem_struct_name = g_last_elem_struct_name; glob_append(s); }
    ;

/* `private` ust duzey globaller icin modul mangling'i tarafindan islenir;
   parser yalnizca sozdizimini kabul eder. */
opt_private:
      /* empty */
    | PRIVATE
    ;

/* M27: `extern fn name(params[, ...]): ret;` — a foreign function
   declaration with no body, terminated by `;` instead of a `{ ... }`
   block. Always has an explicit return type (unlike plain `fn`, there's no
   "void by default" shorthand — foreign signatures should be spelled out
   in full since there's no body to infer anything from). void return is
   still expressible via `: void`. */
extern_decl:
      EXTERN FN IDENT LPAREN extern_param_list_opt RPAREN COLON type SEMICOLON
        {
            $$ = function_new_extern($3, $8, $5, g_last_is_variadic);
            $$->ret_elem_type = g_last_elem_type; $$->ret_elem_elem_type = g_last_elem_elem_type; $$->ret_elem_elem_elem_type = g_last_elem_elem_elem_type;
            $$->ret_struct_name = g_last_type_name;
            $$->ret_elem_struct_name = g_last_elem_struct_name;
            g_last_is_variadic = 0;
        }
    ;

/* Deliberately its own list (not a reuse of param_list_opt) so the
   `, ...` trailing-vararg marker only has to be threaded through this one
   grammar path — regular fn/efn params are never variadic. */
extern_param_list_opt:
      /* empty */                { $$ = NULL; g_last_is_variadic = 0; }
    | extern_param_list          { $$ = $1; }
    ;

extern_param_list:
      ELLIPSIS
        { $$ = NULL; g_last_is_variadic = 1; }
    | IDENT COLON type
        { $$ = param_new($1, $3, NULL); $$->fn_type = ($3 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; g_last_is_variadic = 0; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    | IDENT COLON type
        {
          /* Same stash-before-recursing fix as param_list / efn_param_list:
             this param's pointee info must be captured right after `type`
             reduces, before the nested extern_param_list (to the right)
             reduces its own type(s) and overwrites g_last_elem_type /
             g_last_elem_elem_type. Without it every earlier pointer
             parameter of an `extern fn` (and of a `keyword`, which expands
             to one) silently inherited the LAST parameter's pointee info.
             Only the pointee slots are stashed here — g_last_is_variadic
             is deliberately left alone: it must keep the value the nested
             list (or its trailing `...`) set. */
          $<type>$ = g_last_elem_type;
        }
        {
          $<type>$ = g_last_elem_elem_type;
        }
        {
          $<type>$ = g_last_elem_elem_elem_type;
        }
        {
          $<str>$ = g_last_type_name; /* M36 */
        }
        {
          $<str>$ = (char *)g_last_fn_type; /* M40 */
        }
        COMMA extern_param_list
        {
          $$ = param_new($1, $3, $10);
          $$->elem_type = $<type>4;
          $$->elem_elem_type = $<type>5;
          $$->elem_elem_elem_type = $<type>6;
          $$->struct_name = $<str>7;
          $$->fn_type = ($3 == TYPE_FN) ? (FnType *)$<str>8 : NULL;
        }
    ;

use_decl:
      USE STRING_LITERAL SEMICOLON            { $$ = NULL; }
    | USE STRING_LITERAL AS IDENT SEMICOLON    { $$ = NULL; }
    ;

/* M28: `link "name";` — requests `-l<name>` on the final cc link command,
   so `extern fn` declarations can reach symbols outside libc (e.g.
   `link "m";` for libm's `sin`/`cos`/`sqrt`, `link "sqlite3";` for
   libsqlite3). Declaration-only, like use_decl: recorded immediately onto
   g_program (source order, de-duplicated) and contributes no further AST
   node — codegen never sees it, only main.c's link step does. */
link_decl:
      LINK STRING_LITERAL SEMICOLON
        { link_lib_add($2); $$ = NULL; }
    ;

/* `header "x.h";` : header'daki C prototiplerini extern fn bildirimlerine cevirir
   (cheader.c). Bulunamayan header bir hatadir; prototip yoksa sonuc bostur. */
header_decl:
      HEADER STRING_LITERAL SEMICOLON
        {
          char herr[256];
          herr[0] = 0;
          $$ = cheader_load($2, g_src_file, herr, sizeof(herr));
          if (herr[0]) yyerror(herr);
        }
    ;

fn_head:
      IDENT                          { $$ = $1; g_cur_tparams = NULL; }
    | IDENT LT tparam_list GT        { $$ = $1; g_cur_tparams = $3; }
    ;

/* Jenerik tip parametre listesi: `<T, U>`. Her eleman bir Param (yalnizca
   ad kullanilir). */
tparam_list:
      IDENT                          { $$ = param_new($1, TYPE_VOID, NULL); }
    | tparam_list COMMA IDENT
        {
          Param *tail = $1;
          while (tail->next) tail = tail->next;
          tail->next = param_new($3, TYPE_VOID, NULL);
          $$ = $1;
        }
    ;

function:
      FN fn_head LPAREN param_list_opt RPAREN LBRACE stmt_list RBRACE
        { $$ = fn_done(function_new($2, TYPE_VOID, $4, $7)); }
    | FN fn_head LPAREN param_list_opt RPAREN COLON ret_type { Param *rp = param_new(NULL, g_last_elem_type, NULL); rp->struct_name = g_last_type_name; rp->elem_struct_name = g_last_elem_struct_name; rp->elem_type = g_last_elem_elem_type; rp->elem_elem_type = g_last_elem_elem_elem_type; $<param>$ = rp; g_fail_saved = g_fn_fallible; } LBRACE stmt_list RBRACE
        { $$ = fn_done(function_new($2, $7, $4, $10)); $$->can_fail = g_fail_saved; $$->ret_elem_type = $<param>8->type; $$->ret_elem_elem_type = $<param>8->elem_type; $$->ret_elem_elem_elem_type = $<param>8->elem_elem_type; $$->ret_struct_name = $<param>8->struct_name; $$->ret_elem_struct_name = $<param>8->elem_struct_name; }
    | EFN IDENT LPAREN efn_param_list_opt RPAREN FATARROW expr SEMICOLON
        { $$ = efn_new($2, $4, $7); }
    | PRIVATE FN fn_head LPAREN param_list_opt RPAREN LBRACE stmt_list RBRACE
        { $$ = fn_done(function_new($3, TYPE_VOID, $5, $8)); }
    | PRIVATE FN fn_head LPAREN param_list_opt RPAREN COLON ret_type { Param *rp = param_new(NULL, g_last_elem_type, NULL); rp->struct_name = g_last_type_name; rp->elem_struct_name = g_last_elem_struct_name; rp->elem_type = g_last_elem_elem_type; rp->elem_elem_type = g_last_elem_elem_elem_type; $<param>$ = rp; g_fail_saved = g_fn_fallible; } LBRACE stmt_list RBRACE
        { $$ = fn_done(function_new($3, $8, $5, $11)); $$->can_fail = g_fail_saved; $$->ret_elem_type = $<param>9->type; $$->ret_elem_elem_type = $<param>9->elem_type; $$->ret_elem_elem_elem_type = $<param>9->elem_elem_type; $$->ret_struct_name = $<param>9->struct_name; $$->ret_elem_struct_name = $<param>9->elem_struct_name; }
    | PRIVATE EFN IDENT LPAREN efn_param_list_opt RPAREN FATARROW expr SEMICOLON
        { $$ = efn_new($3, $5, $8); }
    ;

/* M10: EFN parameters. Each parameter may be a bare name (`x`, defaults to
   int) or an explicitly typed one (`x: int`), matching normal fn syntax, so
   an EFN can still be typed precisely when that's needed. */
efn_param_list_opt:
      /* empty */         { $$ = NULL; }
    | efn_param_list       { $$ = $1; }
    ;

efn_param_list:
      IDENT
        { $$ = param_new_untyped($1, NULL); }
    | IDENT COLON type
        { $$ = param_new($1, $3, NULL); $$->fn_type = ($3 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    | IDENT COMMA efn_param_list
        { $$ = param_new_untyped($1, $3); }
    | IDENT COLON type
        {
          /* Same M32 fix `param_list` already carries, missing here until
             now: stash this param's pointee info in mid-rule slots right
             after `type` reduces, BEFORE the nested efn_param_list to the
             right is parsed — that nested parse reduces its own type(s)
             and clobbers g_last_elem_type/g_last_elem_elem_type, so the
             end-of-rule action would otherwise read the LAST parameter's
             pointee info for every earlier typed pointer parameter
             (e.g. `efn f(a: int*, b: byte*, n: int)` gave `a` a `byte`
             pointee). */
          $<type>$ = g_last_elem_type;
        }
        {
          $<type>$ = g_last_elem_elem_type;
        }
        {
          $<type>$ = g_last_elem_elem_elem_type;
        }
        {
          $<str>$ = g_last_type_name; /* M36 */
        }
        {
          $<str>$ = (char *)g_last_fn_type; /* M40 */
        }
        COMMA efn_param_list
        {
          $$ = param_new($1, $3, $10);
          $$->elem_type = $<type>4;
          $$->elem_elem_type = $<type>5;
          $$->elem_elem_elem_type = $<type>6;
          $$->struct_name = $<str>7;
          $$->fn_type = ($3 == TYPE_FN) ? (FnType *)$<str>8 : NULL;
        }
    ;

struct_def:
      STRUCT struct_head LBRACE struct_field_list RBRACE
        { gen_struct_finish($2, $4); $$ = NULL; }
    | PRIVATE STRUCT struct_head LBRACE struct_field_list RBRACE
        { gen_struct_finish($3, $5); $$ = NULL; }
    ;

/* struct adi, varsa tip parametreleriyle. Parametreler alan tiplerinde yer
   tutucu olarak taninir (fn_head ile ayni mekanizma). */
struct_head:
      IDENT                          { $$ = $1; g_cur_tparams = NULL; }
    | IDENT LT tparam_list GT        { $$ = $1; g_cur_tparams = $3; }
    ;

/* Tip konumunda jenerik struct kullanimi: Box<int>, Pair<int, string>. Yalnizca
   temel tipler ve adlandirilmis struct/enum argumanlari kabul edilir. */
targ_list:
      targ                           { $$ = $1; }
    | targ_list COMMA targ
        { Param *t = $1; while (t->next) t = t->next; t->next = $3; $$ = $1; }
    ;

targ:
      base_type
        {
          if ($1 == TYPE_STRUCT && g_last_type_name && tparam_is(g_last_type_name))
              yyerror("generic struct arguments must be concrete types (type parameters are not allowed here yet)");
          $$ = param_new(NULL, $1, NULL);
          $$->struct_name = (($1 == TYPE_STRUCT || $1 == TYPE_ENUM) && g_last_type_name)
                                ? g_last_type_name : NULL;
        }
    ;

/* M8: fields are separated by semicolons (`x: int; y: int;`), with an
   optional trailing separator; commas are accepted too for convenience. */
struct_field_list:
      /* empty */                            { $$ = NULL; }
    | struct_field struct_field_sep struct_field_list { $$ = $1; $1->next = $3; }
    ;

struct_field_sep:
      SEMICOLON
    | COMMA
    ;

struct_field:
    IDENT COLON type { $$ = field_new($1, $3, NULL); $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->struct_name = g_last_type_name; $$->elem_struct_name = g_last_elem_struct_name; /* pointee struct name for T* fields */ }
;

enum_def:
      ENUM IDENT LBRACE enum_member_list RBRACE
        { enum_def_new($2, $4); $$ = NULL; }
    | PRIVATE ENUM IDENT LBRACE enum_member_list RBRACE
        { enum_def_new($3, $5); $$ = NULL; }
    ;

enum_member_list:
    enum_member
    | enum_member COMMA enum_member_list { $$ = $1; $1->next = $3; }
;

enum_member:
    IDENT { $$ = enum_member_new($1, -1, NULL); }
  | IDENT ASSIGN INT_LITERAL { $$ = enum_member_new($1, $3, NULL); }
  | IDENT LPAREN enum_payload_list RPAREN
    {
      int n = 0;
      for (Param *p = $3; p; p = p->next) n++;
      $$ = enum_member_new_payload($1, $3, n);
    }
;

enum_payload_list:
    type { $$ = param_new(NULL, $1, NULL); }
  | type COMMA enum_payload_list { $$ = param_new(NULL, $1, $3); }
;

param_list_opt:
      /* empty */    { $$ = NULL; }
    | param_list      { $$ = $1; }
    ;

param_list:
      IDENT COLON type
        { $$ = param_new($1, $3, NULL); $$->fn_type = ($3 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    | IDENT COLON type
        {
          /* M32 fix: stash immediately after `type` reduces (right here,
             via mid-rule actions), before the nested param_list to our
             right is parsed — that nested parse reduces its own `type`(s)
             and clobbers g_last_elem_type/g_last_elem_elem_type before the
             end-of-rule action below would otherwise run (bison reduces
             bottom-up/right-to-left for this right-recursive list),
             silently losing this param's pointee info whenever a pointer
             param is followed by another typed param. Stashing into a
             mid-rule $<type>$ slot (not $$, which would collide with the
             surrounding rule's own $$) sidesteps the ordering issue. */
          $<type>$ = g_last_elem_type;
        }
        {
          $<type>$ = g_last_elem_elem_type;
        }
        {
          $<type>$ = g_last_elem_elem_elem_type;
        }
        {
          $<str>$ = g_last_type_name; /* M36 */
        }
        {
          $<str>$ = (char *)g_last_fn_type; /* M40 */
        }
        {
          $<str>$ = g_last_elem_struct_name; /* pointee struct adi, nested list'ten once */
        }
        COMMA param_list
        {
          $$ = param_new($1, $3, $11);
          $$->elem_type = $<type>4;
          $$->elem_elem_type = $<type>5;
          $$->elem_elem_elem_type = $<type>6;
          $$->struct_name = $<str>7;
          $$->fn_type = ($3 == TYPE_FN) ? (FnType *)$<str>8 : NULL;
          $$->elem_struct_name = $<str>9;
        }
    ;

stmt_list:
      /* empty */             { $$ = NULL; }
    | stmt stmt_list          { $1->next = $2; $$ = $1; }
    | error SEMICOLON stmt_list
        {
            /* Statement-level error recovery: on a syntax error inside a
               block, discard tokens up to (and including) the next `;`
               and keep parsing the rest of the block, so one bad statement
               doesn't abort the whole file and hide every later error.
               The bad statement contributes no AST node. */
            $$ = $3;
        }
    ;

/* Compound-assignment operators shared by the deref-target (`/OP=`) and
   general-index-target (`expr[i] OP=`) forms below. One nonterminal (instead
   of 2×11 individual grammar rules) maps every compound-assign token to its
   desugaring BinOpKind; the rules fold them into the existing binop-based
   stmt shapes just like the plain `IDENT OP=` rules above already do. */
compound_op:
      PLUSEQ     { $$ = OP_ADD; }
    | MINUSEQ    { $$ = OP_SUB; }
    | STAREQ     { $$ = OP_MUL; }
    | SLASHEQ    { $$ = OP_DIV; }
    | PERCENTEQ  { $$ = OP_MOD; }
    | AMPEQ      { $$ = OP_BAND; }
    | PIPEEQ     { $$ = OP_BOR; }
    | CARETEQ    { $$ = OP_BXOR; }
    | SHLEQ      { $$ = OP_SHL; }
    | SHREQ      { $$ = OP_SHR; }
    | POWEQ      { $$ = OP_POW; }
    ;

stmt:
      stmt_raw   { $$ = $1; stmt_setpos($$, @1.first_line, @1.first_column); }
    ;

stmt_raw:
      VAR IDENT COLON type ASSIGN expr SEMICOLON
        { $$ = stmt_new_var_decl($2, $4, $6); $$->fn_type = ($4 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    | VAR IDENT COLON type SEMICOLON
        { /* M8: initializer-less declaration (e.g. `var p: Point;`) */
          $$ = stmt_new_var_decl($2, $4, NULL); $$->fn_type = ($4 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    | CONST IDENT COLON type ASSIGN expr SEMICOLON
        { $$ = stmt_new_const_decl($2, $4, $6); $$->fn_type = ($4 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    | RETURN SEMICOLON
        { $$ = stmt_new_return(NULL); }
    | RETURN expr SEMICOLON
        { $$ = stmt_new_return($2); }
    | FAIL expr SEMICOLON
        { $$ = stmt_new_fail($2); }
    | DEFER block
        { $$ = stmt_new_defer($2); }
    | DEFER stmt
        { $$ = stmt_new_defer($2); }
    | expr SEMICOLON
        { $$ = stmt_new_expr($1); }
    | IF LPAREN expr RPAREN block else_clause
        { $$ = stmt_new_if($3, $5, $6); }
    | WHILE LPAREN expr RPAREN block
        { $$ = stmt_new_while($3, $5); }
    | DO block WHILE LPAREN expr RPAREN SEMICOLON
        { $$ = stmt_new_do_while($2, $5); }
    | FOR LPAREN for_init expr SEMICOLON for_post RPAREN block
        { $$ = stmt_new_for($3, $4, $6, $8); }
    | FOR LPAREN IDENT IN expr RPAREN block
        { $$ = stmt_new_for_in($3, $5, $7); }
    | BREAK SEMICOLON
        { $$ = stmt_new_break(); }
    | CONTINUE SEMICOLON
        { $$ = stmt_new_continue(); }
    | SWITCH LPAREN expr RPAREN LBRACE case_list RBRACE
        { $$ = stmt_new_switch($3, $6); }
    | MATCH LPAREN expr RPAREN LBRACE match_arms RBRACE
        { $$ = stmt_new_match($3, $6); }
    | IDENT ASSIGN expr SEMICOLON
        { $$ = stmt_new_assign($1, $3); }
    | STAR expr ASSIGN expr SEMICOLON
         { $$ = stmt_new_deref_assign($2, $4); }
    | STAR expr compound_op expr SEMICOLON
         { $$ = stmt_new_deref_assign($2, expr_new_binop($3, expr_new_deref($2), $4)); }
    | expr DOT IDENT ASSIGN expr SEMICOLON
         { $$ = stmt_new_field_assign($1, $3, $5); }
    | expr LBRACKET expr RBRACKET ASSIGN expr SEMICOLON
         { $$ = stmt_new_index_assign($1, $3, $6); }
    | expr LBRACKET expr RBRACKET compound_op expr SEMICOLON
         { $$ = stmt_new_index_assign($1, $3, expr_new_binop($5, expr_new_index($1, $3), $6)); }
    /* Compound assignment (+= -= *= /=): desugared right here into the
       plain-assignment AST shapes above (`x += e` -> `x = x + e`, etc.), so
       semantic.c and codegen.c need no new statement kinds at all — they
       just see an ordinary STMT_ASSIGN/STMT_INDEX_ASSIGN/STMT_FIELD_ASSIGN
       whose value happens to be a binop reading the same target back. The
       index/base sub-expression is duplicated (once for the read side of
       the binop, once for the write side); that's the same
       evaluate-more-than-once tradeoff already accepted implicitly by the
       language having no CSE, and mirrors how `x++`/`x--` are just sugar
       for their own dedicated INC/DEC statement kinds. */
    | IDENT PLUSEQ expr SEMICOLON
        { $$ = stmt_new_assign($1, expr_new_binop(OP_ADD, expr_new_ident(strdup($1)), $3)); }
    | IDENT MINUSEQ expr SEMICOLON
        { $$ = stmt_new_assign($1, expr_new_binop(OP_SUB, expr_new_ident(strdup($1)), $3)); }
    | IDENT STAREQ expr SEMICOLON
        { $$ = stmt_new_assign($1, expr_new_binop(OP_MUL, expr_new_ident(strdup($1)), $3)); }
    | IDENT SLASHEQ expr SEMICOLON
        { $$ = stmt_new_assign($1, expr_new_binop(OP_DIV, expr_new_ident(strdup($1)), $3)); }
    | expr DOT IDENT PLUSEQ expr SEMICOLON
        { $$ = stmt_new_field_assign($1, $3, expr_new_binop(OP_ADD, expr_new_field($1, strdup($3)), $5)); }
    | expr DOT IDENT MINUSEQ expr SEMICOLON
        { $$ = stmt_new_field_assign($1, $3, expr_new_binop(OP_SUB, expr_new_field($1, strdup($3)), $5)); }
    | expr DOT IDENT STAREQ expr SEMICOLON
        { $$ = stmt_new_field_assign($1, $3, expr_new_binop(OP_MUL, expr_new_field($1, strdup($3)), $5)); }
    | expr DOT IDENT SLASHEQ expr SEMICOLON
        { $$ = stmt_new_field_assign($1, $3, expr_new_binop(OP_DIV, expr_new_field($1, strdup($3)), $5)); }
    | IDENT PERCENTEQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_MOD, $3); }
    | IDENT AMPEQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_BAND, $3); }
    | IDENT PIPEEQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_BOR, $3); }
    | IDENT CARETEQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_BXOR, $3); }
    | IDENT SHLEQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_SHL, $3); }
    | IDENT SHREQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_SHR, $3); }
    | IDENT POWEQ expr SEMICOLON
        { $$ = ASSIGN_OP_IDENT($1, OP_POW, $3); }
    | expr DOT IDENT PERCENTEQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_MOD, $5); }
    | expr DOT IDENT AMPEQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_BAND, $5); }
    | expr DOT IDENT PIPEEQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_BOR, $5); }
    | expr DOT IDENT CARETEQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_BXOR, $5); }
    | expr DOT IDENT SHLEQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_SHL, $5); }
    | expr DOT IDENT SHREQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_SHR, $5); }
    | expr DOT IDENT POWEQ expr SEMICOLON
        { $$ = ASSIGN_OP_FIELD($1, $3, OP_POW, $5); }
    | IDENT INC SEMICOLON
        { $$ = stmt_new_inc($1); }
    | IDENT DEC SEMICOLON
        { $$ = stmt_new_dec($1); }
    ;

for_init:
      VAR IDENT COLON type ASSIGN expr SEMICOLON
        { $$ = stmt_new_var_decl($2, $4, $6); $$->fn_type = ($4 == TYPE_FN) ? g_last_fn_type : NULL; $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; $$->elem_struct_name = g_last_elem_struct_name; }
    ;

for_post:
      IDENT ASSIGN expr   { $$ = stmt_new_assign($1, $3); }
    | IDENT INC           { $$ = stmt_new_inc($1); }
    | IDENT DEC           { $$ = stmt_new_dec($1); }
    ;

/* M5: switch body is a sequence of `case <expr>:` / `default:` labels each
   followed by an (optionally empty, C-style fall-through) statement list. */
match_arms:
      /* empty */              { $$ = NULL; }
    | match_arm match_arms     { $1->next = $2; $$ = $1; }
    ;

match_arm:
      IDENT COLONCOLON IDENT FATARROW block
        { $$ = match_arm_new($1, $3, NULL, $5); }
    | IDENT COLONCOLON IDENT LPAREN match_bindings RPAREN FATARROW block
        { $$ = match_arm_new($1, $3, $5, $8); }
    | IDENT FATARROW block
        {
          if (strcmp($1, "_") != 0)
              yyerror("match pattern must be Enum::Variant or _");
          $$ = match_arm_new(NULL, NULL, NULL, $3);
        }
    ;

match_bindings:
      IDENT                    { $$ = exprlist_new(expr_new_ident($1), NULL); }
    | IDENT COMMA match_bindings { $$ = exprlist_new(expr_new_ident($1), $3); }
    ;

case_list:
      /* empty */
        { $$ = NULL; }
    | CASE expr COLON case_body case_list
        { $$ = case_clause_new($2, $4, $5); }
    | DEFAULT COLON case_body case_list
        { $$ = case_clause_new(NULL, $3, $4); }
    ;

case_body:
      /* empty: falls through to next case */
        { $$ = NULL; }
    | stmt case_body
        { $1->next = $2; $$ = $1; }
    ;

block:
      LBRACE stmt_list RBRACE   { $$ = $2; }
    ;

else_clause:
      /* empty */                       { $$ = NULL; }
    | ELSE IF LPAREN expr RPAREN block else_clause
        { $$ = stmt_new_if($4, $6, $7); }
    | ELSE block
        { $$ = $2; }
    ;

ret_type:
      type         { g_fn_fallible = 0; $$ = $1; if (g_cur_tparams && $1 == TYPE_PTR && g_last_elem_type == TYPE_STRUCT && g_last_elem_struct_name && tparam_is(g_last_elem_struct_name)) yyerror("generic function returning a pointer to a type parameter is not supported yet"); }
    | BANG type    { g_fn_fallible = 1; $$ = $2; if (g_cur_tparams && $2 == TYPE_PTR && g_last_elem_type == TYPE_STRUCT && g_last_elem_struct_name && tparam_is(g_last_elem_struct_name)) yyerror("generic function returning a pointer to a type parameter is not supported yet"); }
    ;

type:
      base_type                   { $$ = $1; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; g_last_elem_struct_name = NULL; }
    | base_type STAR
        {
          /* M26: generalized pointer type — any base_type followed by `*`,
             replacing the old hardcoded INT_TYPE STAR / BYTE_TYPE STAR /
             CHAR_TYPE STAR rules with one rule that covers every pointee
             type at once (int8..uint64, float, double, bool, struct, enum,
             plus the original int/byte/char). void* still parses (VOID is
             a base_type) but is rejected in semantic.c via
             type_ptr_ok(TYPE_VOID) == false, since excluding it here would
             mean duplicating this whole rule. */
          $$ = TYPE_PTR;
          g_last_elem_type = $1;
          g_last_elem_elem_type = TYPE_VOID;
          g_last_elem_elem_elem_type = TYPE_VOID;
          /* pointee struct adi: base_type IDENT g_last_type_name'i set etti */
          g_last_elem_struct_name = ($1 == TYPE_STRUCT) ? g_last_type_name : NULL;
          g_last_type_name = NULL;
        }
    | base_type STAR STAR
        {
          /* M32: pointer-to-pointer — `base_type` followed by `**`. Kept as
             its own rule (rather than generalizing `type STAR`) so T*** and
             beyond remain a grammar error, same deliberate one-level-at-a-
             time scoping the base_type-STAR rule above already used going
             from flat types to T*. $1 is the base_type token itself (the
             ultimate pointee, e.g. INT_TYPE -> TYPE_INT), so g_last_elem_type
             is TYPE_PTR (this expr's immediate pointee is itself a pointer)
             and g_last_elem_elem_type is $1 (what that inner pointer points
             to). void** still parses but is rejected the same way void* is,
             since void isn't type_ptr_ok(). */
          $$ = TYPE_PTR;
          g_last_elem_type = TYPE_PTR;
          g_last_elem_elem_type = $1;
          g_last_elem_elem_elem_type = TYPE_VOID;
          g_last_elem_struct_name = NULL;
          g_last_type_name = NULL;
        }
    | base_type STAR STAR STAR
        {
          /* T***: uc seviye isaretci. */
          $$ = TYPE_PTR;
          g_last_elem_type = TYPE_PTR;
          g_last_elem_elem_type = TYPE_PTR;
          g_last_elem_elem_elem_type = $1;
          g_last_elem_struct_name = NULL;
          g_last_type_name = NULL;
        }
    /* Dilim tipi: `int[]`, `double[]`, `byte[]` ... — {uzunluk, veri}
       basligina bakan salt-okunur gorunum. Eleman tipi g_last_elem_type'e
       yazilir (parametre/degisken/donus noktalari bunu kullanir). */
    | base_type LBRACKET RBRACKET
        {
          if (!($1 == TYPE_STRUCT || type_is_integer($1) || type_is_float($1) || $1 == TYPE_BOOL || $1 == TYPE_STRING))
              yyerror("slice element type must be an integer, float, double, bool, string, or struct");
          $$ = TYPE_SLICE;
          g_last_elem_type = $1;
          g_last_elem_elem_type = TYPE_VOID;
          g_last_elem_elem_elem_type = TYPE_VOID;
          g_last_elem_struct_name = ($1 == TYPE_STRUCT) ? g_last_type_name : NULL;
          g_last_type_name = NULL;
        }
    | LIST LT INT_TYPE GT        { $$ = TYPE_INT_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; }
    | LIST LT BYTE_TYPE GT       { $$ = TYPE_BYTE_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; }
    | LIST LT BOOL_TYPE GT        { $$ = TYPE_BOOL_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; }
    | LIST LT INT32_TYPE GT      { $$ = TYPE_INT32_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; }
    | LIST LT INT64_TYPE GT      { $$ = TYPE_INT64_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; }
    | LIST LT UINT8_TYPE GT      { $$ = TYPE_UINT8_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_VOID; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; }
    | LIST LT FLOAT_TYPE GT       { $$ = TYPE_FLOAT_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_FLOAT; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; g_last_elem_struct_name = NULL; }
    | LIST LT DOUBLE_TYPE GT      { $$ = TYPE_DOUBLE_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_DOUBLE; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; g_last_elem_struct_name = NULL; }
    | LIST LT STRING_TYPE GT      { $$ = TYPE_STRING_LIST; g_last_type_name = NULL; g_last_elem_type = TYPE_STRING; g_last_elem_elem_type = TYPE_VOID; g_last_elem_elem_elem_type = TYPE_VOID; g_last_elem_struct_name = NULL; }
    | LIST LT IDENT GT
        {
          /* list<Ad>: adlandirilmis bir struct listesi. */
          if (!struct_find($3)) yyerror("unknown struct name in list element type");
          $$ = TYPE_STRUCT_LIST;
          g_last_type_name = NULL;
          g_last_elem_type = TYPE_STRUCT;
          g_last_elem_elem_type = TYPE_VOID;
          g_last_elem_elem_elem_type = TYPE_VOID;
          g_last_elem_struct_name = $3;
        }
    | FN LPAREN type_list_opt RPAREN COLON type
        {
          /* M11: fn(...)::ret type annotation. No closures; just a bare
             function-pointer-like value. The specific param/return types
             aren't retained on TypeKind itself (it's a flat enum) — call
             sites are checked structurally against the actual function
             assigned, via FnSig, at the point of an indirect call. */
          {
            FnType *ft = calloc(1, sizeof(FnType));
            int n = 0;
            for (Param *pp = $3; pp; pp = pp->next, n++) {
                if (n < 8) { ft->pt[n] = pp->type; ft->pe[n] = pp->elem_type; ft->pn[n] = pp->struct_name; }
                else ft->unchecked = 1;
            }
            ft->param_count = n;
            ft->ret = $6;
            ft->ret_elem = g_last_elem_type;
            ft->ret_name = g_last_type_name;
            g_last_fn_type = ft;
          }
          $$ = TYPE_FN;
          g_last_type_name = NULL;
          g_last_elem_type = TYPE_VOID;
          g_last_elem_elem_type = TYPE_VOID;
          g_last_elem_elem_elem_type = TYPE_VOID;
        }
    ;

/* M26: split out of `type` so `base_type STAR` can express a pointer to
   any of these without a separate hardcoded rule per pointee type. Every
   non-pointer `type` alternative that isn't array/list/fn is a base_type. */
base_type:
      IDENT LT targ_list GT
        {
          $$ = TYPE_STRUCT;
          g_last_type_name = gen_request_name($1, $3);
          g_last_elem_struct_name = NULL;
        }
    |
      INT_TYPE                  { $$ = TYPE_INT; g_last_type_name = NULL; }
    | BOOL_TYPE                 { $$ = TYPE_BOOL; g_last_type_name = NULL; }
    | STRING_TYPE                { $$ = TYPE_STRING; g_last_type_name = NULL; }
    | VOID                       { $$ = TYPE_VOID; g_last_type_name = NULL; }
    | BYTE_TYPE                  { $$ = TYPE_BYTE; g_last_type_name = NULL; }
    | CHAR_TYPE                  { $$ = TYPE_BYTE; g_last_type_name = NULL; } /* M16: char is an alias for byte */
    | INT8_TYPE                  { $$ = TYPE_INT8; g_last_type_name = NULL; }   /* M23 */
    | INT16_TYPE                 { $$ = TYPE_INT16; g_last_type_name = NULL; }
    | INT32_TYPE                 { $$ = TYPE_INT32; g_last_type_name = NULL; }
    | INT64_TYPE                 { $$ = TYPE_INT64; g_last_type_name = NULL; }
    | UINT8_TYPE                 { $$ = TYPE_UINT8; g_last_type_name = NULL; }
    | UINT16_TYPE                { $$ = TYPE_UINT16; g_last_type_name = NULL; }
    | UINT32_TYPE                { $$ = TYPE_UINT32; g_last_type_name = NULL; }
    | UINT64_TYPE                { $$ = TYPE_UINT64; g_last_type_name = NULL; }
    | FLOAT_TYPE                 { $$ = TYPE_FLOAT; g_last_type_name = NULL; }   /* M25 */
    | DOUBLE_TYPE                { $$ = TYPE_DOUBLE; g_last_type_name = NULL; }  /* M25 */
    | F32X8_TYPE                 { $$ = TYPE_F32X8; g_last_type_name = NULL; }
    | F64X4_TYPE                 { $$ = TYPE_F64X4; g_last_type_name = NULL; }
    | F64X8_TYPE                 { $$ = TYPE_F64X8; g_last_type_name = NULL; }
    | I32X8_TYPE                 { $$ = TYPE_I32X8; g_last_type_name = NULL; }
    | I64X4_TYPE                 { $$ = TYPE_I64X4; g_last_type_name = NULL; }
    | I64X8_TYPE                 { $$ = TYPE_I64X8; g_last_type_name = NULL; }
    | U32X8_TYPE                 { $$ = TYPE_U32X8; g_last_type_name = NULL; }
    | U8X32_TYPE                 { $$ = TYPE_U8X32; g_last_type_name = NULL; }
    | IDENT
        {
          /* Jenerik tip parametresi: yer tutucu. Gercek struct/enum adi
             uzerine yazilmadan once bakilir (T, bir struct adiyla cakissa bile
             fonksiyon icinde parametre gecerlidir). */
          if (tparam_is($1)) {
              $$ = TYPE_STRUCT;
              g_last_type_name = $1;
              g_last_elem_struct_name = NULL;
          } else
          /* M8: user-defined struct/enum type name */
          if (struct_find($1)) {
              $$ = TYPE_STRUCT;
          } else if (enum_find($1)) {
              $$ = TYPE_ENUM;
          } else {
              yyerror("unknown type name");
              $$ = TYPE_INT;
          }
          g_last_type_name = $1;
        }
    ;

type_list_opt:
      /* empty */    { $$ = NULL; }
    | type_list        { $$ = $1; }
    ;

type_list:
      type                  { $$ = param_new(NULL, $1, NULL); $$->struct_name = g_last_type_name; $$->elem_type = g_last_elem_type; $$->elem_elem_type = g_last_elem_elem_type; $$->elem_elem_elem_type = g_last_elem_elem_elem_type; }
    | type { $<str>$ = g_last_type_name; } { $<type>$ = g_last_elem_type; } { $<type>$ = g_last_elem_elem_type; } COMMA type_list
        { $$ = param_new(NULL, $1, $6); $$->struct_name = $<str>2; $$->elem_type = $<type>3; $$->elem_elem_type = $<type>4; }
    ;

expr_list_opt:
      /* empty */   { $$ = NULL; }
    | expr_list      { $$ = $1; }
    ;

expr_list:
      expr                     { $$ = exprlist_new($1, NULL); }
    | expr COMMA expr_list     { $$ = exprlist_new($1, $3); }
    ;

struct_literal_fields:
    /* empty */ { $$ = NULL; }
  | struct_literal_field
  | struct_literal_fields COMMA struct_literal_field {
        $$ = $1;
        StructLiteralField *tail = $1;
        while (tail->next) tail = tail->next;
        tail->next = $3;
    }
;

struct_literal_field:
    IDENT COLON expr { $$ = struct_literal_field_new($1, $3, NULL); }
;

expr:
      expr_raw   { $$ = $1; expr_setpos($$, @1.first_line, @1.first_column); }
    ;

/* `Ad::<Tipler>`: jenerik struct literali ya da jenerik fonksiyon cagrisi
   bunu izler. Ad ve tip argumanlari burada kaydedilir. */
gen_ref:
      IDENT COLONCOLON LT { gen_save_globals(); } targ_list GT
        { GenRef *g = malloc(sizeof(*g)); g->name = $1; g->args = $5; $$ = g; }
    ;

expr_raw:
      PURE expr_raw %prec UMINUS   { $$ = $2; if ($$) $$->asm_modifiers |= 1; }
    | VOLATILE expr_raw %prec UMINUS { $$ = $2; if ($$) $$->asm_modifiers |= 2; }
    | MEMORY expr_raw %prec UMINUS   { $$ = $2; if ($$) $$->asm_modifiers |= 4; }
    | INT_LITERAL              { $$ = expr_new_int($1); }
    | UBIG_LITERAL             { $$ = expr_new_int($1); $$->is_ubig = 1; }
    | INT_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_INT, $3); }
    | BYTE_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_BYTE, $3); }
    | CHAR_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_BYTE, $3); }
    | INT8_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_INT8, $3); }
    | INT16_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_INT16, $3); }
    | INT32_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_INT32, $3); }
    | INT64_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_INT64, $3); }
    | UINT8_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_UINT8, $3); }
    | UINT16_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_UINT16, $3); }
    | UINT32_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_UINT32, $3); }
    | UINT64_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_UINT64, $3); }
    | FLOAT_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_FLOAT, $3); }
    | DOUBLE_TYPE LPAREN expr RPAREN { $$ = expr_new_cast(TYPE_DOUBLE, $3); }
    | INT_OVERFLOW_LITERAL     { yyerror("integer literal too large (exceeds 64 bits)"); $$ = expr_new_int(0); }
    | FLOAT_LITERAL            { $$ = expr_new_float($1); }
    | CHAR_LITERAL             { $$ = expr_new_char($1); }
    | STRING_LITERAL           { $$ = expr_new_string($1); }
    | NULLTOK                  { $$ = expr_new_null(); }
    | SIZEOF LPAREN { sizeof_save_globals(); } type RPAREN { $$ = expr_new_sizeof($4, g_last_type_name); sizeof_restore_globals(); }
    | BOOL_LITERAL             { $$ = expr_new_bool($1); }
    | IDENT %prec UMINUS       { $$ = expr_new_ident($1); }
    | IO COLONCOLON IDENT LPAREN expr_list_opt RPAREN
        {
            /* M16/M17/M18: io::out(...), io::in(), and the io:: file
               syscall wrappers (open/read/write/close).
               - io::out(x)        -> plain print (unchanged behavior)
               - io::out(fmt, ...) -> "{}"-templated formatted print
               - io::in()          -> read one line from stdin, as a string
               - io::open/read/write/close -> thin raw-syscall wrappers,
                 argument/type checking done in semantic.c like the
                 sysprog:: builtins. */
            if (strcmp($3, "out") == 0) {
                int argc = 0;
                for (ExprList *l = $5; l; l = l->next) argc++;
                if (argc == 0) {
                    yyerror("io::out requires at least one argument");
                    $$ = expr_new_io_out(expr_new_int(0));
                } else if (argc == 1) {
                    $$ = expr_new_io_out($5->expr);
                } else {
                    $$ = expr_new_io_format($5->expr, $5->next);
                }
            } else if (strcmp($3, "open") == 0 || strcmp($3, "read") == 0 ||
                       strcmp($3, "write") == 0 || strcmp($3, "close") == 0) {
                $$ = expr_new_io_syscall($3, $5);
            } else if (strcmp($3, "errno") == 0) {
                if ($5 != NULL) {
                    yyerror("io::errno takes no arguments");
                }
                $$ = expr_new_io_syscall($3, NULL);
            } else {
                yyerror("only io::out, io::in, io::open, io::read, io::write, io::close, io::errno are supported so far");
                $$ = expr_new_io_in();
            }
        }
    | THREAD COLONCOLON IDENT LPAREN expr_list_opt RPAREN
        {
            if (strcmp($3, "spawn") != 0 && strcmp($3, "join") != 0)
                yyerror("only thread::spawn(fn) and thread::join(handle) are supported");
            $$ = expr_new_thread_op($3, $5);
        }
    | IO COLONCOLON IN LPAREN expr_list_opt RPAREN
        {
            /* `in` is a reserved keyword (for-in), so it can't come through
               as an IDENT here the way "out" does — needs its own rule. */
            if ($5 != NULL) {
                yyerror("io::in takes no arguments");
            }
            $$ = expr_new_io_in();
        }
    | IDENT LPAREN expr_list_opt RPAREN
        { $$ = expr_new_call($1, $3); }
    | LBRACKET expr_list_opt RBRACKET
        {
            /* M35-arraylib note: this `[e0, e1, ...]` literal is kept only
               as the initializer syntax for `list<int> xs = [1,2,3];` /
               `list<byte> bs = [];` (see semantic.c) — it no longer denotes
               a standalone fixed-size-array value anywhere else. */
            int n = 0;
            for (ExprList *l = $2; l; l = l->next) n++;
            $$ = expr_new_array_literal($2, n);
        }
    | expr LBRACKET expr RBRACKET %prec LBRACKET
        { $$ = expr_new_index($1, $3); }
    | AMPERSAND expr %prec UMINUS  { $$ = expr_new_addr_of($2); }
    | STAR expr %prec UMINUS    { $$ = expr_new_deref($2); }
    | MINUS expr %prec UMINUS
        {
            /* Unary minus (`-5`, `-5.5`, `-x`) was entirely missing from
               the grammar before this fix: `expr` only had a binary
               `expr MINUS expr` rule, so a leading `-` in expression
               position (a negative literal in a var/const initializer,
               a bare `-x`, `fabs(-5.5)`, etc.) was a syntax error.
               Represented as its own EXPR_NEG node (see ast.h) rather than
               desugared to `0 - expr`, because that desugar's `0` is
               always int-typed and semantic.c's binop check rejects
               mixing an int literal with a float operand
               (types_float_compatible requires both sides already
               float-typed) — EXPR_NEG instead types itself as exactly its
               operand's type. Declared %prec UMINUS (highest, right-assoc,
               same precedence STAR-deref already uses above) so `-a * b`
               binds as `(-a) * b` and `-a + b` as `(-a) + b`, matching
               normal unary-minus precedence instead of MINUS's low binary
               precedence. */
            $$ = expr_new_neg($2);
        }
    | FN LPAREN param_list_opt RPAREN FATARROW expr %prec ASSIGN
        { $$ = expr_new_lambda($3, 0, TYPE_VOID, TYPE_VOID, NULL, $6, NULL); }
    | FN LPAREN param_list_opt RPAREN COLON ret_type
        { $<str>$ = g_last_type_name; }
        { $<type>$ = g_last_elem_type; }
        FATARROW expr %prec ASSIGN
        { $$ = expr_new_lambda($3, 1, $6, $<type>8, $<str>7, $10, NULL); }
    | FN LPAREN param_list_opt RPAREN LBRACE stmt_list RBRACE
        { $$ = expr_new_lambda($3, 0, TYPE_VOID, TYPE_VOID, NULL, NULL, $6); }
    | FN LPAREN param_list_opt RPAREN COLON ret_type
        { $<str>$ = g_last_type_name; }
        { $<type>$ = g_last_elem_type; }
        LBRACE stmt_list RBRACE
        { $$ = expr_new_lambda($3, 1, $6, $<type>8, $<str>7, NULL, $10); }
    | expr DOT IDENT %prec DOT { $$ = expr_new_field($1, $3); }
    | IDENT COLONCOLON IDENT LPAREN expr_list_opt RPAREN
        { $$ = expr_new_enum_ctor($1, $3, $5); }
    | IDENT COLONCOLON IDENT { $$ = expr_new_enum_literal($1, $3); }
    /* M35 note: multi-level qualified calls (`ns::sub::fn(args)`, e.g.
       usb::interface::claim(dev)) are no longer handled here. They're
       now resolved for real, before the parser ever runs, by module.c's
       subalias-table walk (see resolve_file/record_subalias/
       lookup_subalias/replace_alias_calls in module.c): each `::segment`
       is checked against the actual `use ... as alias;` imports of the
       module it appears in, and the whole chain collapses to the single
       real mangled function name (e.g. `interface__claim`) that a plain
       call already knows how to parse. That's a genuine resolution
       against the module graph - it fails at semantic-check time if the
       chain doesn't correspond to a real nested import (see the
       private-function-leak test), unlike the old grammar rule this
       replaced, which just string-joined however many idents preceded
       `(` into one literal callee name with no relation to the module
       system at all. Any chain deeper than two levels (`a::b::c::d`)
       is handled the same way - the walk isn't limited to one hop. */
    | IDENT LBRACE struct_literal_fields RBRACE { $$ = expr_new_struct_literal($1, $3); }
    | gen_ref LPAREN expr_list_opt RPAREN
        { $$ = expr_new_call($1->name, $3); $$->type_args = $1->args; gen_restore_globals(); free($1); }
    | gen_ref LBRACE struct_literal_fields RBRACE
        { $$ = expr_new_struct_literal(gen_request_name($1->name, $1->args), $3); gen_restore_globals(); free($1); }
    | expr EQ expr   { $$ = expr_new_binop(OP_EQ, $1, $3); }
    | expr NE expr   { $$ = expr_new_binop(OP_NE, $1, $3); }
    | expr LT expr   { $$ = expr_new_binop(OP_LT, $1, $3); }
    | expr LE expr   { $$ = expr_new_binop(OP_LE, $1, $3); }
    | expr GT expr   { $$ = expr_new_binop(OP_GT, $1, $3); }
    | expr GE expr   { $$ = expr_new_binop(OP_GE, $1, $3); }
    | expr PLUS expr  { $$ = expr_new_binop(OP_ADD, $1, $3); }
    | expr MINUS expr { $$ = expr_new_binop(OP_SUB, $1, $3); }
    | expr STAR expr  { $$ = expr_new_binop(OP_MUL, $1, $3); }
    | expr SLASH expr { $$ = expr_new_binop(OP_DIV, $1, $3); }
    | expr PERCENT expr { $$ = expr_new_binop(OP_MOD, $1, $3); }
    | expr AMPERSAND expr { $$ = expr_new_binop(OP_BAND, $1, $3); }
    | expr PIPE expr     { $$ = expr_new_binop(OP_BOR, $1, $3); }
    | expr CARET expr    { $$ = expr_new_binop(OP_BXOR, $1, $3); }
    | expr SHL expr      { $$ = expr_new_binop(OP_SHL, $1, $3); }
    | expr SHR expr      { $$ = expr_new_binop(OP_SHR, $1, $3); }
    | expr POW expr
        {
            /* Power spelled `^^` rather than the more conventional `**`:
               `**pp` (double-dereference of a T** pointer, an established
               M32 feature — `*(*pp)`) already means something in this
               grammar, and a greedy `**` lexer token would swallow that
               prefix double-star before the unary-deref rule ever saw it,
               silently breaking every existing pointer-to-pointer
               dereference (confirmed: made ptrptr_test.rapid stop parsing
               entirely). Declaring `expr STAR STAR expr` as a binary rule
               instead doesn't work either — it's genuinely ambiguous with
               `expr STAR expr` (binary multiply) followed by a unary
               `STAR expr` (deref), which bison can't resolve at the LALR
               level (confirmed via -Wcounterexamples: 25 reduce/reduce
               conflicts, rule reported unreachable). `^^` sidesteps both:
               it doesn't share a prefix with any existing operator. */
            $$ = expr_new_binop(OP_POW, $1, $3);
        }
    | expr ANDAND expr   { $$ = expr_new_logand($1, $3); }
    | expr OROR expr     { $$ = expr_new_logor($1, $3); }
    | BANG expr %prec BANG { $$ = expr_new_not($2); }
    | TRY expr %prec UMINUS { $$ = expr_new_try($2); }
    | expr CATCH expr { $$ = expr_new_catch($1, $3); }
    | expr CATCH PIPE IDENT PIPE expr { $$ = expr_new_catch_bind($1, $4, $6); }
    | ERRNAME { $$ = expr_new_error_lit($1); }
    | LPAREN expr RPAREN { $$ = $2; }
    ;

%%

void yyerror(const char *msg) {
    /* Bison verbose mesajlari tokenlari cift tirnakla sarar ("'var'"); onlari
       tek tirnaga indirgemek icin cift tirnaklari at. */
    char clean[512];
    size_t j = 0;
    for (size_t i = 0; msg[i] && j + 1 < sizeof(clean); i++)
        if (msg[i] != '"') clean[j++] = msg[i];
    clean[j] = '\0';

    /* yylloc: bison'un hata aninda okudugu lookahead tokenin konumu. */
    int width = (yylloc.last_line == yylloc.first_line)
                    ? (yylloc.last_column - yylloc.first_column + 1) : 1;
    if (width < 1) width = 1;

    const char *help = diag_find_help(clean);
    char note[384];

    /* 1) Kapanmamis '{': dosya sonu, ya da bir ust-duzey anahtar kelimenin
          blok icinde beklenmedik gelmesi. Birlesik kaynakta bu, sonraki
          dosyanin metninin acik blok icine dusmesine yol acar. */
    static const char *const top_level[] = {
        "'fn'", "'efn'", "'extern'", "'struct'", "'enum'", "'use'",
        "'link'", "'header'", "'private'", NULL
    };
    int at_top = 0;
    if (strstr(clean, "unexpected")) {
        for (int i = 0; top_level[i]; i++)
            if (strstr(clean, top_level[i])) { at_top = 1; break; }
    }
    const char *uf = NULL;
    int ul = 0;
    if ((at_top || strstr(clean, "end of file")) && lex_unclosed_brace(&uf, &ul)) {
        snprintf(note, sizeof(note),
                 "'{' (%s:%d) acik kaldi ve kapatilmamis olabilir; bu blogu kapatmayi unutmus olabilirsiniz",
                 uf ? uf : "<input>", ul);
        help = note;
    } else {
        /* 2) Eksik ';': hatali token, bir onceki anlamli tokenin oldugu
              satirdan sonraki bir satirda. */
        int pl = 0, pe = 0;
        lex_prev_sig_token(&pl, &pe);
        if (pl > 0 && pl < yylloc.first_line && strstr(clean, "unexpected")) {
            snprintf(note, sizeof(note),
                     "satir %d'in sonunda ';' eksik olabilir (ifade yarim kalmis olabilir)", pl);
            help = note;
        }
    }

    diag_emit_at("parse error", g_src_file, yylloc.first_line, yylloc.first_column, width,
                 clean, NULL, help);
    g_syntax_error_count++;
}
