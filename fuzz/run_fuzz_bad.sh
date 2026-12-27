#!/usr/bin/env bash
# M66 negatif fuzzing: bilerek hatali bellek erisimleri runtime tarafindan
# yakalanmali; program sifirdan farkli cikisla durmali, beklenen hata metnini
# yazmali ve ASan hatasi olusmamali.
#   ./fuzz/run_fuzz_bad.sh [baslangic_tohum] [adet]
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
RAPIDC="$ROOT/rapidc"
START="${1:-1}"; COUNT="${2:-40}"
FAILDIR="$HERE/failures"
(cd "$ROOT" && make >/dev/null 2>&1) || { echo "derleyici derlenemedi"; exit 1; }

TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/asan"
printf '#!/bin/bash\nexec /usr/bin/cc -fsanitize=address -fno-omit-frame-pointer "$@"\n' > "$TMP/asan/cc"
chmod +x "$TMP/asan/cc"

ok=0; miss=0; crash=0; genbad=0
for ((seed=START; seed<START+COUNT; seed++)); do
    d="$TMP/s$seed"
    python3 "$HERE/gen_mem.py" bad "$seed" "$d" || { genbad=$((genbad+1)); continue; }
    if ! PATH="$TMP/asan:$PATH" "$RAPIDC" "$d/prog.rapid" -o "$d/bin" >"$d/compile.log" 2>&1; then
        genbad=$((genbad+1)); mkdir -p "$FAILDIR/badgenbad_$seed"; cp "$d/prog.rapid" "$d/compile.log" "$FAILDIR/badgenbad_$seed/"
        continue
    fi
    out="$(ASAN_OPTIONS=detect_leaks=0 timeout 8 "$d/bin" 2>"$d/err" </dev/null)"; rc=$?
    if grep -q "AddressSanitizer" "$d/err"; then
        crash=$((crash+1)); mkdir -p "$FAILDIR/badasan_$seed"; cp "$d/prog.rapid" "$d/err" "$FAILDIR/badasan_$seed/"
        echo "ASAN  seed $seed ($(cat "$d/prog.bad")): denetim kacmis"
    elif [ $rc -eq 0 ] || [ $rc -ge 124 ] || ! grep -qF -- "$(cat "$d/prog.expect")" "$d/err" || ! grep -qF "rapidc: runtime error:" "$d/err"; then
        miss=$((miss+1)); mkdir -p "$FAILDIR/bad_$seed"; cp "$d/prog.rapid" "$d/err" "$FAILDIR/bad_$seed/"
        echo "MISS  seed $seed ($(cat "$d/prog.bad")): rc=$rc stderr=$(head -c 120 "$d/err" | tr '\n' ' ')"
    else
        ok=$((ok+1))
    fi
done
echo "== mem bad tohum $START..$((START+COUNT-1)): yakalandi=$ok  kacirilan=$miss  asan=$crash  gecersiz_uretim=$genbad"
[ $((miss+crash)) -eq 0 ]
