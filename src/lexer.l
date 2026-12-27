%{
#include "ast.h"
#include "parser.tab.h"
void yyerror(const char *msg);
#include <string.h>
#include <errno.h>
#include <stdlib.h>

/* Tamsayi literali: ondalik, onaltilik (0x) ve ikili (0b) icin ortak. Alt
   cizgi (_) ayraci atilir. 2^63 ve uzeri -> UBIG (yalniz uint64), 2^64'ten
   buyuk -> INT_OVERFLOW (semantic/parse hatasi). */
static int lex_int_token(const char *digits, int base) {
    char clean[256];
    int n = 0;
    for (const char *p = digits; *p; p++) {
        if (*p == '_') continue;
        if (n >= (int)sizeof(clean) - 1) return INT_OVERFLOW_LITERAL;
        clean[n++] = *p;
    }
    clean[n] = '\0';
    if (n == 0) return INT_OVERFLOW_LITERAL;
    errno = 0;
    unsigned long long uv = strtoull(clean, NULL, base);
    yylval.num = (long)uv;
    if (errno == ERANGE) return INT_OVERFLOW_LITERAL;
    if (uv > 9223372036854775807ULL) return UBIG_LITERAL;
    return INT_LITERAL;
}

/* M5: decode a raw string literal's escape sequences (\n \t \" \\) into a
   freshly-allocated buffer. `raw` points at the char right after the opening
   quote, `len` is the length up to (not including) the closing quote. */
static char *decode_string_literal(const char *raw, int len) {
    char *buf = malloc(len + 1);
    int j = 0;
    for (int i = 0; i < len; i++) {
        if (raw[i] == '\\' && i + 1 < len) {
            i++;
            switch (raw[i]) {
                case 'n': buf[j++] = '\n'; break;
                case 't': buf[j++] = '\t'; break;
                case '"': buf[j++] = '"'; break;
                case '\\': buf[j++] = '\\'; break;
                default: buf[j++] = raw[i]; break;
            }
        } else {
            buf[j++] = raw[i];
        }
    }
    buf[j] = '\0';
    return buf;
}
%}

%option noyywrap
%option yylineno
%x COMMENT

%{
static int g_comment_depth = 0; /* ic ice blok yorum derinligi */
/* Konum takibi (diag.h icin): her eslesme, yylloc'u (bison'un %locations
   yapisi) ve sutun sayacini gunceller. yylineno, //@src isaretleriyle
   birlikte satiri zaten dogru tutar; sutun ise bu sayacla bulunur. Sekme
   bir karakter sayilir (diag.h caret'i sekmeleri koruyarak hizalar). */
static int g_col_pos = 0;
#define YY_USER_ACTION { \
    yylloc.first_line = yylineno; \
    yylloc.first_column = g_col_pos + 1; \
    { int _k; for (_k = 0; _k < yyleng; _k++) { \
        if (yytext[_k] == '\n') g_col_pos = 0; else g_col_pos++; } } \
    yylloc.last_line = yylineno; \
    yylloc.last_column = g_col_pos > 0 ? g_col_pos : 1; \
    if (yytext[0] != ' ' && yytext[0] != '\t' && yytext[0] != '\n' && yytext[0] != '\r' \
        && !(yytext[0] == '/' && yytext[1] == '/')) { \
        g_prev_sig_line = g_sig_line; g_prev_sig_endcol = g_sig_endcol; \
        g_sig_line = yylineno; g_sig_endcol = g_col_pos; } }

/* Son iki anlamli (bosluk/yorum olmayan) token: satir ve bitis sutunu. Hata
   aninda g_sig, bison'un lookahead'i olan tokendir; g_prev_sig bir oncekidir. */
static int g_sig_line = 0, g_sig_endcol = 0;
static int g_prev_sig_line = 0, g_prev_sig_endcol = 0;

/* Acik '{' yigini: her '{' icin dosya ve satir. Kapanmamis blogu, hata
   mesajinda gosterebilmek icin tutulur (birlesik kaynakta bir blok kapanmazsa
   sonraki dosyanin metni onun icine duser; gercek neden bu yigin ile bulunur). */
