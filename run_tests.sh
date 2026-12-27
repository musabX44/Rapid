#!/bin/bash
# Birlesik test kosucusu. Kullanim: ./run_tests.sh   (veya `make test`)
# Onkosul: `make` ile rapidc + runtime.o derlenmis, `clang` (veya llc) PATH'te.
# Arka uc LLVM'dir (tek arka uc); RAPIDC_TARGET=llvm geriye uyum icin kabul edilir.
#
# Kesfedilen testler: tests/m*/test_*.rapid ve examples/*.rapid
#  - Beklenen-hata testi: dosyada `// EXPECT-ERROR: <metin>` satiri(lari) varsa
#    derleme BASARISIZ olmali ve stderr her <metin>'i icermeli. Eski testler icin
#    acik bir eski-test listesi (FAIL_NAME_RE) de gecerli; bunlarda yalniz
#    "derleme basarisiz olmali" kontrol edilir. (Not: bazi eski testlerin adinda
#    `_error` gecse de aslinda derlenir; bu yuzden ad deseni degil liste kullanilir.)
#  - Normal test: derlenmeli. `.expected` varsa program calistirilip cikti
#    birebir karsilastirilir; yoksa sadece calisir (cokme/zaman asimi = hata).
#  - SKIP: dis bagimlilik isteyenler (libcurl/sqlite) -- asagidaki SKIP_RE.
# Ek olarak mevcut ozel kosucular (m38 enjeksiyon, m41 modul/std) calistirilir.
# Cikis kodu: herhangi bir FAIL varsa 1.

ROOT="$(cd "$(dirname "$0")" && pwd)"
RAPIDC="$ROOT/rapidc"
SKIP_RE='stdlib_net|sqlite_demo|kwlib|std_missing_use_error'  # son ikisi: -nostd gerekir, run_m41.sh kapsar
# --freestanding: bu testler libc fonksiyonu (strlen, printf, puts, labs, sqrt,
# ceil...) ya da libm'i extern olarak cagirir; libc'siz ikili bunlari linkleyemez.
# Beklenen davranis: link hatasi. Bunlar yalnizca gnu/musl modunda kosar.
FS_SKIP_RE='^(test_m54_std_misc|test_m63_libm|test_m49_header_libc|test_m27_extern_basic|test_m27_extern_void|test_m28_extern_firstclass|test_m28_extern_variadic_firstclass|test_m28_link_lib|test_m29_keyword_basic|test_m29_keyword_imported|test_m29_keyword_rename_error|test_m29_stdlib_math|test_m33_stdlib_string|test_m35_alias_extern|test_m35_alias_extern_two_modules|test_m35_cross_file_same_extern|test_m35_keyword_rename_variadic|test_m35_variadic_alias|test_m67_thread|test_m72_std_additions|test_m78_hash)$'
# --baremetal-x64: OS yok. Bilincli atlamalar:
#  - libc/libm extern'leri, dosya I/O, syscall(2), argc/argv/hasEnv/time
#    (bkz. docs/FREESTANDING.md, BAREMETAL.md).
BM_SKIP_RE='^(test_m72_std_additions)$'
FAIL_NAME_RE='extern_redecl_error|cross_file_conflict_error|dup_extern_same_file_error|fixed_array_removed_error|overload_same_sig_error|_reject$|inject_link_directive|alias_builtin_len'

[ -x "$RAPIDC" ] || { echo "rapidc yok: once 'make' calistirin"; exit 2; }
# RAPIDC_TARGET=baremetal-x64: ikililer qemu-system-x86_64'te calisir; derleme --baremetal-x64 ile.
if [ "${RAPIDC_TARGET:-}" = "baremetal-x64" ]; then
  command -v qemu-system-x86_64 >/dev/null || { echo "qemu-system-x86_64 PATH'te degil"; exit 2; }
fi

W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
if [ "${RAPIDC_TARGET:-}" = "musl" ]; then
  # musl modu: her derleme -target musl ile calisir (sarmalayici).
  printf '#!/bin/sh\nexec "%s" "$@" -target musl\n' "$RAPIDC" > "$W/rapidc-musl"
  chmod +x "$W/rapidc-musl"
  RAPIDC="$W/rapidc-musl"
fi
if [ "${RAPIDC_TARGET:-}" = "freestanding" ]; then
  # freestanding modu: her derleme --freestanding ile calisir (libc'siz ikili).
  printf '#!/bin/sh\nexec "%s" "$@" --freestanding\n' "$RAPIDC" > "$W/rapidc-fs"
  chmod +x "$W/rapidc-fs"
  RAPIDC="$W/rapidc-fs"
fi
if [ "${RAPIDC_TARGET:-}" = "baremetal-x64" ]; then
  # baremetal-x64 modu: her derleme --baremetal-x64 ile (x86_64, OS'siz ikili).
  printf '#!/bin/sh\nexec "%s" "$@" --baremetal-x64\n' "$RAPIDC" > "$W/rapidc-bmx64"
  chmod +x "$W/rapidc-bmx64"
  RAPIDC="$W/rapidc-bmx64"
fi
BOOT_DIR="$(cd "$(dirname "$0")" && pwd)/boot"

