# Rapid Language Reference

This document is an end-to-end, topic-organized reference for the **Rapid**
language supported by the `rapidc` compiler (for milestone records see
`README.md`; for FFI details see `docs/FFI-MANUAL.md` — much of the same
information is scattered there in development order; this document aims to be a
single source grouped by language topic instead).

Rapid is a small systems programming language: statically typed, compiled to a
native x86-64 binary (Linux ELF and Windows PE):

```
.rapid → Flex (lexer) → Bison (parser) → AST → Semantic Check → LLVM IR → clang → as/ld (via cc) → ELF64/PE
```

Code generation goes directly to LLVM IR and is built with `clang`/`llc`:
`.rapid → ... → codegen_llvm.c → llvmgen.c → LLVM IR → clang → cc → ELF64/PE`
(details: `docs/LLVM.md`). The QBE backend was removed; the `--llvm` flag is
accepted for backward compatibility (no effect).

Other flags: `-target musl`, `--freestanding`, `--baremetal`,
`--baremetal-x64`, `--emit-llvm`, `--reclaim` and `--llvm` (both are
backward-compatible no-ops), `-nostd`. The backend is LLVM; QBE was removed.
`--baremetal` (AArch64) is no longer supported. All options keep their previous
behavior.

## Contents

1. [Quick start](#1-quick-start)
2. [Syntax basics](#2-syntax-basics)
3. [Types](#3-types)
4. [Variables and constants](#4-variables-and-constants)
5. [Operators](#5-operators)
6. [Control flow](#6-control-flow)
7. [Functions](#7-functions)
8. [Slices and lists](#8-slices-and-lists)
9. [Strings](#9-strings)
10. [Structs](#10-structs)
11. [Enums](#11-enums)
12. [Pointers](#12-pointers)
13. [`io::` — input/output](#13-io--inputoutput)
14. [Systems programming primitives](#14-systems-programming-primitives)
15. [Modules (`use`)](#15-modules-use)
16. [FFI — foreign functions](#16-ffi--foreign-functions)
17. [Error messages](#17-error-messages)
18. [Known limits](#18-known-limits)
19. [Standard core library](#19-standard-core-library-stdstdrapid-and-overload-m41)
20. [Error handling](#20-error-handling-m43)

---

## 1. Quick start

**Requirements:** flex, bison, clang (or llc), cc/gcc, make.

```sh
apt-get install flex bison gcc clang make   # clang/llc for the LLVM backend
make
./rapidc program.rapid -o program
./program
```

Smallest valid program:

```
fn main() {
    io::out("Hello, Rapid");
    return;
}
```

Every program must contain exactly one `main` function (parameterless, `void`).

### Project layout

```
rapidc/
├── src/        compiler sources (lexer.l, parser.y, *.c, *.h)
├── std/        standard library (std, sys, net, str, math, matrix, vec, ds, map, list, clib)
├── ffi/        FFI examples (header + link)
├── examples/   runnable example programs
├── tests/      test suites (tests/m27 ... tests/m72)
├── docs/       guides (RAPID-MANUAL, FFI-MANUAL, LLVM, MUSL, FREESTANDING, BAREMETAL) and design (MEMORY-MODEL)
├── build/      intermediate build output (.o, generated parser/lexer); make clean removes it
├── rapidc      compiler binary (looks for std/ and runtime next to it)
└── runtime*.o  runtime objects linked by the compiler
```

`make clean` removes the binaries and the `build/` directory.

---

## 2. Syntax basics

- Comments: single line only, `// ...`.
- Every statement ends with `;` (block bodies `{ }` are exempt).
- Block scoping: `var`/`const` declared inside an `if`/`while`/`for`/`do-while`
  body become invisible when the block exits.
- Definitions (function, struct, enum) can only be made at **top level**;
  nested function/struct/enum are not allowed.
- Identifiers (`IDENT`): `[a-zA-Z_][a-zA-Z0-9_]*`.
- Keywords (reserved, cannot be used as identifiers):
  ```
  extern link header efn fn var const return void null true false
  int bool string byte char int8 int16 int32 int64
  uint8 uint16 uint32 uint64 float double
  struct enum list if else while do for in break continue
  switch case default use as private io
  ```
  Also reserved (cannot be redefined as functions) at top level: `push`,
  `alloc`, `free`. (`len`, `listCopy`, `syscall`, `toInt`, `toString`,
  `toFloat`, `toDouble` are part of `std/std.rapid` since M41; see §19.)

---

## 3. Types

| Type | Width | Description |
|---|---|---|
| `int` | 64-bit signed | default integer type |
| `byte` | 8-bit unsigned | `char` is an alias of this |
| `int8`/`int16`/`int32`/`int64` | 8/16/32/64-bit signed | |
| `uint8`/`uint16`/`uint32`/`uint64` | 8/16/32/64-bit unsigned | |
| `float` | 32-bit IEEE-754 | |
| `double` | 64-bit IEEE-754 | a bare decimal literal (`3.14`) defaults to this |
| `bool` | — | `true` / `false` |
| `string` | — | raw `char*` on the heap |
| `void` | — | function return type; `void*` is the generic pointer |
| `T[]` (`int[]`, `byte[]`, `int32[]`, `float[]`, `double[]`, `Point[]`, …) | — | slice: heap header `{length, data, owner}` + data; value semantics; `T` can be scalar, `string` or `struct` |
| `list<int>` / `list<byte>` | — | growable dynamic array on the heap |
| `T*` | — | pointer (to any `base_type`; `void*` is the generic pointer) |
| `T**` | — | pointer to pointer |
| `T***` | — | three levels of pointer |
| `fn(T1, T2, ...): Tret` | — | function value / closure |
| `struct Name` / `enum Name` | — | user defined |

**Implicit conversion rules:**
- Integer families (`int`/`byte`/`int8..64`/`uint8..64`) are implicitly
  compatible with each other in arithmetic/comparison/assignment/call contexts
  (close to C's "usual arithmetic conversions": wider wins; on equal width
  unsigned wins).
- `float`/`double` are implicitly compatible with each other (`float op double`
  always widens to `double`).
- **There is NO implicit conversion between integer and float/double** —
  `int + float` is a semantic error. Explicit conversion via `toFloat`/
  `toDouble` (std) or a numeric cast (`T(expr)`) is required.

---

## 4. Variables and constants

```
var name: type = expr;      // initialized
var name: type;             // uninitialized (also valid for struct/array/pointer)
const NAME: type = expr;   // constant — cannot be changed via assignment/++/--
```

There is no type inference; the type after `:` must always be written explicitly
(except `efn`, see §7).

### Top-level (global) variables

```
var count: int = 5;          // global, initialized
var ratio: double;           // uninitialized → 0
const LIMIT: int = -3;       // global constant
var name: string = "Rapid";  // global string
var point: Point;            // global struct (zero-initialized)
var numbers: list<int>;      // global list (starts empty)
var scores: int[] = [1, 2, 3];  // global slice
var points: Point[] = [Point{x: 1, y: 2}];  // global struct slice
private var hidden: int = 1; // visible only in this file (module)
```

- Supported types: `int` family, `byte`, `bool`, `float`, `double`, `string`,
  `struct`, `list<int>`, `list<byte>` and slices `T[]` (scalar, `string` or
  `struct` element).
- Initializers must be **constant literals**: `5`, `-3`, `1.5`, `'A'`, `true`,
  `"text"`, struct `Point{x: 1, y: 2}`, list/slice `[1, 2, 3]`. An
  uninitialized global starts as zero / empty string / empty list /
  zero-initialized struct.
- In a struct initializer, fields may be scalar, nested struct, `string` or
  list (`Line{a: Point{x: 5, y: 6}, b: Point{x: 7, y: 8}}`). Structs with a
  list or string field can only be local, not global.
- Slice initializers must also be constant literals; nested struct literal
  fields count as constant
  (`Outer{p: Inner{a: 1, b: 2}, c: 3}`). Global slices are built at `main`
  start (data block + header). On assignment to a global the old value is freed
  and a deep copy of the new value is taken; `g = g;` is a no-op. A call
  result or slice literal is taken directly.
- Every function body can access globals, assign to them, `push` into lists and
  apply `++`/`--` (except `const` ones).
- A local variable (including struct) can shadow a global; the global becomes
  visible again when the block ends.
- Struct globals are copied by value (`var c: Point = point;` produces an
  independent copy) and can be passed as parameters.
- The address of a global can be taken with `&global`.
- String and list globals get their own heap copies at program start; on
  assignment the old value is freed.
- Globals imported via `use` are shared. `private` globals are isolated from
  other files (two private globals with the same name do not clash).
- Limit: structs whose fields include a list or string cannot be defined as
  global (usable locally).

---

## 5. Operators

**Arithmetic:** `+ - * / %` — `%` only on integer types
(`float`/`double` not supported). `+` is also overloaded for `string`
concatenation.

**Power:** `^^` (not C's `**` — a deliberately different symbol to avoid
clashing with `**pp` double-dereference).

**Comparison:** `== != < <= > >=` — works on integers, float/double, `bool`,
`string`, pointer (relational `< <= > >=` is also valid for pointer). `string`
comparison is done at runtime with `strcmp` (lexicographic order); `==`/`!=`
is direct content equality, `< <= > >=` follow the sign of the `strcmp` result.

**Logical:** `&& || !` — `bool` operands only.

**Bitwise:** `& | ^ << >>` — integers only.

**Assignment:** `=` and compound assignments
`+= -= *= /= %= &= |= ^= <<= >>= ^^=` (all desugar `x OP= e` →
`x = x OP e`; the target may be `IDENT`, `IDENT[expr]` or `expr.IDENT`).

**Increment/decrement:** `++` / `--` — postfix statement form only
(`x++;`), only on the `int` family, forbidden on `const`.

**Unary:** `-x` (negate), `!x` (logical not), `&x` (address of), `*x`
(dereference).

**Operator precedence** (lowest to highest): `=` < `||` < `&&` < `|` < `^` <
`&` < `== != < <= > >=` (non-assoc) < `<< >>` < `+ -` < `* / %` <
unary `- !` < `^^` < indexing `[]` < field access `.`.

---

## 6. Control flow

### if / else if / else
```
if (cond) { ... }
else if (cond2) { ... }
else { ... }
```

### while
```
while (cond) { ... }
```

### do-while
```
do {
    ...
} while (cond);
```
The body runs **at least once**, then repeats while `cond` is `true`.
`continue` jumps directly to the condition check (the condition is never
skipped). Forgetting `while (cond);` is a parse error. There is no
single-line shorthand.

### for (classic three-part)
```
for (var i: int = 0; i < N; i++) { ... }
```
- `init`: must be a declaration of the form `var name: type = expr;`
  (cannot be an assignment to an existing variable).
- `post`: only `name = expr`, `name++` or `name--`.
- The variable declared in `init` is scoped to the whole `for`
  (init+cond+post+body).
- **`for` has no single-line shorthand like `while`** — all three parts
  (init/cond/post) are mandatory, none is optional.

### for-in (iterating arrays/lists)
```
for (x in xs) { ... }
```
`xs` must be a slice (`T[]`: `byte[]`/`int32[]`/`float[]`/`Point[]`/…) or
`list<int>`/`list<byte>`; `x` binds to the element type (in a scope private
to the loop body). It desugars to `while` + a hidden index counter. The
length of a slice is read from its header once.

### break / continue
Targets the innermost loop (`while`/`do-while`/`for`/`for-in`); use outside a
loop is a semantic error.

### switch
```
switch (expr) {
    case v1: ...
    case v2: ...
        break;
    default: ...
}
```
C-style fall-through (if a `case` does not end with `break`, control falls
into the next); at most one `default`; the `case` value type must match the
`switch` subject.

---

## 7. Functions

### Normal function
```
fn name(param1: type1, param2: type2): return_type {
    ...
    return expr;
}
```
If the return type is omitted (`fn name(params) { ... }`), `void` is
assumed. `return;` (valueless) is valid only in `void` functions;
`return expr;` (with value) only in non-`void` functions.

Functions can be defined in any order in the file; forward reference and
direct/indirect recursion work freely (semantic check is two-pass: first all
signatures are collected, then bodies are checked).

### efn — single-expression shortcut
```
efn square(x) => x * x;
efn greet(name: string) => "Hello " + name;
```
`efn NAME(PARAMS) => EXPR;` desugars at the parser level to a normal `fn`
whose body is a single `return EXPR;`. Parameters may be untyped (default
`int`) or explicitly typed, and the two styles can be mixed within the same
`efn`. The return type is **inferred** from the expression. They follow
exactly the same rules as normal functions (redeclaration/reserved-name/type
checking).

### private
```
private fn helper(...) { ... }
```
Closes the definition to its own file only (see §15).

### Function values and closures
```
var op: fn(int): int = square;
io::out(op(5));
op = double;

fn apply(f: fn(int): int, x: int): int { return f(x); }
```
A bare function name (without parentheses) is automatically treated as a
value of type `fn(...)`. `fn(x: int) => x + 1` or
`fn(x: int): int { ... }` produces a closure; outer locals are captured and
held in a heap environment (the value at creation time is copied).
For a function held as a value, the `fn(...)` signature is verified at the
call site since M40. Reserved builtins (`push`/`len`/...) and `extern fn`
cannot be taken as function values.

### Generic functions

```
fn max<T>(a: T, b: T): T {
    if (a > b) { return a; }
    return b;
}

io::out(max(3, 9));      // max__int
io::out(max(2.5, 1.0));  // max__double
```

Type parameters (`<T>`, `<T, U>`) are written only in the function
definition; type arguments are **inferred** from the call arguments. There is
no explicit type argument (`max<int>(...)`).

- A separate copy is generated for each concrete use: `max__int`,
  `max__double`, `max__Point` for struct values. A second call with the same
  type reuses the existing copy.
- Templates are independent of definition order; they can be defined after
  the call.
- The body is checked only for concrete uses: errors in the body of a generic
  that is never called are not reported.
- Supported: primitive and struct value parameters, `T*` parameter (when the
  pointee is a primitive), `sizeof(T)` in the body, `*p = v`, `var x: T`,
  and a generic calling another generic.
- Limits: `T*` return type is rejected; a `T*` parameter whose pointee is a
  struct cannot have its type inferred (pass by value); generic `struct` and
  `enum` do not exist (see §18).

---

## 8. Slices (`T[]`) and lists

### Slice (`T[]`)

`T[]` is not a fixed-size array but a type with **value semantics**: header
`{length, data, owner}` (24 bytes, heap) plus a separate heap data block.
The element type can be scalar, `string` or `struct`.

```
var xs: int[]     = [1, 2, 3];
var bs: byte[]    = [10, 20, 30];
var dbl: double[] = [1.5, 2.5];

xs[0];          // read
xs[0] = 10;     // write (must be compatible with the element type)
len(xs);        // 3 — length from the header; works on parameter slices too
for (v in xs) { io::out(v); }

struct Point { x: int; y: int; }
var ps: Point[] = [Point{x: 1, y: 2}, Point{x: 3, y: 4}];
ps[0].x = 9;           // assignment to a field of a struct element
var b: Point = ps[0];  // value copy (changing b.x does not change ps[0].x)
```

- **Value semantics:** assignment and passing to a function produce an
  independent value; in struct slices the elements are copied too (`b = a;`
  then changing `b` does not affect `a`). The compiler may choose a move
  (O(1)) only on last use in the same block; there is no header/view
  sharing, other copies are data copies (O(n)) and no write through any copy
  affects another.
- A **slice literal** (`[1, 2, 3]`, `[Point{...}, ...]`) owns its data and
  its header. When a `list<T>` value is given where `T[]` is expected, the
  data is always deep-copied (O(n)); a list and a slice never share
  header/data, so later changes to the list do not affect the slice.
- **Return:** an owned local slice is moved; if a parameter or borrow is
  returned, a new slice is produced that deep-copies its data.
- **Global slices:** `var g: Point[] = [Point{x: 1, y: 2}];` can only be
  initialized with constant literal elements (nested struct literal fields
  included). The data block and header are built at `main` start; therefore
  the initializer cannot use variables, calls or arithmetic expressions. On
  assignment to a global the old value is freed and a deep copy of the new
  value is taken; `g = g;` is a no-op. A call result or slice literal is
  taken directly.
- **Compile-time bounds checking:** a negative constant index and an
  out-of-bounds constant index on a slice whose length is known at compile
  time is a compile error
  (`slice index is negative/out of bounds (compile-time constant)`). A length
  known at compile time belongs to a slice initialized with a literal or to a
  local copied from such a slice.
- **Zero-cost access:** an access whose in-bounds status is proven at compile
  time (e.g. `a[0]`) produces no check at all. A dynamically indexed access
  (e.g. `a[i]`) performs a single unsigned comparison; if out of bounds it
  stops cleanly with
  `rapidc: runtime error: index N out of bounds (len=M) in slice index`.
- **Loop-versioned bounds check elimination (M73):** in the pattern
  `while (i < n) { ... a[i] ... i++ }` (LLVM backend, without PGO) a single
  guard `i >= 0 && n <= len(a) && a != null` is tested once at loop entry.
  If it passes, the body runs without bounds checks; if it fails, the old
  checked body runs, so the safety guarantee and the error message are
  unchanged. Applied only to loops whose body ends with `i++`/`i = i + 1` and
  that do not modify the guarded container in the body.
  The slice header and data are kept valid throughout access by the
  compiler's ownership/move rules; no region-registry check is done in normal
  builds. In `--reclaim` mode the full check path is used for tagged-pointer
  resolution. `len(slice)` and `for (v in slice)` read the length directly
  from the header.
- A zero-initialized (null) slice header accessed as a struct field gives a
  clean `unsafe memory access` error.

### Dynamic list (`list<int>`, `list<byte>`)
```
var xs: list<int> = [1, 2, 3];   // or [] (empty)
push(xs, 4);        // appends; doubles capacity when needed
var ys: list<int> = listCopy(xs); // independent deep copy
len(xs);             // element count (from header)
```
Held on the heap with a `[len:8][cap:8][data...]` header. `push` updates
`xs` to the new pointer automatically when it grows. `push` is reserved by
the compiler; `len`/`listCopy` are in `std/std.rapid`.

`xs[i]` read/write and `for (x in xs)` work on both slices (`T[]`) and
`list<int>`/`list<byte>`. `list<T>` can hold only `int`/`byte`; use slices
for other element types.

---

## 9. Strings

```
var s: string = "hello\nworld";   // supports \n \t \" \\ escapes
var t: string = s + "!";            // concatenation (rapidc_strcat)
s == t;  s != t;  s < t;            // strcmp-based comparison
s[i];                                 // byte read (no write)
len(s);                               // strlen
toInt(s);      // string -> int
toString(42);  // int/byte -> string
```

---

## 10. Structs

```
struct Point {
    x: int;
    y: int;
}

fn main() {
    var p: Point = Point { x: 1, y: 2 };
    io::out(p.x);
    p.x = 5;
}
```
Fields are separated by `;` or `,` — **every field, including the last**, must
be followed by a separator; omitting the trailing separator is a parse error.
Struct literal field order need not match declaration order. `private struct`
closes it to the file. Field access chains (`o.inner.a`); nested struct
fields are supported.

---

## 11. Enums

```
enum Color {
    Red,
    Green,
    Blue = 10
}

var c: Color = Color::Blue;
```
If a member value is not given, it is previous + 1 (first member starts at
0). `private enum` closes it to the file.

---

## 12. Pointers

```
var x: int = 42;
var p: int* = &x;      // address of
var pp: int** = &p;    // pointer to pointer
var ppp: int*** = &pp; // three levels of pointer

*p;          // dereference (read)
*p = 100;    // dereference (write)
**pp;        // double dereference
***ppp;      // triple dereference
```
`T*` applies to any `base_type`. `void*` is implicitly compatible with any
`T*` (assignment, argument, return, comparison); dereference, indexing and
pointer arithmetic on `void*` are rejected. `T**` and `T***` are supported.
Two pointers can be compared with `==`/`!=`/`< <= > >=`/`-` (difference);
if pointee types differ (and neither is `null`) that is a semantic error.
`null` can be compared with any `T*` (it has no own pointee type).

`&` applies only to an "addressable" lvalue (a variable of a
`type_ptr_ok()` type such as int/byte) — the address of a `float`/`double`
lvalue cannot be taken.

### 12.1 Pointer arithmetic (C semantics)

`+` and `-` are supported between `T*` and `int` (and in reverse order
`int + T*`); `T* - T*` gives the number of **elements** between the two
pointers (not bytes). The operation is scaled by the type the pointer points
to — so `p + 1` advances by the byte size of that type (`int*` by 8,
`byte*` by 1). `p++`/`p--` follow the same scaling rules.

```
var a: int[] = [10, 20, 30, 40, 50];
var p: int* = &a[0];
io::out(*(p + 1));   // 20  — scaled: a[1]
io::out(*(2 + p));   // 30  — int + T* is also valid
var q: int* = p + 3;
io::out(q - p);      // 3   — element difference
p++;
io::out(*p);         // 20
```

Direct `p[i]` read/write on a `T*` is also supported (C's `p[i]` ==
`*(p+i)`), with the same scaling:

```
io::out(p[1]);        // a[1] == 20
p[2] = 300;           // writes a[2] (while p is at a[0])
io::out(a[2]);        // 300
```

Only `+` and `-` are allowed; `int - T*` (subtraction in the reverse
direction) and other arithmetic on pointers such as `*`/`/`/`%` are semantic
errors — mirroring C's same restrictions.

---

## 13. `io::` — input/output

```
io::out(x);                        // single value + newline
io::out("Hello, {}! Age: {}", name, 25);  // {} placeholders
var line: string = io::in();       // read one line from stdin (\n stripped)
```
In the multi-argument `io::out(fmt, ...)`, each `{}` in `fmt` is replaced in
order by the arguments (int/byte/string may be mixed; **float/double are not
supported** in this form — only the single-argument `io::out(f)` prints a
float, with `%g` formatting).

**File I/O (raw syscall wrappers):**
```
io::open(path: string, flags: int, mode: int): int   // returns fd, negative on error
io::read(fd: int, buf: byte*|int*|string, count: int): int
io::write(fd: int, buf: byte*|int*|string, count: int): int
io::close(fd: int): int
io::errno(): int   // errno of the last io:: call (meaningful only on failure)
```
Common flag values (no constants in the language yet, raw ints):
`O_RDONLY=0 O_WRONLY=1 O_RDWR=2 O_CREAT=64 O_TRUNC=512 O_APPEND=1024`
(combined with bit-or, e.g. `O_WRONLY|O_CREAT|O_TRUNC = 577`).

---

## 14. Systems programming primitives

```
var p: int* = alloc(64);   // malloc-like, size in bytes
*p = 42;
free(p);

var pid: int = syscall(39, 0, 0, 0, 0, 0, 0);  // raw Linux syscall (SYS_getpid)
```
`syscall` takes 1 (number only) to 7 (number + 6 arguments) int arguments.
`alloc`/`free`/`syscall` are reserved names.

**Memory safety:** the compiler tracks all heap blocks (alloc, list, string,
slice, map/array) and `&local`/`&global` address regions in a runtime
registry. Raw `T*` read/write, list and string indexing are validated; null,
out-of-bounds, freed (use-after-free) or unknown addresses produce a clean
`unsafe memory access` error. In slices, constant indices are checked at
compile time; proven accesses have zero checks, dynamic indices use a single
unsigned comparison (see §8).

The language's **default memory model is generation-tagged reclamation**:
freed blocks are reused immediately without quarantine, and a raw `alloc`
pointer carries a 16-bit generation tag in its top 16 bits. Access or `free`
through an old generation reports `use after free` / `double free`; even if a
block is reused, an old pointer cannot read the new data. List, string, slice
and runtime blocks join the same pool. Generation tags are stripped by codegen
for pointers passed to `extern fn` (C FFI) calls; C always sees the raw
address. Peak RSS for a 10M alloc/free loop is about 13.6 MB. The `--reclaim`
flag is accepted for backward compatibility (no effect). Freestanding/baremetal
targets have no generation tag (`rapidc_alloc_tagged` = `rapidc_alloc`).

---

## 15. Modules (`use`)

```
use "file.rapid";              // import (source-level preprocessor)
use "file.rapid" as alias;     // import under an alias
```
`use` is a text-merge step that runs in `main.c` before `yyparse()` — the
lexer/parser never know it was multiple files. The same file `use`d from
several places is included only once (diamond import); cyclic `use` is
rejected at compile time.

Under an alias, that file's public top-level names are reachable only as
`alias::name`:
```
use "vecmath.rapid" as vm;
io::out(vm::add(3, 4));
```

`private fn`/`efn`/`struct`/`enum` closes its definition to its own file —
another file that `use`s it (even via alias) cannot reach it. A module's own
`main` is implicitly private outside the entry-point file (so two files'
`main`s never clash).

`use` paths are relative to the file that uses them (absolute paths accepted).

---

## 16. FFI — foreign functions

See `docs/FFI-MANUAL.md` for details; short summary:

### extern fn — C function declaration
```
extern fn strlen(s: string): int;
extern fn printf(fmt: string, ...): int;   // varargs: trailing `, ...`
extern fn exit(code: int): void;
```
No body, terminated with `;`, return type always written explicitly. Can only
be called directly by name (cannot be taken as a function value).

### link — linking an external library
```
link "m";          // -lm
extern fn sqrt(x: double): double;
```
Adds `-l<name>` to the final `cc` link command.

### header — importing C prototypes
```rapid
header "libc_subset.h";   // prototypes in the C header become extern fn
link "m";                 // link the library
```
No C helper file. See `docs/FFI-MANUAL.md` for details and supported types.

### keyword — renamable FFI shortcut
```
keyword sqrt(x: double): double  => extern "sqrt" from "m";
keyword httpGet(url: string, out_status: int*): string
    => extern "rapidc_http_get";
```
`keyword NAME(...) => extern "csymbol" [from "library"];` is converted, in a
purely textual expansion step (`module.c`) without touching compiler code, into
`link` + `extern fn` (plus an `efn` forwarding wrapper when the names differ).
It can be defined inside a `use`d file — so an "FFI keyword library" can be
collected in a separate `.rapid` file and shared across projects. The standard
library is built on top of this: `std/math.rapid` (libm, 28 functions),
`std/net.rapid` (simple HTTP GET over libcurl).

---

## 17. Error messages

`rapidc` checks the source in two phases:

**Syntax errors (parser):** printed as `file:N: parse error: message`, with
file path and line number (M42; for files imported via `use`, the line is that
file's own line). The parser does not stop on a syntax error — it skips the
broken statement/definition up to the next `;` or `}` and keeps parsing the
rest of the file, so several syntax errors can be reported in a single run.
If any syntax error exists, the build still fails with `parse failed`.

**Semantic errors (M42):** printed as `file:N: semantic error: message: name`.
The location is the line of the innermost expression/statement where the error
occurs; for expressions spanning several lines the last token's line may be
shown. Rare errors without a location (e.g. `no main function found`) use the
old form (`semantic error: message: name`).
Semantic check does not stop at the first error; it collects all errors and
reports them before failing with `semantic check failed`.

---

## 18. Known limits

- In slices, bounds checking is fully removed only for indices proven constant
  at compile time. A dynamic index (`a[i]`) performs a single comparison at
  runtime; out-of-bounds access gives a clean error (like Rust). If the slice
  length is not known at compile time (function parameters, call results,
  assignments from a slice of unknown length), even a constant index is checked
  at runtime.
- Slices cannot be produced from a raw pointer, and there is no `null` slice
  value (the type system rejects assigning `null` to a slice; accessing a
  slice in a zero-initialized struct field gives a clean error). Slice
  ownership is managed by the compiler's copy/move rules; there is no explicit
  lifetime or borrow syntax for the user.
- For `float`/`double`: no pointers, no `++`/`--`, cannot be an element type
  of `list<T>` (but `float[]`/`double[]` slices are supported), not supported
  inside multi-argument `io::out(fmt, ...)`, and no implicit conversion to
  integer types.
- For `int8..64`/`uint8..64`: no pointers (`int32*` etc.) — only `int*`/
  `byte*`.
- `fn(...)` closures copy the values they capture; `extern fn` cannot be taken
  as a function value.
- Passing/returning `array`/`struct` by value to an `extern fn` has not been
  tested for C ABI compliance.
- Generic functions have no explicit type argument (`f<int>(...)`); `T*`
  return type is rejected; a `T*` parameter whose pointee is a struct cannot
  have its type inferred; generic `struct`/`enum` do not exist (see §7).
- Semantic error messages include line number and source line
  (`file:line: semantic error: ...`); rare errors without a location (e.g.
  `no main function found`) print only the message.

---

## 19. Standard core library: `std/std.rapid` and overload (M41)

```
// len, listCopy, toInt, toString, toFloat, toDouble, syscall: NO use line needed,
// std/std.rapid is auto-included in every program (disable with: rapidc ... -nostd)
io::out(toInt("42") + len("abc"));   // prefixless (legacy spelling)
io::out(std::toString(7));           // prefix optional
```
The library is written with `module std global;`: names are not mangled, the
`std::` prefix is stripped. An explicit `use "std/std.rapid" as s;` works as
an extra prefix (`s::toInt`). If an explicit `use` path cannot be found
relative to the file, it is searched in rapidc's own directory.

**Overload:** multiple `fn`/`efn` with the same name but different parameter
types can be defined:
```
fn show(x: int): string    { return "int"; }
fn show(x: string): string { return "str"; }
```
Selection is by argument types (exact match takes priority over
int/float compatibility; on a tie, the first definition). The same signature
is a `redeclaration` error; `extern fn` cannot be overloaded. The bare name of
an overloaded name (`var f: fn(int): int = show;`) binds to the first
definition.

Builtins remaining in the compiler: `push`, `alloc`, `free`, `toInt(enum)`.

### 19.1 Library additions (`std/`)

The standard library uses the hierarchical `module::SubModule::Function(...)`
(PascalCase) API; the full signature list lives in `AGENTS.md` and
`API_CONVENTION.md`. Files: `std/std.rapid`, `sys.rapid`, `net.rapid`,
`str.rapid`, `math.rapid`, `matrix.rapid`, `vec.rapid`, `ds.rapid`,
`map.rapid`, `list.rapid`, `clib.rapid`, `simd.rapid`, `asm.rapid`,
`hash.rapid`, `json.rapid`, `verify.rapid`. Examples:
`std::Conv::ToInt(s)`, `sys::File::Read(path)`, `str::Edit::Trim(s)`,
`math::Sqrt(x)`, `vec::Int::Push(v, x)`, `ds::Stack::Top(s)`,
`matrix::Get(m, r, c)`, `map::StrInt::Set(m, k, v)`, `list::Sort(xs)`,
`simd::F64::Load(&a[0])`, `hash::Md5(s)`, `json::Get(s, "key")`,
`verify::Assert(cond, msg)`, `asm::Port::In8(p)`.

---

## 20. Error handling (M43)

Error handling is a simplified adaptation of Zig's "error union" model: no
exceptions, no hidden control flow, and **ignoring** an error is a compile
error.

### Syntax

```
fn parse(s: string): !int {          // `!T`: returns int OR an error
    if (len(s) == 0) { fail error::Empty; }
    return toInt(s);
}

fn twice(s: string): !int {
    var v: int = try parse(s);       // if error, return the SAME error from here
    return v * 2;
}

fn main() {
    io::out(twice("21") catch 0);    // on error default value: 42
    io::out(twice("") catch -1);     // -1
    io::out(errname(lasterr()));     // "Empty"
}
```

| Construct | Meaning |
|---|---|
| `: !T` | Function may return `T` or an error (`!void` is allowed too). |
| `fail error::Name;` | Exit this function with error `Name`. Valid only in `: !T` functions. |
| `try call` | If error, return the same error from here; otherwise yields the value. Valid only in `: !T` functions. |
| `call catch default` | "Catch" the error and use `default` (evaluated only on error). In a `!void` call the default is only for side effects (`f() catch io::out("error");`). |
| `error::Name` | An error value (an `int` code, >= 1). Auto-defined on first use. |
| `lasterr()` | Code of the last error caught by `catch` (from `std`; 0 if none caught). |
| `errname(code)` | Name of an error code (`error::Empty` → `"Empty"`). |

`catch` is the lowest-precedence binary operator
(`a() catch b + c` = `a() catch (b + c)`).
`try` binds tightly like a unary operator
(`try a() + try b()` = `(try a()) + (try b())`).

### Rules enforced by the compiler

- A call that can return an error may be used **only** with `try` or `catch`.
  `var x: int = parse(s);` and a bare `parse(s);` are semantic errors.
- `try` and `fail` are valid only inside a function that is itself `: !T`.
  `main` cannot be `!T`: errors must be ended with `catch`.
- `try`/`catch` apply only to a call that can return an error.
- The `catch` default's type must be compatible with the call result
  (`1` not `1.0` for a `double` result).
- A function that can return an error cannot be taken as a function value
  (`var f: fn(): int = p;` is an error).
- A `: !T` function cannot return a struct value (for now); `extern fn`
  cannot return an error.

### How it works

An error-returning function, on error, writes a non-zero code into the global
`rapid_err` variable and returns an empty value. `try` checks this variable
after the call and exits the function if it is set; `catch` moves the code
into `rapid_last` and clears it. Because the compiler forbids using an
error-returning call outside `try`/`catch`, `rapid_err` is always 0 in normal
code. Cost: one memory read and one branch after each error-returning call;
no extra allocation, no unwinding, no runtime type info.

### Limits (deliberate or not yet done)

- An error has **no payload**, only its code and name; there is no `catch |e|`
  binding — use `lasterr()` for that (returns the last caught).
- Error names are not declared: `error::Name` is defined on first use and all
  modules share a **single common name space**. A typo (`error::NotFond`)
  silently becomes a new error.
- Error state (`rapid_err`/`rapid_last`) is not thread-local; `try`/`catch`
  and `fail` can affect the shared error across concurrent threads.
- `defer` runs LIFO on block/return/break/continue/fail exits; `return`/
  `break`/`continue`/`fail` and nested `defer` are forbidden inside `defer`.
- `thread::spawn(fn)` takes a 0-parameter function value and returns an `int`
  handle; `thread::join(h)` returns the result (`int`/`bool`/`byte`/`void`).
  Hosted runtime uses pthread; no threads on freestanding/baremetal.
---

## 21. Package manager (`rapid`)

The git-based package manager is written in Rapid itself (`tools/rapid/rapid.rapid`).
Binary: `tools/rapid/rapid` (Linux) / `tools/rapid/rapid.exe` (Windows).
See `docs/PACKAGES.md` for full details.

Commands: `rapid init`, `rapid install`, `rapid add`, `rapid remove`, `rapid update`,
`rapid build`, `rapid run`, `rapid clean`, `rapid list`.

Manifest: `rapid.toml` with `[package]` and `[dependencies]`.
Dependencies are installed into `rapid_modules/`; use them via
`use "rapid_modules/<name>/..."`.
