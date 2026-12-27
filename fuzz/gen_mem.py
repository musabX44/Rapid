#!/usr/bin/env python3
"""M66 bellek guvenligi fuzzing ureteci.

Kullanim:
    gen_mem.py safe <tohum> <dizin>   -> prog.rapid, prog.expected
    gen_mem.py bad  <tohum> <dizin>   -> prog.rapid, prog.expect, prog.bad

safe modda model, ham isaretci/alloc/free islemlerinin beklenen ciktisini
hesaplar; program ASan altinda calisir, cikti modelle karsilastirilir ve
runtime guvenlik hatasi vermemelidir. bad modda tek bir bilincli ihlal
uretilir; program runtime hatasiyla durmali ve beklenen metni yazmalidir.
"""
import os
import random
import sys


HEADER = """use "std/std.rapid";
struct Data { a: int; b: int; }
struct Holder { d: Data*; n: int; }
var gv: int = 3;
fn sum_range(p: int*, start: int, count: int): int {
    var acc: int = 0;
    for (var i: int = start; i < start + count; i++) {
        acc = acc + p[i];
    }
    return acc;
}
fn bump_first(p: int*): int {
    p[0] = p[0] + 1;
    return p[0];
}
fn set_pp(pp: int**, v: int): int {
    **pp = v;
    return **pp;
}
fn swap_vals(a: int*, b: int*): int {
    var t: int = *a;
    *a = *b;
    *b = t;
    return *a + *b;
}
fn bad_local(): int* {
    var x: int = 7;
    return &x;
}
"""


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.lines = []
        self.out = []
        self.c = 0

    def fresh(self, p):
        self.c += 1
        return f"{p}{self.c}"

    def emit(self, s):
        self.lines.append("    " + s)

    def emit_out(self, expr, val):
        self.emit(f"io::out({expr});")
        self.out.append(str(val))

    # ---- bloklar ----
    def global_block(self):
        v = self.r.randint(0, 40)
        g = self.fresh("g")
        self.emit(f"var {g}: int* = &gv;")
        self.emit(f"*{g} = {v};")
        self.emit_out("gv", v)
        self.emit(f"*{g} = *{g} + 2;")
        self.emit_out("gv", v + 2)

    def local_block(self):
        v = self.r.randint(1, 80)
        name = self.fresh("lv")
        self.emit(f"var {name}: int = {v};")
        p = self.fresh("lp")
        self.emit(f"var {p}: int* = &{name};")
        self.emit(f"*{p} = {v + 5};")
        self.emit_out(name, v + 5)
        self.emit_out(f"*{p}", v + 5)
        b = self.fresh("b")
        bv = self.r.randint(33, 90)
        self.emit(f"var {b}: byte = {bv};")
        bp = self.fresh("bp")
        self.emit(f"var {bp}: byte* = &{b};")
        self.emit(f"*{bp} = {bv};")
        iv = self.fresh("iv")
        self.emit(f"var {iv}: int = {b};")
        self.emit_out(iv, bv)

    def bytes_block(self):
        n = self.r.randint(4, 12)
        p = self.fresh("bp")
        self.emit(f"var {p}: byte* = alloc({n});")
        arr = [self.r.randint(33, 90) for _ in range(n)]
        for i, v in enumerate(arr):
            self.emit(f"{p}[{i}] = {v};")
        i = self.r.randrange(n)
        iv = self.fresh("bi")
        self.emit(f"var {iv}: int = {p}[{i}];")
        self.emit_out(iv, arr[i])
        off = self.r.randrange(n)
        q = self.fresh("bq")
        self.emit(f"var {q}: byte* = {p} + {off};")
        self.emit_out(f"{q} - {p}", off)
        iv2 = self.fresh("bi")
        self.emit(f"var {iv2}: int = *{q};")
        self.emit_out(iv2, arr[off])
        j = self.r.randrange(n - off)
        w = self.r.randint(33, 90)
        self.emit(f"{q}[{j}] = {w};")
        arr[off + j] = w
        iv3 = self.fresh("bi")
        self.emit(f"var {iv3}: int = {p}[{off + j}];")
        self.emit_out(iv3, arr[off + j])
        if self.r.random() < 0.6:
            self.emit(f"free({p});")

    def field_block(self):
        va = self.r.randint(1, 20)
        vb = self.r.randint(1, 20)
        d = self.fresh("d")
        self.emit(f"var {d}: Data = Data {{ a: {va}, b: {vb} }};")
        field = self.r.choice(["a", "b"])
        fv = self.r.randint(30, 99)
        fp = self.fresh("fp")
        self.emit(f"var {fp}: int* = &{d}.{field};")
        self.emit(f"*{fp} = {fv};")
        if field == "a":
            va = fv
        else:
            vb = fv
        self.emit_out(f"{d}.a", va)
        self.emit_out(f"{d}.b", vb)
        h = self.fresh("h")
        self.emit(f"var {h}: Holder = Holder {{ d: &{d}, n: {va + vb} }};")
        self.emit_out(f"{h}.n", va + vb)

    def array_block(self):
        n = self.r.randint(3, 8)
        p = self.fresh("p")
        nn = self.fresh("n")
        arr = [self.r.randint(0, 20) for _ in range(n)]
        self.emit(f"var {nn}: int = {n};")
        self.emit(f"var {p}: int* = alloc({nn} * 8);")
        for i, v in enumerate(arr):
            self.emit(f"{p}[{i}] = {v};")
        ptrs = []
        has_pp = False
        for _ in range(self.r.randint(5, 11)):
            op = self.r.choice([
                "write", "write", "read", "newptr", "deref", "advance",
                "sum", "bump", "swap", "pp", "loop", "loop_mod", "diff",
            ])
            if op == "write":
                i = self.r.randrange(n)
                v = self.r.randint(0, 99)
                self.emit(f"{p}[{i}] = {v};")
                arr[i] = v
            elif op == "read":
                i = self.r.randrange(n)
                self.emit_out(f"{p}[{i}]", arr[i])
            elif op == "newptr":
                off = self.r.randrange(n)
                q = self.fresh("q")
                self.emit(f"var {q}: int* = {p} + {off};")
                ptrs.append([q, off])
            elif op == "deref":
                if not ptrs:
                    continue
                q, off = self.r.choice(ptrs)
                if self.r.random() < 0.5:
                    self.emit_out(f"*{q}", arr[off])
                else:
                    v = self.r.randint(0, 99)
                    self.emit(f"*{q} = {v};")
                    arr[off] = v
            elif op == "advance":
                if not ptrs:
                    continue
                q, off = self.r.choice(ptrs)
                if off + 1 < n:
                    self.emit(f"{q}++;")
                    off += 1
                    # ptrs icindeki kaydi guncelle
                    for item in ptrs:
                        if item[0] == q:
                            item[1] = off
                    self.emit_out(f"*{q}", arr[off])
                    self.emit_out(f"{q} - {p}", off)
            elif op == "sum":
                s = self.r.randrange(n)
                cnt = self.r.randint(1, n - s)
                self.emit_out(f"sum_range({p}, {s}, {cnt})", sum(arr[s:s + cnt]))
            elif op == "bump":
                if not ptrs:
                    off = self.r.randrange(n)
                    q = self.fresh("q")
                    self.emit(f"var {q}: int* = {p} + {off};")
                    ptrs.append([q, off])
                else:
                    q, off = self.r.choice(ptrs)
                self.emit_out(f"bump_first({q})", arr[off] + 1)
                arr[off] += 1
            elif op == "swap":
                if not ptrs:
                    off = self.r.randrange(n)
                    q = self.fresh("q")
                    self.emit(f"var {q}: int* = {p} + {off};")
                    ptrs.append([q, off])
                if len(ptrs) < 2:
                    off = self.r.randrange(n)
                    q = self.fresh("q")
                    self.emit(f"var {q}: int* = {p} + {off};")
                    ptrs.append([q, off])
                a, b = self.r.sample(ptrs, 2)
                qa, oa = a
                qb, ob = b
                self.emit_out(f"swap_vals({qa}, {qb})", arr[oa] + arr[ob])
                arr[oa], arr[ob] = arr[ob], arr[oa]
            elif op == "pp":
                if not has_pp:
                    pp = self.fresh("pp")
                    self.emit(f"var {pp}: int** = &{p};")
                    has_pp = pp
                v = self.r.randint(0, 99)
                self.emit_out(f"set_pp({has_pp}, {v})", v)
                arr[0] = v
            elif op == "loop":
                acc = self.fresh("acc")
                self.emit(f"var {acc}: int = 0;")
                self.emit(f"for (var {acc}i: int = 0; {acc}i < {nn}; {acc}i++) {{")
                self.emit(f"    {acc} = {acc} + {p}[{acc}i];")
                self.emit("}")
                self.emit_out(acc, sum(arr))
            elif op == "loop_mod":
                li = self.fresh("mi")
                self.emit(f"for (var {li}: int = 0; {li} < 3; {li}++) {{")
                self.emit(f"    {p}[0] = {p}[0] + 1;")
                self.emit("}")
                arr[0] += 3
                self.emit_out(f"{p}[0]", arr[0])
            elif op == "diff":
                off = self.r.randrange(n)
                q = self.fresh("qd")
                self.emit(f"var {q}: int* = {p} + {off};")
                self.emit_out(f"{q} - {p}", off)
                if self.r.random() < 0.5:
                    ptrs.append([q, off])
        if self.r.random() < 0.65:
            self.emit(f"free({p});")
        # else: bilerek sizdirilan blok (cikista otomatik temizlenmeli)

    def safe_program(self):
        self.global_block()
        self.local_block()
        self.field_block()
        self.bytes_block()
        for _ in range(self.r.randint(2, 4)):
            self.array_block()

    def bad_program(self):
        cat = self.r.choice([
            "dangling", "dangling", "uaf_read", "uaf_write", "oob_write",
            "oob_read", "neg_index", "double_free", "interior_free",
            "null_deref", "ptr_end",
        ])
        n = self.r.randint(2, 6)
        if cat == "dangling":
            self.emit("var bp: int* = bad_local();")
            self.emit_out("*bp", 7)
            exp = "unsafe memory access"
        elif cat == "uaf_read":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit("p[0] = 5;")
            self.emit("free(p);")
            self.emit_out("p[0]", 5)
            exp = "use after free"
        elif cat == "uaf_write":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit("free(p);")
            self.emit("p[0] = 9;")
            self.emit_out("1", 1)
            exp = "use after free"
        elif cat == "oob_write":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit(f"p[{n}] = 1;")
            self.emit_out("1", 1)
            exp = "unsafe memory access"
        elif cat == "oob_read":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit(f"io::out(p[{n}]);")
            exp = "unsafe memory access"
        elif cat == "neg_index":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit_out("p[0 - 1]", 0)
            exp = "unsafe memory access"
        elif cat == "double_free":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit("free(p);")
            self.emit("free(p);")
            self.emit_out("1", 1)
            exp = "double free"
        elif cat == "interior_free":
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit("var q: int* = p + 1;")
            self.emit("free(q);")
            self.emit_out("1", 1)
            exp = "invalid free"
        elif cat == "null_deref":
            self.emit("var p: int* = null;")
            self.emit_out("*p", 0)
            exp = "unsafe memory access"
        else:  # ptr_end
            self.emit(f"var p: int* = alloc({n * 8});")
            self.emit(f"var q: int* = p + {n};")
            self.emit_out("*q", 0)
            exp = "unsafe memory access"
        return cat, exp

    def render(self):
        return HEADER + "fn main() {\n" + "\n".join(self.lines) + "\n    return;\n}\n"


def main():
    mode = sys.argv[1]
    seed = int(sys.argv[2])
    outdir = sys.argv[3]
    g = Gen(seed)
    os.makedirs(outdir, exist_ok=True)
    if mode == "safe":
        g.safe_program()
        with open(os.path.join(outdir, "prog.expected"), "w") as f:
            f.write("".join(x + "\n" for x in g.out))
    elif mode == "bad":
        cat, exp = g.bad_program()
        with open(os.path.join(outdir, "prog.expect"), "w") as f:
            f.write(exp + "\n")
        with open(os.path.join(outdir, "prog.bad"), "w") as f:
            f.write(cat + "\n")
    else:
        raise SystemExit("mod: safe|bad")
    with open(os.path.join(outdir, "prog.rapid"), "w") as f:
        f.write(g.render())


if __name__ == "__main__":
    main()
