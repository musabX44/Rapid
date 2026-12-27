#!/usr/bin/env bash
# Derleyici saglamligi mutasyon fuzzing'i: mevcut test/example kaynaklarini
# rastgele bozar, rapidc'yi ASan+UBSan ile derler ve her mutanti kisitli
# sureyle derler. Kabul edilen bozuk program normal hata vermeli; ASan/UBSan,
# sinyal (segfault/abort) veya zaman asimi = hata.
#   ./fuzz/run_mutate.sh [adet] [tohum]
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
COUNT="${1:-300}"; SEED="${2:-1}"
FAILDIR="$HERE/failures"
(cd "$ROOT" && make >/dev/null 2>&1) || { echo "derleyici derlenemedi"; exit 1; }

TMP="$(mktemp -d)"; trap 'rm -rf "$TMP" "$ROOT/rapidc-asan"' EXIT
ASAN="$ROOT/rapidc-asan"
/usr/bin/cc -fsanitize=address,undefined -g -I"$ROOT/src" -I"$ROOT/build" \
    -o "$ASAN" "$ROOT/src/main.c" "$ROOT/src/ast.c" "$ROOT/src/semantic.c" \
    "$ROOT/src/codegen.c" "$ROOT/src/var_struct_map.c" "$ROOT/src/module.c" \
    "$ROOT/src/cheader.c" "$ROOT/src/legalize_arm64.c" \
    "$ROOT/build/parser.tab.c" "$ROOT/build/lexer.yy.c" >"$TMP/build.log" 2>&1 \
    || { echo "asan derleyici derlenemedi"; tail -5 "$TMP/build.log"; exit 1; }

mapfile -t CORPUS < <(find "$ROOT/tests" "$ROOT/examples" -name '*.rapid' -size -80k | sort)
[ ${#CORPUS[@]} -gt 0 ] || { echo "kaynak bulunamadi"; exit 1; }

python3 - "$SEED" "$COUNT" "$TMP" "${CORPUS[@]}" <<'PY'
import random, os, sys
seed, count, tmp = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
files = sys.argv[4:]
r = random.Random(seed)
tokens = ["fn", "main", "var", "int", "*", "&", "(", ")", "{", "}", ";",
          "alloc", "free", "struct", "list", "if", "while", "for", "return",
          "=", "+", "-", "\"x\"", "0", "1", "null", "true", "else", "use",
          "extern", "enum", "switch", "case", "break", "byte", "string"]
for i in range(count):
    src = open(r.choice(files), encoding="utf-8", errors="replace").read()
    data = bytearray(src.encode("utf-8", "replace"))
    for _ in range(r.randint(1, 6)):
        if not data:
            break
        op = r.randrange(6)
        pos = r.randrange(len(data))
        if op == 0:
            del data[pos:pos + r.randint(1, 12)]
        elif op == 1:
            data[pos:pos] = (" " + r.choice(tokens) + " ").encode()
        elif op == 2:
            data[pos:pos] = r.choice(tokens).encode()
        elif op == 3:
            data[pos] = r.randrange(256)
        elif op == 4 and len(data) > 20:
            del data[r.randrange(len(data) // 2):]
        else:
            lines = data.split(b"\n")
            if len(lines) > 1:
                j = r.randrange(len(lines))
                lines.insert(j, lines[r.randrange(len(lines))])
                data = bytearray(b"\n".join(lines))
    with open(os.path.join(tmp, f"mut{i}.rapid"), "wb") as f:
        f.write(data)
PY

ok=0; rejected=0; bad=0
for ((i=0; i<COUNT; i++)); do
    f="$TMP/mut$i.rapid"
    out="$(timeout 5 env ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 "$ASAN" "$f" -o "$TMP/bin" 2>"$TMP/err" </dev/null)"; rc=$?
    if grep -q "AddressSanitizer\|runtime error:.*sanitize\|UndefinedBehaviorSanitizer\|SUMMARY: AddressSanitizer" "$TMP/err" || [ $rc -ge 128 ] || [ $rc -eq 124 ]; then
        bad=$((bad+1)); mkdir -p "$FAILDIR/mut_${SEED}_$i"; cp "$f" "$TMP/err" "$FAILDIR/mut_${SEED}_$i/"
        echo "CRASH mut $i: rc=$rc $(grep -m1 'ERROR:\|runtime error' "$TMP/err" | head -c 140)"
    elif [ $rc -eq 0 ]; then
        ok=$((ok+1))
    else
        rejected=$((rejected+1))
    fi
done
echo "== mutasyon tohum $SEED adet $COUNT: derlendi=$ok  hata_verdi=$rejected  cokme/sanitizer=$bad"
[ $bad -eq 0 ]
