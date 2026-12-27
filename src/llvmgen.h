#ifndef LLVMGEN_H
#define LLVMGEN_H

/* Direct LLVM IR emitter API used by codegen_llvm.c. */
#include "rc_types.h"

void ll_init(const char *runtime_ll_path);
void ll_finish(const char *out_path);

const char *ll_strf(const char *fmt, ...);

void ll_register_func(const char *name, char retcls, int nparams, const char *pcls_str);

void ll_func_begin(const char *name, char retcls, int export_, int nparams,
                   const char *pcls, const char *const *pslots);
void ll_func_start(void);
void ll_func_end(void);

void ll_label(int id);
void ll_label_hlt(int id);
void ll_jmp(int id);
void ll_jnz(const char *cond, int tl, int fl);
void ll_hlt(void);
void ll_ret(char cls, const char *op);

void ll_assign(const char *dest, char cls, const char *mnem, int nops, ...);
void ll_store(const char *mnem, const char *src, const char *addr);

void ll_call_begin(const char *dest, char retcls, const char *callee);
void ll_call_arg(char cls, const char *val);
void ll_call_variadic(void);
void ll_call_end(void);

void ll_gbegin(const char *name, int align, int export_);
void ll_gbytes(const char *s, int len, int nul);
void ll_gint(int bits, long long v);
void ll_gfloat(double v);
void ll_gdouble(double v);
void ll_gzero(rc_i64 n);
void ll_gsym(const char *name);
void ll_gptr_zero(void);
void ll_gend(void);

#endif

/* ASM modifier support: set before ll_call_begin, read in emit_call. */
extern int g_call_asm_modifiers;
