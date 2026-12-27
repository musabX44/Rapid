#!/usr/bin/env bash
# Sahiplik fuzzing'i: gen.py ile rastgele programlar uretir, her birini ASan
# (bellek hatasi + sizinti) altinda derleyip calistirir ve ciktiyi modelle karsilastirir.
#   ./fuzz/run_fuzz.sh [baslangic_tohum] [adet]
# Sorunlu programlar fuzz/failures/<tohum>/ altina kopyalanir.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
RAPIDC="$ROOT/rapidc"
START="${1:-1}"; COUNT="${2:-200}"
FAILDIR="$HERE/failures"
(cd "$ROOT" && make >/dev/null 2>&1) || { echo "derleyici derlenemedi"; exit 1; }

TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/asan"
printf '#!/bin/bash\nexec /usr/bin/cc -fsanitize=address -fno-omit-frame-pointer "$@"\n' > "$TMP/asan/cc"
chmod +x "$TMP/asan/cc"

ok=0; mismatch=0; memerr=0; genbad=0
for ((seed=START; seed<START+COUNT; seed++)); do
    d="$TMP/s$seed"
    python3 "$HERE/gen.py" "$seed" "$d" || { genbad=$((genbad+1)); continue; }
    if ! PATH="$TMP/asan:$PATH" "$RAPIDC" "$d/prog.rapid" -o "$d/bin" >"$d/compile.log" 2>&1; then
        # Uretici gecersiz bir program ciktiysa (sozdizimi/tip) bu bir derleyici hatasi degil.
        genbad=$((genbad+1)); mkdir -p "$FAILDIR/genbad_$seed"; cp "$d/prog.rapid" "$d/compile.log" "$FAILDIR/genbad_$seed/"
        continue
    fi
    out="$(ASAN_OPTIONS=detect_leaks=1 "$d/bin" 2>"$d/err" </dev/null)"
    if grep -q "AddressSanitizer\|LeakSanitizer" "$d/err"; then
        memerr=$((memerr+1)); mkdir -p "$FAILDIR/mem_$seed"; cp "$d/prog.rapid" "$d/err" "$FAILDIR/mem_$seed/"
        echo "MEM   seed $seed: $(grep -m1 -o 'ERROR: [A-Za-z]*Sanitizer: [a-z-]*\|detected memory leaks' "$d/err")"
    elif [ "$out" != "$(cat "$d/prog.expected")" ]; then
        mismatch=$((mismatch+1)); mkdir -p "$FAILDIR/out_$seed"; cp "$d/prog.rapid" "$d/prog.expected" "$FAILDIR/out_$seed/"
        echo "OUT   seed $seed: model/derleyici farkli"
    else
        ok=$((ok+1))
    fi
done
echo "== tohum $START..$((START+COUNT-1)): gecti=$ok  bellek_hatasi=$memerr  cikti_farki=$mismatch  gecersiz_uretim=$genbad"
[ $((memerr+mismatch)) -eq 0 ]
