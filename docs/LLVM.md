# LLVM backend (`--llvm`)

Rapid's only code generator is LLVM. `src/codegen_llvm.c` emits LLVM IR
instructions directly from the AST, and `src/llvmgen.c` renders them as LLVM
IR text. The QBE backend (`codegen.c`, `qbe2llvm.c`, `legalize_arm64.c`,
`qbe-patches/`) was removed; the `--llvm` flag is accepted for backward
compatibility and has no effect.

```
Path: .rapid → lexer → parser → AST → semantic → codegen_llvm.c → llvmgen.c → LLVM IR → clang -O2 → .s → cc
```

`codegen.c`, `qbe2llvm.c` and the `qbe` tool were removed; they are not used
in the build.

## Usage

Requirement: `clang` (or `llc`) on PATH. Set `RAPIDC_CLANG=/path/clang` for
a different clang.

```sh
make    # if clang is present, builds runtime-llvm.ll / runtime-freestanding-llvm.ll / runtime-musl-llvm.ll
./rapidc program.rapid -o program    # compile with the LLVM backend
./program

./rapidc program.rapid --emit-llvm -o program.ll   # write only LLVM IR (runtime embedded)
```

The `--llvm` flag is accepted for backward compatibility (no effect).

## How it works

- The single code generator is `src/codegen_llvm.c`. There is no `fprintf(out, ...)`
  text-line writing in this file; every operation becomes a direct LLVM backend
  call such as `ll_assign`, `ll_store`, `ll_call_begin/arg/end`, `ll_jmp`,
  `ll_jnz`, `ll_ret`, `ll_label`, `ll_gbegin/...`.
- `src/llvmgen.c` takes these structural calls and produces LLVM IR. Temporary
  values and variables live in `alloca` slots at function entry; LLVM `-O2`
  promotes them to registers. `i64` slots hold the `l`-class integers; `inttoptr`
  is used where an address is needed, `ptrtoint` where an address value is
  needed. Runtime/libc signatures are read from `runtime-llvm.ll`; arguments
  are converted accordingly when a parameter type is `ptr`.
- QBE `phi` nodes are lowered to a `%__pred` slot holding the previous block
  number on entry to each block, plus a `select` chain; there is no edge splitting.
- Function calls: direct calls to `$f_*`, `$rapidc_*`, `$printf` and similar
  symbols, and indirect calls through a closure record, are supported.
- **Runtime inlining:** when `clang` is available, `make` builds `runtime-llvm.ll`,
  `runtime-freestanding-llvm.ll` and `runtime-musl-llvm.ll` from `src/runtime.c`
  and `src/runtime_freestanding.c`. `rapidc --llvm` uses this IR to read call
  signatures and to embed function definitions into the program module. Runtime
  functions (with a few exceptions) are converted to `internal` linkage; `clang -O2`
  optimizes the whole module together, inlines the `rapidc_*` helpers at call
  sites and drops unused ones. Therefore `runtime.o` is not passed to the link
  step. If the runtime IR file is missing (no `clang` during `make`), the
  compiler links `runtime.o` separately; that path also works.
- Global data: `llvmgen.c` writes byte arrays (`[N x i8]`), numeric tables and
  address tables (`[N x ptr]`) directly as LLVM global constants.
- The compiler invokes `clang -O2 [-ffreestanding -fno-builtin] -fno-addrsig
  -Wno-override-module -x ir -S`; if `clang` is missing, it uses
  `llc -O2 -filetype=asm`.

## Support and limits

- Target: x86-64 Linux (the triple `x86_64-pc-linux-gnu` is written into the IR).
  `--baremetal` (AArch64) is rejected with `--llvm`.
- The `--freestanding` and `-target musl` flows are preserved; runtime IR is
  built for both targets and embedded into the module.
- All internal functions use the `i64`/`i32`/`float`/`double`/`void` ABI;
  pointer parameters are converted to `ptr` only at the runtime/libc boundary.
  The source language's pointer types are preserved as local `alloca ptr` slots
  and inter-function parameter/return types (M70); `ptr`/`i64` conversion
  happens only where the C ABI boundary or `ptrtoint`/`inttoptr` requires it.
- Runtime IR is produced from `runtime.c` at `-O0`; the real optimization and
  inlining happen in the `clang -O2` step.

## Verification

- hosted (glibc): `RAPIDC_TARGET=llvm bash run_tests.sh` — 163 passed,
  0 failed, 4 skipped (slice and struct-slice tests included).
- `--freestanding`: 139 passed, 0 failed, 24 skipped; `test_m72_std_additions`,
  which uses `clock_gettime`, is skipped.
- `-target musl` (musl 1.2.4, static): verified with `make test-musl` where
  musl-gcc is available; the musl target uses the same runtime and slice code
  generation as hosted.
- Slice access: no region-register call in normal builds; zero checks for
  indices proven at compile time, a single unsigned comparison for dynamic
  indices. The generation-tagged memory model is on by default, so the full
  check path is always active.
- Generation-tagged memory model (default; `--reclaim` is a no-op): 10M
  alloc/free peak RSS 13.6 MB; five safety tests run via `tests/m71/run_m71.sh`.
  Generation tags are stripped with `shl 16`/`shr 16` on `extern fn` arguments
  (FFI boundary).
- The build runs without `qbe` on PATH (QBE backend removed); no `fprintf(out`
  remains in `codegen_llvm.c`.
- When `runtime-llvm.ll` was temporarily removed, the build and run completed
  without error using the separate `runtime.o` link path.
- `test_m45_irq_timer` is skipped on other targets because it needs the
  `rf_irq_get_ticks` symbol found only in the `--baremetal-x64` runtime.