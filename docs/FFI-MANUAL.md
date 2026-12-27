# rapidc FFI guide

This document explains end to end the three ways to reach C libraries from the
Rapid language — `extern fn`, `keyword`, and the header reader — in the order
"what it does / how it is defined / how it is used / why it was designed this
way". They were added without touching compiler source (`parser.y`, `semantic.c`,
`codegen.c`); all of them are either a direct grammar rule (`extern fn`) or a
purely textual shortcut built on top of it (`keyword`).

---

## Contents

1. [What FFI is and why it exists](#1-what-ffi-is-and-why-it-exists)
2. [Layer 1: `extern fn` — the foundation](#2-layer-1-extern-fn--the-foundation)
3. [`link "..."` — linking libraries](#3-link---linking-libraries)
4. [Layer 2: `keyword` — shortcut](#4-layer-2-keyword--shortcut)
5. [`keyword` rename: name ≠ C symbol](#5-keyword-rename-name--c-symbol)
6. [Layer 3: header reader — importing C prototypes](#6-layer-3-header-reader--importing-c-prototypes)
7. [Build: `-obj` and `-l` flags](#7-build--obj-and--l-flags)
8. [Which layer to choose when](#8-which-layer-to-choose-when)
9. [Limits and known pitfalls](#9-limits-and-known-pitfalls)
10. [End-to-end example: libm](#10-end-to-end-example-libm)
11. [End-to-end example: libc via header](#11-end-to-end-example-libc-via-header)

---

## 1) What FFI is and why it exists

**FFI** (Foreign Function Interface) is the ability of Rapid code to call a
function that was not written in Rapid (compiled from C).

**Why it is needed:** rapidc is a small language on its own. Large parts of
file I/O, math functions (`sqrt`, `sin`, `fabs`...), network access (libcurl),
databases (sqlite3) have been written and tested in C libraries for decades.
Rewriting them from scratch in rapidc is far more expensive than binding
directly to the existing C ABI (Application Binary Interface — the contract
for how functions are called in memory).

**How it is possible:** rapidc compiles code to LLVM IR, then to native
x86-64 assembly, and in the final step links with the system `cc`
(see the pipeline in `README.md`: `.rapid → AST → LLVM IR → clang → cc → ELF64`).
A C-compiled `.o`/`.so` can be included in the same `cc` link step, so all
rapidc has to do at compile time is say "look for this symbol externally".
`extern fn` is exactly that.

---

## 2) Layer 1: `extern fn` — the foundation

### What it does

`extern fn` tells rapidc: "this function is not defined in my source; it lives
somewhere on the C side, and its signature is this." You write no body (`{ ... }`),
because the code already exists on the C side.

### How it is defined

```
extern fn <name>(<param>: <type>, ...): <return_type>;
```

Example:

```
extern fn sqrt(x: double): double;
extern fn strlen(s: string): int;
extern fn printf(fmt: string, ...): int;   // varargs
extern fn exit(code: int): void;
```

Rules (from the `extern_decl` rule in `parser.y`):

- No body, terminated with `;` (instead of the `{ ... }` block of a normal `fn`).
- The return type is **always written explicitly** — the "void if omitted"
  shortcut of a normal `fn` does not exist for `extern fn`; even a void return
  must be written as `: void`. Why: for a signature coming from outside,
  silently assuming void can produce a build that quietly mismatches the real
  C signature — explicit writing reduces the error margin.
- The last parameter may be `...` for varargs (`printf` example) — but this
  is exclusive to `extern fn`; normal `fn`/`efn` cannot take varargs (there is
  a separate `extern_param_list` grammar branch in `parser.y`, independent of
  the plain `param_list`, precisely for this).

### How it is used

Once defined, it is called like an ordinary function — there is no difference
for the caller:

```
extern fn sqrt(x: double): double;
link "m";

fn main() {
    io::out(sqrt(2.0));   // 1.41421
}
```

### Why it was designed this way

- **It requires no new case in codegen.** `extern fn` enters semantic.c's
  signature registry (Pass 1) like a normal function, and codegen calls it as
  `$<name>` — exactly like a `fn` you wrote in Rapid. The only difference:
  rapidc does not generate a body for this name, leaves the symbol **undefined**,
  and assumes it will come from outside; at link time `cc` finds and binds it
  in libc/the given library.
- **Signature checking is done, but the body is not verified.** rapidc checks
  that the argument type is `double` in `sqrt(2.0)` (semantic.c), but it
  cannot know that `sqrt` actually behaves that way — that depends entirely on
  you writing the correct signature. A wrong signature (e.g. writing `int`
  where `double` is expected) compiles but reads/writes corrupt data at
  runtime — this is the universal risk of C FFI, not specific to rapidc.
- **It can be used as a first-class value (M28).** An `extern fn` name can be
  assigned to a variable without being called and invoked indirectly
  (`var f = printf; f("hello");`), just like normal `fn`s — because it enters
  the signature registry through the same path, this comes for free.

---

## 3) `link "..."` — linking libraries

### What it does

If a symbol like `sqrt` lives in `libm` rather than `libc`, you must tell the
linker to also link `libm` — just like writing `cc prog.c -lm`. The `link "m";`
directive does exactly that.

### How it is defined / used

```
link "m";     // linked as -lm
```

It can be written anywhere in the file, in any order (it is a declaration, it
does not affect code flow). Multiple `link` directives are allowed; each
becomes a separate `-l<name>` flag.

### Why it was designed this way

`link` does not even produce an AST node — when the parser sees it, it adds
it to `g_program.link_libs` (which `main.c` turns into `-l<name> -l<name> ...`
on the final `cc` command line). So `link` lives at the "build instruction"
layer, which codegen knows nothing about — you do not have to add `-lm` to
the `Makefile` or the `cc` command line by hand.

---

## 4) Layer 2: `keyword` — shortcut

### What it does

Writing `extern fn` + (if needed) `link` for a frequently used C function
means repeating the same two lines over and over. `keyword` collapses them
into a single line — a purely textual shortcut. It adds no compiler behavior;
it only reduces the number of lines you have to write.

### How it is defined

```
keyword <name>(<param>: <type>, ...): <return_type> => extern "<C_symbol>" [from "<library>"];
```

Example:

```
keyword sqrt(x: double): double => extern "sqrt" from "m";
keyword strlen(s: string): int  => extern "strlen";
keyword printf(fmt: string, ...): int => extern "printf";
keyword exit(code: int): void => extern "exit";
```

### How it is used

Once defined, `name` is called as if it were one of Rapid's own built-in
commands:

```
fn main() {
    io::out(sqrt(2.0));         // 1.41421
    io::out(strlen("hello"));   // 5
    printf("number: %ld\n", 42);
    exit(0);
}
```

The `from "library"` part is optional — without it, only symbols already
implicitly linked in libc (such as `strlen`, `printf`, `exit`) can be targeted.

### Why it was designed this way: the "pure text macro" principle

This is `keyword`'s most important design decision: **the compiler source
(lexer/parser/semantic/codegen) is not touched at all.** A `keyword`
declaration is recognized in a text-expansion pass (`module.c: expand_keyword_decls`)
that runs at the very end of module merging, just before the source is handed
to the lexer, and is **expanded word for word** into the already existing
`extern fn` + `link` syntax:

```
keyword sqrt(x: double): double => extern "sqrt" from "m";
```

becomes, before the lexer ever sees it:

```
link "m";
extern fn sqrt(x: double): double;
```

Therefore `keyword` requires no new token, no new AST node, no new
semantic-check branch and no new codegen case — argument type checking at call
sites, the `$<name>` codegen and the `-l<library>` link flag are all inherited
verbatim from the existing `extern fn`/`link` machinery. `keyword` is not "a
new feature"; it is "an automatic combination of two existing features".

---

## 5) `keyword` rename: name ≠ C symbol

### When it is needed

Sometimes you do not want to use the real C-side symbol name on the Rapid
side — for example, your own C function is named `rapidc_http_get` but in
Rapid code you want to just call `http_get(...)`. With `keyword`, the name
(`name`) and the C symbol (`csymbol`) can differ:

```
keyword http_get(url: string, out_status: int*): string
    => extern "rapidc_http_get";
```

### How it works

When the name and the C symbol do not match, `expand_keyword_decls` produces
**two pieces**:

1. A namespaced hidden `extern fn` under the real C symbol, to avoid clashes:
   ```
   extern fn __kw_ffi_rapidc_http_get(url: string, out_status: int*): string;
   ```
2. A small `efn` **forwarding wrapper** under the name you see, forwarding
   all parameters in positional order to the hidden extern:
   ```
   efn http_get(url: string, out_status: int*) => __kw_ffi_rapidc_http_get(url, out_status);
   ```

So when you call `http_get(...)`, you actually go through two functions:
`http_get` (efn wrapper) → `__kw_ffi_rapidc_http_get` (the real C symbol).

### Why it was designed this way

The codegen of `extern fn` always calls the declared name as a plain `$<name>`
symbol (M27 design) — adding a rename/alias layer **directly into codegen**
would have been needed to map `name` to the real C symbol, which contradicts
`keyword`'s goal of "not touching compiler code". Instead, the same result is
reached textually by combining two mechanisms that already exist (`extern fn`
+ `efn`): `efn` already knows how to "call a short expression and return its
result"; the real work is delegated to it.

### Known limit: varargs cannot be renamed

```
keyword my_printf(fmt: string, ...): int => extern "printf";   // ERROR
```

This is rejected at compile time with an explicit error: *"renaming a
variadic FFI symbol is not supported"*. Why: the `efn` wrapper forwards its
parameters **by name** (`http_get(url, out_status) => __kw_ffi_...(url, out_status)`),
but `...` is not a name — how many extra arguments will arrive is not known
at compile time, so `efn` cannot forward them. If the names match, no wrapper
is produced at all and `extern fn` is used directly (see section 4), so there
is no problem in that case.

---

## 6) Layer 3: header reader — importing C prototypes

The C helper layer was removed. You import a C library's plain prototypes
directly with `header "x.h";`:

```rapid
header "libc_subset.h";   // strlen, abs, sqrt ... prototypes become extern fn
link "m";                 // link the library if needed
```

The header reader converts these types: `int` → `int32`, `long`/`size_t`/`int64_t`
→ `int`/`uint64`, `char*` → `string`, `T*` → `T*`, `void*` and opaque
pointers (`FILE*`) → `byte*`. Unsupported signatures — function pointers,
return by value of a struct, `T**` — are silently skipped; for such an API a
flattened C layer may be needed, but that requires no build step.

## 7) Build: `-l` and `-obj` flags

`link "x";` links the library as `-lx`; the same can be done on the command
line with `-l<name>`. `-obj <file.o>` adds a precompiled object file to the
link command; this is an escape hatch for using a custom C code that falls
outside the header reader's scope, compiled in your own build step.

```sh
rapidc app.rapid -o app -lm
```

## 8) Which layer to choose when

| Situation | Solution |
|---|---|
| A plain C prototype exists (`int f(int)`) | `header "x.h";` |
| A library must be linked | `link "x";` |
| You want a shorter/cleaner name on the Rapid side | `keyword` (renamed) |
| The signature contains `T**`, function pointers, or struct-by-value | The header reader skips it; link a flattened C layer with `-obj` in your own build step |

## 9) Limits and known pitfalls

- The header reader is not a full C parser; it reads only plain prototypes.
  Headers generated by macros or using complex preprocessor constructs may
  come out incomplete.
- Unsupported signatures are silently skipped; when called you get an
  "undefined function" error.
- Varargs (`...`) cannot be renamed with `keyword`.

## 10) End-to-end example: libm

```
// math_demo.rapid
extern fn sqrt(x: double): double;
extern fn fabs(x: double): double;
link "m";

fn main() {
    io::out(sqrt(2.0));    // 1.41421
    io::out(fabs(-5.5));   // 5.5
}
```

Build and run:

```bash
rapidc math_demo.rapid -o math_demo
./math_demo
```

No `-obj` is needed here, because `sqrt`/`fabs` can be expressed directly
with `extern fn` — no intermediate C helper layer is required, just `link "m";`
to bind libm.

The same thing with `keyword`, using single-line definitions:

```
keyword sqrt(x: double): double => extern "sqrt" from "m";
keyword fabs(x: double): double => extern "fabs" from "m";

fn main() {
    io::out(sqrt(2.0));
    io::out(fabs(-5.5));
}
```

---

## 11) End-to-end example: libc via header

```rapid
header "libc_subset.h";   // size_t strlen(const char*); int abs(int); ...
fn main() {
    io::out(toInt(strlen("hello")));   // 5
    io::out(abs(-3));                   // 3
}
```

Library linking is done with `link "..."`; a single `rapidc app.rapid -o app`
command is enough.