# Ikiliyi calistirir, stdout'unu basar, cikis kodunu dondurur.
# baremetal-x64: qemu isa-debug-exit ile cikis kodunu aktarir; zaman asimi 124.
# $2: stdin dosyasi (yoksa /dev/null). Testin yaninda .input varsa o kullanilir.
run_bin() {
  local in="${2:-/dev/null}"
  if [ "${RAPIDC_TARGET:-}" = "baremetal-x64" ]; then
    local img="$1.img"
    sh "$BOOT_DIR/make_image.sh" "$1" "$img" 2>/dev/null || return 125
    timeout 20 qemu-system-x86_64 -display none -monitor none -serial stdio -no-reboot \
      -device isa-debug-exit,iobase=0xf4,iosize=0x04 -m 128M -kernel "$img" <"$in" 2>/dev/null
    local st=$?
    [ $st -eq 124 ] && return 124
    if [ $((st & 1)) -eq 1 ]; then return $((st >> 1)); fi   # isa-debug-exit: (kod<<1)|1
    return $st
  else
    timeout 10 "$1" <"$in" 2>/dev/null
  fi
}
export RAPIDC BOOT_DIR
export -f run_bin
pass=0; fail=0; skip=0

report() { # durum ad [ayrinti]
  case "$1" in
    ok)   pass=$((pass+1)); [ -n "$VERBOSE" ] && echo "ok:   $2" ;;
    SKIP) skip=$((skip+1)); echo "SKIP: $2 ($3)" ;;
    FAIL) fail=$((fail+1)); echo "FAIL: $2 -- $3" ;;
  esac
}

for src in "$ROOT"/tests/m*/test_*.rapid "$ROOT"/examples/*.rapid; do
  [ -e "$src" ] || continue
  n="${src#$ROOT/}"; b=$(basename "$src" .rapid)
  if [[ "$b" =~ $SKIP_RE ]]; then report SKIP "$n" "dis bagimlilik veya ozel kosucu kapsiyor"; continue; fi
  if [ "${RAPIDC_TARGET:-}" = "freestanding" ] && [[ "$b" =~ $FS_SKIP_RE ]]; then report SKIP "$n" "libc/libm extern'i (libc'siz hedefte yok)"; continue; fi
  # m45 irq_timer: yalnizca --baremetal-x64 runtime'inda olan rf_irq_get_ticks'i ister.
  if [ "$b" = "test_m45_irq_timer" ] && [ "${RAPIDC_TARGET:-}" != "baremetal-x64" ]; then report SKIP "$n" "yalnizca --baremetal-x64 hedefinde var"; continue; fi
  case "${RAPIDC_TARGET:-}" in baremetal*) bm_on=1;; *) bm_on=0;; esac
  if [ "$bm_on" = 1 ] && [[ "$b" =~ $BM_SKIP_RE ]]; then report SKIP "$n" "baremetal: link/dosya/syscall/libc-less fark (BAREMETAL.md)"; continue; fi
  dir=$(dirname "$src")
  mapfile -t expects < <(grep -h '^// EXPECT-ERROR:' "$src" | sed 's|^// EXPECT-ERROR: *||')
  if [ ${#expects[@]} -gt 0 ] || [[ "$b" =~ $FAIL_NAME_RE ]]; then
    err=$(cd "$dir" && "$RAPIDC" "$(basename "$src")" -o "$W/a" 2>&1); rc=$?
    if [ $rc -eq 0 ]; then report FAIL "$n" "derleme hata vermeliydi"; continue; fi
    ok=1
    for e in "${expects[@]}"; do
      grep -qF -- "$e" <<<"$err" || { report FAIL "$n" "stderr'de beklenen metin yok: '$e'"; ok=0; break; }
    done
    [ $ok -eq 1 ] && report ok "$n"
    continue
  fi
  log=$(cd "$dir" && "$RAPIDC" "$(basename "$src")" -o "$W/a" 2>&1) || { report FAIL "$n" "derlenmedi: $(grep -v '^+' <<<"$log" | head -2 | tr '\n' ' ')"; continue; }
  inp="${src%.rapid}.input"; [ -f "$inp" ] || inp=/dev/null
  out=$(run_bin "$W/a" "$inp"); rc=$?
  if [ $rc -ge 124 ]; then report FAIL "$n" "calisma hatasi (rc=$rc)"; continue; fi
  exp="${src%.rapid}.expected"
  if [ -f "$exp" ]; then
    if [ "$out" = "$(cat "$exp")" ]; then report ok "$n"; else report FAIL "$n" "cikti .expected ile farkli"; fi
  else
    report ok "$n"
  fi
done

echo "--- ozel kosucular"
for r in "$ROOT"/tests/m38/run_inject_test.sh "$ROOT"/tests/m41/run_m41.sh "$ROOT"/tests/m66/run_m66.sh "$ROOT"/tests/m68/run_m68.sh "$ROOT"/tests/m69/run_m69.sh; do
  [ -x "$r" ] || [ -f "$r" ] || continue
  # bu koşucular ikilileri dogrudan calistirir; baremetal ikilisi qemu ister,
  # ve -l bayragi baremetal'de bilincli olarak reddedilir.
  if out=$(bash "$r" 2>&1); then report ok "$(basename "$r")"; [ -n "$VERBOSE" ] && echo "$out"
  else report FAIL "$(basename "$r")" "$(grep -E '^FAIL' <<<"$out" | head -3 | tr '\n' ';')"; fi
done

echo "=== gecti: $pass   basarisiz: $fail   atlandi: $skip"
[ $fail -eq 0 ]
