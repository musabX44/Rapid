# Rapid: `--freestanding` target

Compiles the program as a libc-free, static Linux x86_64 binary. Hosted libc,
crt0 and libgcc are not linked; the entry point is `_start` inside
`runtime_freestanding.c`. All system interaction goes through syscalls directly.

This differs from `-target musl`: musl is still a libc (only static). `--freestanding`
uses no libc at all. The two cannot be combined.

## Usage

    rapidc program.rapid --freestanding -o program
    ./program

Requirements: `runtime-freestanding.o` must have been built by `make` (x86_64 Linux).
On other architectures the compiler reports an explicit error.

## Supported

- `io::out` (string, int, byte, float, double), `io::in`, `io::open/read/write/close/errno`
- `toInt`, `toString`, `toDouble`, `toFloat`, `len`, `push`, `listCopy`, string `+` and comparison
- Lists, strings, slices (`T[]`, struct slices, global slices) and `alloc`/`free` memory management
- Slice safety: constant indices checked at compile time; normal builds make no
  region-register call on slice access, dynamic indices keep a single bounds
  comparison; compile-error tests (`tests/m64/test_m64_slice_const_*`)
- Error handling (`!T`, `try`, `catch`)
- C code that does not depend on libc (the C helper layer was removed; `header`
  only reads prototypes)
- `syscall` (standard library) — a symbol that replaces libc's `syscall(2)`

## Not supported

- `extern fn` to libc/libm functions (`strlen`, `printf`, `puts`, `sqrt`, ...).
  These fail at link time; you must link your own C code in your own build step.
- `link "m"`, `link "curl"`, `link "sqlite3"` and similar libc-dependent libraries.
- `std/math.rapid` (depends on libm).
- High-resolution clock functions in `std/sys.rapid` (`sys::Time::ClockNs`,
  `sys::Time::ClockMs`, `sys::Time::NowNs`): they use libc `clock_gettime`;
  not available on a libc-free target.
- `--reclaim`: the experimental memory mode is specific to the hosted/musl
  runtime; on this target the compiler rejects the flag with an explicit error.
- Non-integer exponent `**` (e.g. `a ** 0.5`): fails at runtime, exit code 1.

## Known differences (vs. hosted runtime)

- `toString(double)` always uses 15 significant digits; the hosted runtime's
  round-trip check is absent. Example: `toString(0.1 + 0.2)` gives
  `0.30000000000000004` on hosted, `0.3` on freestanding.
- Floating-point formatting (`%g`-like) uses decimal scaling. It matches glibc
  for ordinary values; the last digit may differ for very large/small values.
- `free` merges adjacent free blocks; `malloc` splits the first fitting block.
  Suitable for short-lived and medium-scale programs.
- Output is buffered, but flushed on runtime errors and on exit.
  (On the hosted runtime a directory-boundary error called `_exit` without
  flushing the buffer, so piped stdout could be lost; this does not happen on
  freestanding.)

## Test

    make test-freestanding

This runs the test suite with `--freestanding`. Tests that depend on libc/libm
(and `test_m72_std_additions`, which uses `clock_gettime`) are skipped via the
`FS_SKIP_RE` list in `run_tests.sh`; the rest must produce the same expected
output as in gnu mode. Full run (including slice/struct-slice tests):
139 passed, 0 failed, 24 skipped.