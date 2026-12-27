#!/usr/bin/env bash
# M66 bellek-guvenligi fuzzing'i (gecerli programlar): ASan + LeakSanitizer
# altinda derle/calistir, ciktiyi modele karsilastir. Runtime guvenlik hatasi,
# ASan hatasi, sizinti veya cikti farki = hata.
#   ./fuzz/run_fuzz_mem.sh [baslangic_tohum] [adet]
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
RAPIDC="$ROOT/rapidc"
START="${1:-1}"; COUNT="${2:-100}"
FAILDIR="$HERE/failures"
(cd "$ROOT" && make >/dev/null 2>&1) || { echo "derleyici derlenemedi"; exit 1; }

TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/asan"
printf '#!/bin/bash\nexec /usr/bin/cc -fsanitize=address -fno-omit-frame-pointer "$@"\n' > "$TMP/asan/cc"
chmod +x "$TMP/asan/cc"

ok=0; memerr=0; mismatch=0; genbad=0
for ((seed=START; seed<START+COUNT; seed++)); do
    d="$TMP/s$seed"
    python3 "$HERE/gen_mem.py" safe "$seed" "$d" || { genbad=$((genbad+1)); continue; }
    if ! PATH="$TMP/asan:$PATH" "$RAPIDC" "$d/prog.rapid" -o "$d/bin" >"$d/compile.log" 2>&1; then
        genbad=$((genbad+1)); mkdir -p "$FAILDIR/memgenbad_$seed"; cp "$d/prog.rapid" "$d/compile.log" "$FAILDIR/memgenbad_$seed/"
        continue
    fi
    out="$(ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 8 "$d/bin" 2>"$d/err" </dev/null)"; rc=$?
    if grep -q "AddressSanitizer\|LeakSanitizer" "$d/err" || [ $rc -ne 0 ]; then
        memerr=$((memerr+1)); mkdir -p "$FAILDIR/mem_$seed"; cp "$d/prog.rapid" "$d/err" "$FAILDIR/mem_$seed/"
        echo "MEM   seed $seed: rc=$rc $(grep -m1 -o 'ERROR: [A-Za-z]*Sanitizer: [a-z-]*\|detected memory leaks\|rapidc: runtime error[^\\n]*' "$d/err")"
    elif [ "$out" != "$(cat "$d/prog.expected")" ]; then
        mismatch=$((mismatch+1)); mkdir -p "$FAILDIR/memout_$seed"; cp "$d/prog.rapid" "$d/prog.expected" "$FAILDIR/memout_$seed/"
        echo "OUT   seed $seed: model/derleyici farkli"
    else
        ok=$((ok+1))
    fi
done
echo "== mem safe tohum $START..$((START+COUNT-1)): gecti=$ok  bellek_hatasi=$memerr  cikti_farki=$mismatch  gecersiz_uretim=$genbad"
[ $((memerr+mismatch)) -eq 0 ]
