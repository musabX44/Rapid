#!/bin/bash
# M68: hiz + guvenlik testleri.
#  - Derleme zamani sabit katlama ve hizli sinir denetimi dogru sonuc vermeli.
#  - Bozuk erisimler (null string indeksleme, liste/dilim/string sinir disi)
#    calisma zamaninda temiz hata ile durmali; sessiz bellek hatasi olmamali.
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
check_bad null_string_index "unsafe memory access (null string)" \
'fn main() { var s: string = null; io::out(s[0]); }'
check_bad null_string_index_dyn "unsafe memory access (null string)" \
'fn main() { var s: string = "abc"; var i: int = 1; s = null; io::out(s[i]); }'
check_bad list_oob "out of bounds" \
'fn main() { var a: list<int> = [1, 2]; var i: int = 5; io::out(a[i]); }'
check_bad list_negative "out of bounds" \
'fn main() { var a: list<int> = [1, 2]; var i: int = -1; io::out(a[i]); }'
check_bad slice_oob "out of bounds" \
'fn main() { var a: int[] = [1, 2]; var i: int = 2; io::out(a[i]); }'
check_bad string_oob "out of bounds" \
'fn main() { var s: string = "ab"; var i: int = 3; io::out(s[i]); }'
# Gecerli son indeks erisimleri (NUL dahil) hata vermemeli.
ok_src='fn main() { var s: string = "ab"; io::out(s[2] == 0); var a: list<int> = [7, 8]; io::out(a[1]); var b: int[] = [9]; io::out(b[0]); }'
printf '%s\n' "$ok_src" > ok.rapid
if "$RAPIDC" ok.rapid -o ok >/dev/null 2>&1 && [ "$(./ok)" = "$(printf '1\n8\n9')" ]; then
    echo "ok:   valid_indexes"
else
    echo "FAIL: valid_indexes"; fail=1
fi
exit $fail
