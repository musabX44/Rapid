#!/bin/bash
# M69: hiz optimizasyonlari guvenligi bozmamali.
#  - Sicak aralik onbellegi: free sonrasi erisim hala use-after-free olmali.
#  - Isaretci sinir disi / negatif indeks hala temiz hata vermeli.
#  - Liste buyutme (yerinde realloc), dilim gorunumu ve push hizli yolu dogru olmali.
RAPIDC="${RAPIDC:-$(cd "$(dirname "$0")/../.." && pwd)/rapidc}"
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
    if [ $rc -ne 0 ] && [ $rc -ne 124 ] && [ $rc -ne 139 ] && grep -qF -- "$want" <<<"$err"; then
        echo "ok:   $name"
    else
        echo "FAIL: $name (rc=$rc, stderr='$err')"; fail=1
    fi
}
check_bad hot_uaf "use after free" \
'fn main() { var p: int* = alloc(16); var i: int = 0; while (i < 100) { p[0] = i; i++; } free(p); io::out(p[0]); }'
check_bad hot_oob "unsafe memory access" \
'fn main() { var p: int* = alloc(16); p[0] = 1; p[1] = 2; var i: int = 0; while (i < 100) { io::out(p[0]); i++; } io::out(p[2]); }'
check_bad hot_negative "unsafe memory access" \
'fn main() { var p: int* = alloc(16); p[0] = 1; io::out(p[0]); var i: int = -1; io::out(p[i]); }'
check_bad hot_interior_oob "unsafe memory access" \
'fn main() { var p: int* = alloc(16); p[0] = 1; p[1] = 2; var q: int* = p + 1; io::out(q[0]); io::out(q[1]); }'
check_bad const_div_zero "division or remainder by zero" \
'fn main() { var x: int = 5; var y: int = 0; io::out(x / y); }'
# Gecerli kullanim: buyuyen liste, dilim gorunumu ve push hizli yolu.
cat > good.rapid <<'EOF'
fn main() {
    var xs: list<int> = [];
    var i: int = 0;
    while (i < 200000) { push(xs, i % 1000); i++; }
    io::out(len(xs));
    io::out(xs[0]);
    io::out(xs[199999]);
    var sum: int = 0;
    for (var j: int = 0; j < len(xs); j++) { sum = sum + xs[j]; }
    io::out(sum);
    var l: list<int> = [1, 2, 3];
    var v: int[] = l;
    push(l, 4);
    push(l, 5);
    io::out(len(v));
    io::out(len(l));
    io::out(v[2]);
    io::out(l[4]);
    return;
}
EOF
if "$RAPIDC" good.rapid -o good >/dev/null 2>&1 && [ "$(./good)" = "$(printf '200000\n0\n999\n99900000\n3\n5\n3\n5')" ]; then
    echo "ok:   list_grow_slice_push"
else
    echo "FAIL: list_grow_slice_push"; fail=1
fi
exit $fail
