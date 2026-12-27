#ifndef CODEGEN_LLVM_H
#define CODEGEN_LLVM_H

#include "ast.h"

/* Direct LLVM IR code generator (no QBE IL stage). */
int codegen_emit_llvm(Program *prog, const char *out_path);
void codegen_llvm_set_freestanding(int on);
void codegen_llvm_set_reclaim(int on);

#endif
