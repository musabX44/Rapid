#!/usr/bin/env bash
# M66 uygulama testlerini ASan + LeakSanitizer altinda derleyip calistirir ve
# beklenen ciktiyi karsilastirir.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
RAPIDC="$ROOT/rapidc"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/asan"
printf '#!/bin/bash\nexec /usr/bin/cc -fsanitize=address -fno-omit-frame-pointer "$@"\n' > "$TMP/asan/cc"
chmod +x "$TMP/asan/cc"
pass=0; fail=0
for src in "$ROOT"/tests/m66/test_m66_app_*.rapid; do
    [ -e "$src" ] || continue
    b="$(basename "$src" .rapid)"
    if ! PATH="$TMP/asan:$PATH" "$RAPIDC" "$src" -o "$TMP/$b" >"$TMP/$b.log" 2>&1; then
        echo "FAIL: $b (derlenmedi)"; fail=$((fail+1)); continue
    fi
    out="$(ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 10 "$TMP/$b" 2>"$TMP/$b.err" </dev/null)"; rc=$?
    if grep -q "AddressSanitizer\|LeakSanitizer" "$TMP/$b.err" || [ $rc -ne 0 ]; then
        echo "FAIL: $b (ASan/rc=$rc)"; head -3 "$TMP/$b.err"; fail=$((fail+1)); continue
    fi
    exp="${src%.rapid}.expected"
    if [ -f "$exp" ] && [ "$out" != "$(cat "$exp")" ]; then
        echo "FAIL: $b (cikti farki)"; fail=$((fail+1)); continue
    fi
    echo "ok:   $b"; pass=$((pass+1))
done
echo "== uygulama ASan: gecti=$pass  basarisiz=$fail"
[ $fail -eq 0 ]
