#!/usr/bin/env python3
"""Rastgele, tip-dogru rapidc programi ureticisi (sahiplik/bellek fuzzing'i icin).

Her deyim hem Rapid koduna hem de bir Python modeline yazilir. Model, dilin
tasarlandigi DEGER SEMANTIGINI temsil eder: her atama bagimsiz bir kopyadir.
Uretilen program ciktisi = modelin ciktisi olmali; derleyicinin sahiplik ve
paylasim kararlari bu semantigi bozarsa uyusmazlik gorulur.

Kullanim: gen.py <tohum> <cikti_dizini>   -> prog.rapid, prog.expected
"""
import copy
import os
import random
import sys


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.lines = []          # Rapid kodu
        self.out = []            # beklenen cikti satirlari
        self.scopes = [{}]       # ad -> (tur, model_degeri)
        self.counter = 0
        self.depth = 0

    # ---- yardimcilar ----
    def fresh(self, prefix):
        self.counter += 1
        return f"{prefix}{self.counter}"

    def emit(self, text):
        self.lines.append("    " * (self.depth + 1) + text)

    def visible(self, kind):
        names = []
        for sc in self.scopes:
            for n, (k, _) in sc.items():
                if k == kind:
                    names.append(n)
        return names

    def get(self, name):
        for sc in reversed(self.scopes):
            if name in sc:
                return sc[name][1]
        raise KeyError(name)

    def set(self, name, value):
        for sc in reversed(self.scopes):
            if name in sc:
                sc[name] = (sc[name][0], value)
                return
        raise KeyError(name)

    def declare(self, kind, value):
        name = self.fresh({"int": "i", "list": "l", "str": "s", "P": "p"}[kind])
        self.scopes[-1][name] = (kind, value)
        return name

    # ---- ifadeler: (rapid metni, model degeri) ----
    def int_expr(self, d=0):
        choices = ["lit", "lit"]
        if self.visible("int"):
            choices.append("var")
        if self.visible("list"):
            choices.append("len")
        if d < 2:
            choices.append("add")
        c = self.r.choice(choices)
        if c == "lit":
            v = self.r.randint(0, 9)
            return str(v), v
        if c == "var":
            n = self.r.choice(self.visible("int"))
            return n, self.get(n)
        if c == "len":
            n = self.r.choice(self.visible("list"))
            return f"len({n})", len(self.get(n))
        a, av = self.int_expr(d + 1)
        b, bv = self.int_expr(d + 1)
        return f"({a} + {b})", av + bv

    def list_expr(self):
        c = self.r.choice(["lit", "copy", "copy", "sumlist"]) if self.visible("list") else "lit"
        if c == "lit":
            vals = [self.r.randint(0, 9) for _ in range(self.r.randint(0, 3))]
            if not vals:
                return "[]", []
            return "[" + ", ".join(map(str, vals)) + "]", vals
        if c == "copy":
            n = self.r.choice(self.visible("list"))
            return n, copy.deepcopy(self.get(n))
        return self.list_expr()

    def str_expr(self, d=0):
        choices = ["lit"]
        if self.visible("str"):
            choices.append("var")
        if d < 1:
            choices.append("cat")
        c = self.r.choice(choices)
        if c == "lit":
            v = self.r.choice(["ab", "xy", "q", "hello", ""])
            return f'"{v}"', v
        if c == "var":
            n = self.r.choice(self.visible("str"))
            return n, self.get(n)
        a, av = self.str_expr(d + 1)
        b, bv = self.str_expr(d + 1)
        return f"({a} + {b})", av + bv

    def p_value(self):
        c = self.r.choice(["lit", "copy"]) if self.visible("P") else "lit"
        if c == "copy":
            n = self.r.choice(self.visible("P"))
            return n, copy.deepcopy(self.get(n))
        xs_src, xs = self.list_expr()
        nm_src, nm = self.str_expr()
        n_src, n = self.int_expr()
        return (f"P {{ xs: {xs_src}, name: {nm_src}, n: {n_src} }}",
                {"xs": xs, "name": nm, "n": n})

    # ---- deyimler ----
    def stmt_declare(self):
        k = self.r.choice(["int", "list", "str", "P", "P", "fieldlist", "strcall", "pcall"])
        if k == "int":
            src, v = self.int_expr()
            name = self.declare("int", v)
            self.emit(f"var {name}: int = {src};")
        elif k == "list":
            src, v = self.list_expr()
            name = self.declare("list", v)
            self.emit(f"var {name}: list<int> = {src};")
        elif k == "str":
            src, v = self.str_expr()
            name = self.declare("str", v)
            self.emit(f"var {name}: string = {src};")
        elif k == "fieldlist" and self.visible("P"):
            n = self.r.choice(self.visible("P"))
            v = copy.deepcopy(self.get(n)["xs"])
            name = self.declare("list", v)
            self.emit(f"var {name}: list<int> = {n}.xs;")
        elif k == "strcall":
            src, v = self.str_expr()
            name = self.declare("str", v + "!")
            self.emit(f"var {name}: string = sh({src});")
        elif k == "pcall":
            if self.visible("P") and self.r.random() < 0.5:
                n = self.r.choice(self.visible("P"))
                name = self.declare("P", copy.deepcopy(self.get(n)))
                self.emit(f"var {name}: P = pass({n});")
            else:
                ksrc, kv = self.int_expr()
                name = self.declare("P", {"xs": [kv, kv], "name": "m", "n": kv})
                self.emit(f"var {name}: P = mkp({ksrc});")
        else:
            src, v = self.p_value()
            name = self.declare("P", v)
            self.emit(f"var {name}: P = {src};")

    def stmt_assign(self):
        k = self.r.choice(["int", "list", "str", "field", "push", "pushfield", "pstruct", "pcall2", "scall"])
        if k == "int" and self.visible("int"):
            n = self.r.choice(self.visible("int"))
            src, v = self.int_expr()
            self.set(n, v)
            self.emit(f"{n} = {src};")
        elif k == "list" and self.visible("list"):
            n = self.r.choice(self.visible("list"))
            src, v = self.list_expr()
            self.set(n, v)
            self.emit(f"{n} = {src};")
        elif k == "str" and self.visible("str"):
            n = self.r.choice(self.visible("str"))
            src, v = self.str_expr()
            self.set(n, v)
            self.emit(f"{n} = {src};")
        elif k == "push" and self.visible("list"):
            n = self.r.choice(self.visible("list"))
            src, v = self.int_expr()
            self.get(n).append(v)
            self.emit(f"push({n}, {src});")
        elif k == "field" and self.visible("P"):
            n = self.r.choice(self.visible("P"))
            f = self.r.choice(["xs", "name", "n"])
            if f == "xs":
                src, v = self.list_expr()
            elif f == "name":
                src, v = self.str_expr()
            else:
                src, v = self.int_expr()
            self.get(n)[f] = v
            self.emit(f"{n}.{f} = {src};")
        elif k == "pstruct" and self.visible("P") and len(self.visible("P")) >= 2:
            a, b = self.r.sample(self.visible("P"), 2)
            self.set(a, copy.deepcopy(self.get(b)))
            self.emit(f"{a} = {b};")
        elif k == "pcall2" and self.visible("P"):
            n = self.r.choice(self.visible("P"))
            ksrc, kv = self.int_expr()
            self.set(n, {"xs": [kv, kv], "name": "m", "n": kv})
            self.emit(f"{n} = mkp({ksrc});")
        elif k == "scall" and self.visible("str"):
            n = self.r.choice(self.visible("str"))
            self.set(n, self.get(n) + "!")
            self.emit(f"{n} = sh({n});")
        elif k == "pushfield" and self.visible("P"):
            n = self.r.choice(self.visible("P"))
            src, v = self.int_expr()
            self.get(n)["xs"].append(v)
            self.emit(f"push({n}.xs, {src});")

    def stmt_print(self):
        k = self.r.choice(["int", "str", "len", "field", "grow", "sum", "upd"])
        if k == "int":
            src, v = self.int_expr()
            self.out.append(str(v))
            self.emit(f"io::out({src});")
        elif k == "str":
            src, v = self.str_expr()
            self.out.append(v)
            self.emit(f"io::out({src});")
        elif k == "len" and self.visible("list"):
            n = self.r.choice(self.visible("list"))
            self.out.append(str(len(self.get(n))))
            self.emit(f"io::out(len({n}));")
        elif k == "field" and self.visible("P"):
            n = self.r.choice(self.visible("P"))
            self.out.append(str(self.get(n)["n"]))
            self.emit(f"io::out({n}.n);")
        elif k == "grow" and self.visible("list"):
            # grow: parametreyi degistirir (kopya alinir); cagiran etkilenmez
            n = self.r.choice(self.visible("list"))
            cp = copy.deepcopy(self.get(n))
            cp.append(7)
            self.out.append(str(len(cp)))
            self.emit(f"io::out(grow({n}));")
        elif k == "upd" and self.visible("P"):
            # upd parametreyi degistirir; cagiranin P'si etkilenmez
            n = self.r.choice(self.visible("P"))
            self.out.append("3")
            self.emit(f"io::out(upd({n}));")
        elif k == "sum" and self.visible("list"):
            n = self.r.choice(self.visible("list"))
            self.out.append(str(sum(self.get(n))))
            self.emit(f"io::out(lensum({n}));")

    def stmt_if(self):
        if self.visible("int"):
            a, av = self.int_expr()
            b = self.r.randint(0, 9)
            cond, cv = f"{a} > {b}", av > b
        else:
            cond, cv = "1 == 1", True
        self.emit(f"if ({cond}) {{")
        self.block(lambda: self.body(), executes=cv)
        self.emit("}")

    def snapshot(self):
        return [{n: (k, copy.deepcopy(v)) for n, (k, v) in sc.items()} for sc in self.scopes]

    def restore(self, snap):
        for sc, saved in zip(self.scopes, snap):
            sc.clear()
            sc.update(saved)

    def stmt_while(self):
        # Govde kod olarak bir kez uretilir ve model'de bir kez calisir (tek
        # yineleme); bu, kod ile modelin tutarli kalmasini saglar.
        cn = self.fresh("c")
        self.scopes[-1][cn] = ("ctr", 0)   # sayac: rastgele atamalarin hedefi olmaz
        self.emit(f"var {cn}: int = 0;")
        self.emit(f"while ({cn} < 1) {{")
        self.block(lambda: self.body(), executes=True)
        self.set(cn, 1)
        self.emit(f"    {cn} = {cn} + 1;")
        self.emit("}")

    def block(self, inner, executes=True):
        """Blok uretir. executes=False ise kod yazilir ama model durumu ve cikti
        blok oncesine geri alinir (dal hic calismaz)."""
        self.depth += 1
        self.scopes.append({})
        snap = self.snapshot()[:-1]
        saved_out = list(self.out)
        inner()
        if not executes:
            self.restore(snap)
            self.out = saved_out
        self.scopes.pop()
        self.depth -= 1

    def body(self):
        n = self.r.randint(1, 4)
        for _ in range(n):
            self.statement(allow_block=self.depth < 2)
        return []

    def statement(self, allow_block=True):
        choices = ["declare", "declare", "assign", "print", "print"]
        if allow_block:
            choices += ["if", "while"]
        c = self.r.choice(choices)
        if c == "declare":
            self.stmt_declare()
        elif c == "assign":
            self.stmt_assign()
        elif c == "print":
            self.stmt_print()
        elif c == "if":
            self.stmt_if()
        elif c == "while":
            self.stmt_while()

    def program(self, n):
        for _ in range(n):
            self.statement(allow_block=True)

    def render(self):
        header = """struct P { xs: list<int>; name: string; n: int; }
fn grow(xs: list<int>): int {
    push(xs, 7);
    return len(xs);
}
fn lensum(xs: list<int>): int {
    var acc: int = 0;
    var j: int = 0;
    while (j < len(xs)) {
        acc = acc + xs[j];
        j++;
    }
    return acc;
}
fn mkp(k: int): P {
    var t: P = P { xs: [k, k], name: "m", n: k };
    return t;
}
fn pass(p: P): P {
    return p;
}
fn upd(p: P): int {
    p.n = 3;
    push(p.xs, 1);
    return p.n;
}
fn sh(s: string): string {
    return s + "!";
}
fn main() {
"""
        return header + "\n".join(self.lines) + "\n    return;\n}\n"


def main():
    seed = int(sys.argv[1])
    outdir = sys.argv[2]
    g = Gen(seed)
    g.program(g.r.randint(8, 22))
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, "prog.rapid"), "w") as f:
        f.write(g.render())
    with open(os.path.join(outdir, "prog.expected"), "w") as f:
        f.write("".join(line + "\n" for line in g.out))


if __name__ == "__main__":
    main()