extern const char *g_src_file;
#define LEX_BRACE_MAX 256
typedef struct { const char *file; int line; } LexBrace;
static LexBrace g_lex_braces[LEX_BRACE_MAX];
static int g_lex_brace_n = 0;
static void lex_brace_push(void) {
    if (g_lex_brace_n < LEX_BRACE_MAX) {
        g_lex_braces[g_lex_brace_n].file = g_src_file;
        g_lex_braces[g_lex_brace_n].line = yylineno;
    }
    g_lex_brace_n++;
}
static void lex_brace_pop(void) { if (g_lex_brace_n > 0) g_lex_brace_n--; }
%}

DIGIT   [0-9]
ID      [a-zA-Z_][a-zA-Z0-9_]*

%%

[ \t\r\n]+          { /* skip whitespace */ }
"//@src "[0-9]+" ".*  { /* M42: modul birlestirmenin koydugu konum isareti: `//@src N dosya`.
                           Sonraki satir N numarali olsun (sondaki \n yylineno'yu artiracak). */
                        extern const char *g_src_file;
                        int n = 0, off = 0;
                        if (sscanf(yytext + 7, "%d %n", &n, &off) >= 1) {
                            yylineno = n - 1;
                            g_src_file = strdup(yytext + 7 + off);
                        } }
"//".*              { /* line comment */ }
"/\*"  { g_comment_depth = 1; BEGIN(COMMENT); }
<COMMENT>"/*"  { g_comment_depth++; }
<COMMENT>"\*/"  { if (--g_comment_depth <= 0) BEGIN(INITIAL); }
<COMMENT><<EOF>> { yyerror("unterminated block comment (missing */)"); g_comment_depth = 0; BEGIN(INITIAL); return 0; }
<COMMENT>.|\n  { /* block comment body */ }

"try"               { return TRY; }
"catch"             { return CATCH; }
"fail"              { return FAIL; }
"defer"             { return DEFER; }
"thread"            { return THREAD; }
"error::"{ID}       { yylval.str = strdup(yytext + 7); return ERRNAME; }
"extern"            { return EXTERN; }
"pure"              { return PURE; }
"volatile"         { return VOLATILE; }
"memory"           { return MEMORY; }
"link"              { return LINK; }
"header"            { return HEADER; }
"efn"               { return EFN; }
"fn"                { return FN; }
"var"               { return VAR; }
"const"             { return CONST; }
"return"            { return RETURN; }
"void"              { return VOID; }
"null"              { return NULLTOK; } /* null pointer literal */
"sizeof"            { return SIZEOF; }
"true"              { yylval.num = 1; return BOOL_LITERAL; }
"false"             { yylval.num = 0; return BOOL_LITERAL; }
"int"               { return INT_TYPE; }
"bool"              { return BOOL_TYPE; }
"string"            { return STRING_TYPE; }
"byte"               { return BYTE_TYPE; }
"char"               { return CHAR_TYPE; }
"int8"               { return INT8_TYPE; }
"int16"              { return INT16_TYPE; }
"int32"              { return INT32_TYPE; }
"int64"              { return INT64_TYPE; }
"uint8"              { return UINT8_TYPE; }
"uint16"             { return UINT16_TYPE; }
"uint32"             { return UINT32_TYPE; }
"uint64"             { return UINT64_TYPE; }
"f32x8"              { return F32X8_TYPE; }
"f64x4"              { return F64X4_TYPE; }
"f64x8"              { return F64X8_TYPE; }
"i32x8"              { return I32X8_TYPE; }
"i64x4"              { return I64X4_TYPE; }
"i64x8"              { return I64X8_TYPE; }
"u32x8"              { return U32X8_TYPE; }
"u8x32"              { return U8X32_TYPE; }
"float"              { return FLOAT_TYPE; }
"double"             { return DOUBLE_TYPE; }
"struct"            { return STRUCT; }
"enum"              { return ENUM; }
"list"              { return LIST; }
"if"                { return IF; }
"else"              { return ELSE; }
"while"             { return WHILE; }
"do"                { return DO; }
"for"               { return FOR; }
"in"                { return IN; }
"break"             { return BREAK; }
"continue"          { return CONTINUE; }
"match"             { return MATCH; }
"switch"            { return SWITCH; }
"case"              { return CASE; }
"default"           { return DEFAULT; }

