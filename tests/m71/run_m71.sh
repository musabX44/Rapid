#!/bin/bash
# M71: --reclaim (nesil etiketli bellek geri kazanimi) guvenlik testleri.
# Bes guvenlik hatasi varsayilan mod ile --reclaim modunda ayni tani mesajini
# vermeli; ayrica serbest birakilip yeniden kullanilan blokta eski pointer
# (eski nesil) use-after-free olarak yakalanmali. Tek arka uc: LLVM.
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RAPIDC="$ROOT/rapidc"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
fail=0; total=0
check_case() {
    local name="$1" expect="$2"; shift 2
    local src="$ROOT/tests/m71/$name.rapid"
    for mode in default reclaim; do
        local extra=(); [ "$mode" = reclaim ] && extra+=(--reclaim)
        total=$((total+1))
        if ! "$RAPIDC" "$src" "${extra[@]}" -o "$W/bin" >"$W/out" 2>"$W/err"; then
            echo "FAIL $name/$mode: derleme basarisiz"; cat "$W/err"; fail=$((fail+1)); continue
        fi
        "$W/bin" >"$W/stdout" 2>"$W/stderr"; local rc=$?
        if [ $rc -ne 1 ] || ! grep -q -- "$expect" "$W/stderr"; then
            echo "FAIL $name/$mode: rc=$rc stderr=$(cat "$W/stderr")"; fail=$((fail+1))
        fi
    done
}
check_case case_index_oob "invalid or out-of-bounds pointer"
check_case case_null "invalid or out-of-bounds pointer"
check_case case_uaf "use after free"
check_case case_double_free "double free"
check_case case_bad_ptr_arith "invalid free (interior pointer)"
check_case case_reuse_generation "use after free"
echo "M71: $((total-fail))/$total passed"
[ $fail -eq 0 ]
