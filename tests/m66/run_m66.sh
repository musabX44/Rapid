#!/bin/bash
# M66: calisma zamani bellek guvenligi testleri. Her bozuk program derlenmeli,
# calisirken sifirdan farkli cikisla ve beklenen hata metniyle durmali.
RAPIDC="${RAPIDC:-$(cd "$(dirname "$0")/../.." && pwd)/rapidc}"
HERE="$(cd "$(dirname "$0")" && pwd)"
case "${RAPIDC_TARGET:-}" in baremetal*) echo "ok:   baremetal hedefte atlandi"; exit 0;; esac
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cd "$W" || exit 1
fail=0
check_bad() { # ad, beklenen stderr parcasi, kaynak
    local name="$1" want="$2" src="$3"
    printf '%s\n' "$src" > "$name.rapid"
    if ! "$RAPIDC" "$name.rapid" -o "$name" >/dev/null 2>&1; then
        echo "FAIL: $name (derlenmedi)"; fail=1; return
    fi
    err=$(timeout 5 "./$name" 2>&1 >/dev/null); rc=$?
    if [ $rc -ne 0 ] && grep -qF -- "$want" <<<"$err"; then
        echo "ok:   $name"
    else
        echo "FAIL: $name (rc=$rc, stderr='$err')"; fail=1
    fi
}
check_bad dangling "unsafe memory access" 'use "std/std.rapid";
fn bad(): int* { var x: int = 5; return &x; }
fn main() { var p: int* = bad(); io::out(*p); }'
check_bad uaf "use after free" 'use "std/std.rapid";
fn main() { var p: int* = alloc(16); *p = 9; free(p); io::out(*p); }'
check_bad double_free "double free" 'use "std/std.rapid";
fn main() { var p: int* = alloc(16); free(p); free(p); io::out(1); }'
check_bad oob "unsafe memory access" 'use "std/std.rapid";
fn main() { var p: int* = alloc(16); p[2] = 1; io::out(1); }'
check_bad interior_free "invalid free" 'use "std/std.rapid";
fn main() { var p: int* = alloc(16); var q: int* = p + 1; free(q); io::out(1); }'
exit $fail