"use"               { return USE; }
"as"                { return AS; }
"private"           { return PRIVATE; }

"io"                { return IO; }
"::"                { return COLONCOLON; }
"=>"                { return FATARROW; }
"."                 { return DOT; }

"=="                { return EQ; }
"!="                { return NE; }
"<="                { return LE; }
">="                { return GE; }
"<"                 { return LT; }
">"                 { return GT; }
"++"                { return INC; }
"--"                { return DEC; }
"..."               { return ELLIPSIS; }
"&&"                { return ANDAND; }
"||"                { return OROR; }
"<<"                { return SHL; }
">>"                { return SHR; }
"+="                { return PLUSEQ; }
"-="                { return MINUSEQ; }
"*="                { return STAREQ; }
"/="                { return SLASHEQ; }
"%="                { return PERCENTEQ; }
"&="                { return AMPEQ; }
"|="                { return PIPEEQ; }
"^="                { return CARETEQ; }
"<<="               { return SHLEQ; }
">>="               { return SHREQ; }
"^^="               { return POWEQ; }
"^^"                { return POW; }
"+"                 { return PLUS; }
"-"                 { return MINUS; }
"*"                 { return STAR; }
"/"                 { return SLASH; }
"%"                 { return PERCENT; }
"^"                 { return CARET; }
"|"                 { return PIPE; }
"&"                 { return AMPERSAND; }
"!"                 { return BANG; }

'\\n'               { yylval.num = '\n'; return CHAR_LITERAL; }
'\\t'               { yylval.num = '\t'; return CHAR_LITERAL; }
'\\''               { yylval.num = '\''; return CHAR_LITERAL; }
'\\\\'              { yylval.num = '\\'; return CHAR_LITERAL; }
'[^\\']'            { yylval.num = yytext[1]; return CHAR_LITERAL; }
{DIGIT}+"."{DIGIT}+  { yylval.fnum = atof(yytext); return FLOAT_LITERAL; }
0[xX][0-9a-fA-F_]+  { return lex_int_token(yytext + 2, 16); }
0[bB][01_]+         { return lex_int_token(yytext + 2, 2); }
{DIGIT}(_?{DIGIT})* { return lex_int_token(yytext, 10); }
\"([^"\\]|\\.)*\"   {
                        yylval.str = decode_string_literal(yytext + 1, yyleng - 2);
                        return STRING_LITERAL;
                    }
{ID}                { yylval.str = strdup(yytext); return IDENT; }

"("                 { return LPAREN; }
")"                 { return RPAREN; }
"{"                 { lex_brace_push(); return LBRACE; }
"}"                 { lex_brace_pop(); return RBRACE; }
"["                 { return LBRACKET; }
"]"                 { return RBRACKET; }
":"                 { return COLON; }
";"                 { return SEMICOLON; }
"="                 { return ASSIGN; }
","                 { return COMMA; }

.                   { fprintf(stderr, "lexer: unexpected character '%s' at line %d\n", yytext, yylineno); }

%%

/* En icteki hala kapanmamis '{' (yoksa 0). Hata aninda cagrilir. */
int lex_unclosed_brace(const char **file, int *line) {
    if (g_lex_brace_n <= 0 || g_lex_brace_n > LEX_BRACE_MAX) return 0;
    *file = g_lex_braces[g_lex_brace_n - 1].file;
    *line = g_lex_braces[g_lex_brace_n - 1].line;
    return 1;
}

/* Lookahead'den bir onceki anlamli tokenin satiri ve bitis sutunu. */
void lex_prev_sig_token(int *line, int *endcol) {
    *line = g_prev_sig_line;
    *endcol = g_prev_sig_endcol;
}
