#!/bin/bash
# M73: dongu surumlemeli sinir denetimi eleme testleri (LLVM).
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RAPIDC="$ROOT/rapidc"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
fail=0; total=0
for be in llvm; do
    extra=()
    total=$((total+1))
    if "$RAPIDC" "$ROOT/tests/m73/test_m73_guard_ok.rapid" "${extra[@]}" -o "$W/ok" >"$W/err" 2>&1; then
        "$W/ok" >"$W/out" 2>&1
        if ! diff -u "$ROOT/tests/m73/test_m73_guard_ok.expected" "$W/out" >"$W/diff"; then
            echo "FAIL guard_ok/$be"; cat "$W/diff"; fail=$((fail+1))
        fi
    else
        echo "FAIL guard_ok/$be derleme"; cat "$W/err"; fail=$((fail+1))
    fi
    for name in test_m73_guard_oob test_m73_inc_not_last; do
        total=$((total+1))
        if ! "$RAPIDC" "$ROOT/tests/m73/$name.rapid" "${extra[@]}" -o "$W/neg" >"$W/err" 2>&1; then
            echo "FAIL $name/$be derleme"; cat "$W/err"; fail=$((fail+1)); continue
        fi
        "$W/neg" >"$W/out" 2>"$W/err2"; rc=$?
        if [ $rc -eq 0 ] || ! grep -q "out of bounds" "$W/err2"; then
            echo "FAIL $name/$be rc=$rc stderr=$(cat "$W/err2")"; fail=$((fail+1))
        fi
    done
done
echo "M73: $((total-fail))/$total passed"
[ $fail -eq 0 ]
