# Rapid: `--baremetal-x64` target

Compiles the program as a standalone x86_64 binary that runs without an
operating system. Unlike `--freestanding`, which still depends on the Linux
syscall ABI and the Linux `_start` convention, baremetal-x64 carries its own
entry point, linker script, serial-port driver, IRQ timer and syscall emulation.

Target hardware: **QEMU pc** (`qemu-system-x86_64`).

> Note: the QBE backend was removed. The old `--baremetal` (AArch64) target is
> no longer supported; the `--baremetal` flag reports an explicit error.

## Usage

```sh
make                       # compiler + runtime-baremetal-x86_64.o
./rapidc program.rapid --baremetal-x64 -o program.elf
sh boot/make_image.sh program.elf program.img
qemu-system-x86_64 -display none -monitor none -serial stdio -no-reboot \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 -m 128M -kernel program.img
```

Requirements:
- `clang` (or `llc`) — for the LLVM backend
- `qemu-system-x86_64` (`apt install qemu-system-x86`)

Tests: `make test-baremetal-x64` (or `RAPIDC_TARGET=baremetal-x64 bash run_tests.sh`).
The test runner executes each binary under QEMU; the exit code is forwarded via
`isa-debug-exit`. If a test has an `.input` file next to it, its contents are
fed to stdin (the serial port).

## Layout

| File | Purpose |
|---|---|
| `src/platform_baremetal_x86_64.h` | serial port, RTC, heap, timer, exit, `_start` |
| `src/runtime_baremetal_x64.c` | combined unit of `runtime_freestanding.c` + `libc_baremetal.c` |
| `src/libc_baremetal.c` | subset of libc/libm |
| `src/irq_baremetal_x64.c` | IRQ timer (`rf_irq_get_ticks`) |
| `src/baremetal_x86_64.ld` | linker script |
| `boot/make_image.sh` | multiboot image builder |
| `tests/m45/` | IRQ/timer test (on the `--baremetal-x64` target) |
| `tests/m60/` | stdin (serial port) test, with `.input` |
| `tests/m61/` | regression test for an extern `string` call whose result is discarded |
| `tests/m62/` | `free` coalescing test |

## Limits

- **The generation-tagged memory model (default) is not available on this
  target**; `alloc` and `free` work directly on the heap.
- **External libraries:** `libcurl` (`std/net.rapid`) and `sqlite3`
  (`ffi/sqlite3.rapid`) cannot be used.
- **No threads**, no command-line arguments, no environment variables.
- **Clock:** the CMOS RTC (ports 0x70/0x71) is read; `time()` returns a real
  Unix second (2000–2099).
- **Test status:** `qemu-system-x86_64` was not available in this environment,
  so the `RAPIDC_TARGET=baremetal-x64` suite was not run here; the target is
  built with the LLVM backend.