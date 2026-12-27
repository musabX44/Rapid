# Rapid: `--release` optimization profile

Enabled with `rapidc program.rapid -o program --release`. Goal: bring the
runtime speed of the produced binary close to Rust/clang `-O3`.

## What changes

- The LLVM/clang step uses `-O3` instead of `-O2`.
- `-march=native` (CPU-specific instruction sets; AVX2/AVX-512 used if present).
- `-fomit-frame-pointer` (more registers, smaller stack frames).
- On Linux, `-flto=thin` (cross-function inlining and dead-code elimination
  across the whole module, together with `--gc-sections`).
- On Windows, LTO is enabled when `ld.lld` (the LLVM linker) is available
  (`-fuse-ld=lld -flto=thin`); if `ld.lld` is missing, LTO is skipped and
  `-O3 + march=native` still apply. `ld.lld` is installed from MSYS2 with
  `pacman -S mingw-w64-ucrt-x86_64-lld`.

## Limits

- The runtime (`runtime.c`) is still built with `-O2` (`Makefile`); `--release`
  affects only the user program's IR. Runtime hot-path optimization (alloc,
  string concat, list push) is a later stage.
- Generation tags (memory safety) and bounds checks stay active in release mode;
  the "zero cost" claim holds only for accesses proven at compile time.
- Debug info (`-g`) stays in the compiler binary; it is not added to the
  produced program (it never was).

## Next steps (plan)

1. Rebuild runtime hot paths with `-O3 -march=native` and measure.
2. PGO (profile-guided optimization): collect a profile with `rapidc --profile`,
   apply it with `--release`.
3. SIMD auto-vectorization report (clang `-Rpass=loop-vectorize`).
4. Benchmark suite (`bench/`) and CI comparison.