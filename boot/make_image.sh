#!/bin/sh
# Kullanim: make_image.sh <kernel64.elf> <cikti.img>
# 64-bit ELF'i ham ikiliye cevirir, 32-bit multiboot stub'ina gomer, QEMU -kernel icin ELF32 uretir.
set -e
K="$1"; OUT="$2"
D="$(cd "$(dirname "$0")" && pwd)"
TMP="${OUT}.work"
mkdir -p "$TMP"
objcopy -O binary "$K" "$TMP/kernel64.bin"
ABS="$(cd "$TMP" && pwd)/kernel64.bin"
sed "s#@KERNEL@#$ABS#" "$D/stub_x86_64.s.in" > "$TMP/stub.s"
as --32 "$TMP/stub.s" -o "$TMP/stub.o"
ld -m elf_i386 -T "$D/stub.ld" "$TMP/stub.o" -o "$OUT"
rm -rf "$TMP"
