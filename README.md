# Rapid Language Reference

This document is a reference for the **Rapid** language supported by the `rapidc` compiler, from start to finish, organized by topic. For milestone records see `README.md`; for FFI details see `docs/FFI-MANUAL.md`. In that file, much of the same information is scattered in development order. This document aims to be a single, topic-grouped source instead.

Rapid is a small systems programming language with static types. It compiles to native x86-64 binaries (Linux ELF and Windows PE):

```
.rapid → Flex (lexer) → Bison (parser) → AST → Semantic Check → LLVM IR → clang → as/ld (via cc) → ELF64
```

Code generation goes directly to LLVM IR and is compiled with `clang`/`llc`:
`.rapid → ... → codegen_llvm.c → llvmgen.c → LLVM IR → clang → cc → ELF64`
(details: `docs/LLVM.md`). The QBE backend has been removed; the `--llvm` flag is accepted for backward compatibility and has no effect.

Other flags: `-target musl`, `--freestanding`, `--baremetal`, `--baremetal-x64`, `--emit-llvm`, `--reclaim`, `--release`, `--llvm` (both kept as backward-compatible no-ops), `-nostd`. `--release`: a Rust-level optimization profile (-O3, LTO (Linux), march=native, frame-pointer elision). The backend is LLVM; QBE has been removed. `--baremetal` (AArch64) is no longer supported. All other options keep their previous behavior.

## Contents

0. [API and namespace convention (REQUIRED)](API_CONVENTION.md)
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
16. [FFI — external functions](#16-ffi--external-functions)
17. [Error messages](#17-error-messages)
18. [Known limits](#18-known-limits)
19. [Standard core library](#19-standard-core-library-stdstdrapid-and-overloading-m41)
20. [Error handling](#20-error-handling-m43)

---

## 1. Quick start

**Requirements:** flex, bison, clang (or llc), cc/gcc, make.

```sh
apt-get install flex bison gcc clang make   # clang/llc needed for the LLVM backend
make
./rapidc program.rapid -o program
./program
```

The smallest valid program:

```
fn main() {
    io::out("Merhaba, Rapid");
    return;
}
```

Every program must have exactly one `main` function (no parameters, `void`).

### Project layout

```
rapidc/
├── src/        compiler sources (lexer.l, parser.y, *.c, *.h)
├── std/        standard library (std, sys, net, str, math, matrix, vec, ds, map, list, clib)
├── ffi/        FFI examples (header + link)
├── examples/   runnable example programs
├── tests/      test suites (tests/m27 ... tests/m72)
├── docs/       guides (RAPID-MANUAL, FFI-MANUAL, LLVM, MUSL, FREESTANDING, BAREMETAL) and design (MEMORY-MODEL)
├── build/      intermediate build outputs (.o, generated parser/lexer); `make clean` deletes it
├── rapidc      compiler binary (at the root: looks for std/ and the runtime next to it)
└── runtime*.o  runtime objects linked by the compiler
```

`make clean` removes the binaries and the `build/` directory.

---

## 2. Syntax basics

- Comments: single line only, `// ...`.
- Every statement ends with `;` (block bodies `{ }` excluded).
- Block scoping: a `var`/`const` declared inside the body of an `if`/`while`/`for`/`do-while` is not visible after the block ends.
- Definitions (functions, structs, enums) can only be made **at the top level**; there are no nested functions, structs or enums.
- Identifiers (`IDENT`): `[a-zA-Z_][a-zA-Z0-9_]*`.
- Keywords (reserved, cannot be used as identifiers):
  ```
  extern link header efn fn var const return void null true false
  int bool string byte char int8 int16 int32 int64
  uint8 uint16 uint32 uint64 float double
  struct enum list if else while do for in break continue
  switch case default use as private io
  ```
  In addition, the top-level names `push`, `alloc` and `free` are reserved by the compiler (they cannot be redefined as functions). (`len`, `listCopy`, `syscall`, `toInt`, `toString`, `toFloat`, `toDouble` have been part of the `std/std.rapid` library since M41; see §19.)

---

## 3. Types

| Type | Width | Description |
|---|---|---|
| `int` | 64-bit signed | default integer type |
| `byte` | 8-bit unsigned | `char` is an alias for this |
| `int8`/`int16`/`int32`/`int64` | 8/16/32/64-bit signed | |
| `uint8`/`uint16`/`uint32`/`uint64` | 8/16/32/64-bit unsigned | |
| `float` | 32-bit IEEE-754 | |
| `double` | 64-bit IEEE-754 | a decimal literal (`3.14`) is treated as this by default |
| `bool` | — | `true` / `false` |
| `string` | — | raw `char*` on the heap |
| `void` | — | function return type; `void*` is the generic pointer |
| `T[]` (`int[]`, `byte[]`, `int32[]`, `float[]`, `double[]`, `Point[]`, …) | — | slice: a `{length, data, owner}` header on the heap plus the data; value semantics; `T` can be a scalar, `string` or `struct` |
| `list<int>` / `list<byte>` | — | dynamic array that can grow on the heap |
| `T*` | — | pointer (to any `base_type`; `void*` is the generic pointer) |
| `T**` | — | pointer to pointer |
| `T***` | — | three-level pointer |
| `fn(T1, T2, ...): Tret` | — | function value / closure |
| `struct AdıX` / `enum AdıX` | — | user-defined |

**Implicit conversion rules:**
- Integer families (`int`/`byte`/`int8..64`/`uint8..64`) are implicitly compatible with each other in arithmetic, comparison, assignment and call contexts (close to C's "usual arithmetic conversions": the wider type wins; for equal width, the unsigned type wins).
- `float`/`double` are implicitly compatible with each other (`float op double` always widens to `double`).
- **There is NO implicit conversion between integers and float/double** — `int + float` is a semantic error. Explicit conversion is done with `toFloat`/`toDouble` (std) or a numeric cast (`T(expr)`).

---

## 4. Variables and constants

```
var name: type = expr;      // initialized
var name: type;             // uninitialized (also valid for structs/arrays/pointers)
const NAME: type = expr;    // constant — cannot be changed by assignment or ++/--
```

There is no type inference; the type after `:` is always written explicitly (except for `efn`, see §7).

---

### Top-level (global) variables

```
var counter: int = 5;          // global, initialized
var ratio: double;             // uninitialized → 0
const LIMIT: int = -3;         // global constant
var name: string = "Rapid";    // global string
var point: Point;              // global struct (starts zeroed)
var numbers: list<int>;        // global list (starts empty)
var values: int[] = [1, 2, 3]; // global slice (set up inside main)
var points: Point[] = [Point{x: 1, y: 2}];  // global struct slice
private var hidden: int = 1;   // visible only in this file (module)
```

- Supported types: the `int` family, `byte`, `bool`, `float`, `double`, `string`, `struct`, `list<int>`, `list<byte>`, and slices `T[]` (scalar, `string` or `struct` elements).
- Initializers **must be constant literals**: `5`, `-3`, `1.5`, `'A'`, `true`, `"text"`, for structs `Point{x: 1, y: 2}`, for lists/slices `[1, 2, 3]`. Without an initializer, a global starts as zero / empty string / empty list / zeroed struct.
- Struct initializer fields may be scalars, nested structs, `string`s or lists (`Line{a: Point{x: 5, y: 6}, b: Point{x: 7, y: 8}}`). Structs containing a list or string field are local only; they cannot be global.
- Slice initializers must also be constant literals; nested struct literal fields also count as constant (`Outer{p: Inner{a: 1, b: 2}, c: 3}`). Global slices are set up at the beginning of `main` (data block + header). Assigning to a global slice frees the old value and takes a deep copy of the new one; `g = g;` has no effect.
- Every function body can access globals, assign to them, grow a list with `push`, and apply `++`/`--` (except for `const`s).
- A local variable (including a struct) can shadow a global; once its block ends, the global is visible again.
- Struct globals are copied by value (`var c: Point = point;` creates an independent copy) and can be passed as parameters.
- The address of a global can be taken with `&global`.
- String and list globals get their own heap copies at the start of the program; on assignment the old value is freed.
- Globals of a file included with `use` are shared. `private` globals are isolated from other files (two `private` globals with the same name do not conflict).
- Limit: structs with a list or string field cannot be defined as globals (they can be used locally).

## 5. Operators

**Arithmetic:** `+ - * / %` — `%` works only on integer types (`float`/`double` are not supported). `+` is also overloaded for `string` concatenation.

**Power:** `^^` (not C's `**` — a different symbol was deliberately chosen so it does not conflict with the double dereference `**pp`).

**Comparison:** `== != < <= > >=` — works on integers, float/double, `bool`, `string` and pointers (relational `< <= > >=` are also valid for pointers). String comparison is done at runtime with `strcmp` (dictionary order); `==`/`!=` compare contents directly, `< <= > >=` use the sign of the `strcmp` result.

**Logical:** `&& || !` — `bool` operands only.

**Bitwise:** `& | ^ << >>` — integers only.

**Assignment:** `=` and compound assignments `+= -= *= /= %= &= |= ^= <<= >>= ^^=` (all are desugared as `x OP= e` → `x = x OP e`; the target can be an `IDENT`, `IDENT[expr]` or `expr.IDENT`).

**Increment/decrement:** `++` / `--` — only in postfix statement form (`x++;`), only on the `int` family, forbidden on `const`.

**Unary:** `-x` (negation), `!x` (logical not), `&x` (address-of), `*x` (dereference).

**Operator precedence** (lowest to highest): `=` < `||` < `&&` < `|` < `^` < `&` < `== != < <= > >=` (non-associative) < `<< >>` < `+ -` < `* / %` < unary `- !` < `^^` < indexing `[]` < field access `.`.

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
The body runs **at least once**, then repeats as long as `cond` is `true`. `continue` jumps directly to the condition check rather than to the start of the body (the condition is never skipped). If `while (cond);` is forgotten, a parse error is raised. There is no one-line shortcut.

### for (classic three-part)
```
for (var i: int = 0; i < N; i++) { ... }
```
- `init`: can only be a declaration of the form `var name: type = expr;` (assigning to an existing variable is not allowed).
- `post`: can only be `name = expr`, `name++` or `name--`.
- A variable declared in `init` is scoped to the whole `for` (init + cond + post + body).
- **`for` has no one-line shortcut like `while`** — all three parts (init/cond/post) are required; none is optional.

### for-in (iterating arrays/lists)
```
for (x in xs) { ... }
```
`xs` must be a slice (`T[]`: `byte[]`/`int32[]`/`float[]`/`Point[]`/…) or a `list<int>`/`list<byte>`. `x` is bound to the element type (in a scope specific to the loop body). Internally it is desugared into a `while` with a hidden index counter. For slices, the length is read from the header once.

### break / continue
They target the innermost loop (`while`/`do-while`/`for`/`for-in`); using them outside a loop is a semantic error.

### switch
```
switch (expr) {
    case v1: ...
    case v2: ...
        break;
    default: ...
}
```
C-style fall-through (if a `case` does not end with `break`, execution falls into the next one); at most one `default` is allowed; the `case` value type must match the type of the `switch` subject.

---

## 7. Functions

### Normal function
```
fn name(param1: type1, param2: type2): return_type {
    ...
    return expr;
}
```
If no return type is written (`fn name(params) { ... }`), `void` is assumed.
`return;` (without a value) is valid only in a `void` function; `return expr;` (with a value) is valid only in a non-`void` function.

Functions can be defined in any order in a file; forward references and direct/indirect recursion work freely (the semantic check runs in two passes: first all signatures are collected, then the bodies are checked).

### efn — single-expression shortcut
```
efn square(x) => x * x;
efn greet(name: string) => "Hello " + name;
```
`efn NAME(PARAMS) => EXPR;` is desugared at the parser level into a normal `fn` whose body is a single `return EXPR;`. Parameters may be untyped (default `int`) or explicitly typed, and typed and untyped parameters can be mixed within the same `efn`. The return type is **inferred** from the expression's type. It follows exactly the same rules as normal functions (redefinition / reserved-name / type checks).

### private
```
private fn helper(...) { ... }
```
Restricts the definition to its own file only (see §15).

### Function values and closures
```
var op: fn(int): int = square;
io::out(op(5));
op = double;

fn apply(f: fn(int): int, x: int): int { return f(x); }
```
A bare function name (without parentheses) is automatically treated as a value of type `fn(...)`. `fn(x: int) => x + 1` or `fn(x: int): int { ... }` produces a closure; enclosing locals are captured and kept in a heap environment (the values at creation time are copied). The signature check of a `fn(...)` value is verified at the call site for functions tracked by M40. Reserved built-ins (`push`/`len`/...) and `extern fn` cannot be taken as function values.

### Generic functions

```
fn max<T>(a: T, b: T): T {
    if (a > b) { return a; }
    return b;
}

io::out(max(3, 9));      // max__int
io::out(max(2.5, 1.0));  // max__double
```

Type parameters (`<T>`, `<T, U>`) are written only in the function definition; type values are **inferred** from the call arguments. There is no explicit type argument syntax (`max<int>(...)`).

- A separate copy is produced for each concrete use: `max__int`, `max__double`, and `max__Point` for struct values. A second call with the same type reuses the existing copy.
- Templates are independent of definition order; they can be defined after the call.
- The body is checked only for concrete uses: errors in the body of a generic function that is never called are not reported.
- Supported: primitive and struct value parameters, a `T*` parameter (if the pointee is a primitive type), `sizeof(T)` in the body, `*p = v`, `var x: T`, and a generic function calling another generic function.
- Limits: a `T*` return type is rejected; the type cannot be inferred from a `T*` parameter whose pointee is a struct (pass the value instead); there are no generic `struct`s or `enum`s (see §18).

---

## 8. Slices (`T[]`) and lists

### Slice (`T[]`)

`T[]` is not a fixed-size array; it is a **slice with value semantics**. `T` can be from the `int` family (signed/unsigned 8–64 bit), `float`, `double`, `bool`, `string`, or a `struct`. A slice value points to a `{length, data, owner}` header kept on the heap; the data is a separate heap block.

```
var xs: int[]     = [1, 2, 3];
var bs: byte[]    = [10, 20, 30];
var dbl: double[] = [1.5, 2.5];

xs[0];          // read
xs[0] = 10;     // write (the value must match the element type)
len(xs);        // 3 — the length from the header; also works on parameter slices
for (v in xs) { io::out(v); }

struct Point { x: int; y: int; }
var ps: Point[] = [Point{x: 1, y: 2}, Point{x: 3, y: 4}];
ps[0].x = 9;           // assign to a field of a struct element
var b: Point = ps[0];  // value copy (changing b.x does not change ps[0].x)
```

- **Value semantics:** assignment and passing to a function produce an independent value; for struct slices the elements are copied too (after `b = a;`, changing `b` does not affect `a`). The compiler may choose a move (O(1)) only at the last use and within the same block; there is no header sharing (view); other copies are data copies (O(n)), and any write to one copy does not affect the others.
- **Slice literals** (`[1, 2, 3]`, `[Point{...}, ...]`) take ownership of their own data and header. When a `list<T>` value is given where a `T[]` is expected, the data is always deep-copied (O(n)); a list and a slice never share header/data, so later changes to the list do not affect the slice.
- **Return:** a locally owned slice is moved out; if a parameter or borrowed slice is returned, a new slice that copies its own data is produced.
- **Global slices:** `var g: Point[] = [Point{x: 1, y: 2}];` can only be initialized with constant literal elements (including nested struct literal fields). The data block and header are set up inside `main`, so the initializer cannot use variables, calls or arithmetic. Assigning to a global slice frees the old value and takes ownership of a copy of the new one; `g = g;` has no effect. A call result or a slice literal is taken over directly.
- **Compile-time bounds checking:** a negative constant index, or a constant index out of range on a slice whose length is known at compile time, is a compile error (`slice index is negative/out of bounds (compile-time constant)`). A slice whose length is known at compile time is a local variable initialized with a literal, or copied from such a slice.
- **Zero-cost access:** an access that is proven in-bounds at compile time (e.g., `a[0]`) generates no check at all. Dynamic-index access (e.g., `a[i]`) performs a single unsigned comparison; if out of bounds, the program stops cleanly with `rapidc: runtime error: index N out of bounds (len=M) in slice index`.
- **Loop versioned bounds-check elimination (M73):** for the pattern `while (i < n) { ... a[i] ... i++ }` (LLVM backend, without PGO), a guard `i >= 0 && n <= len(a) && a != null` is checked once at loop entry. If the guard passes, the body runs without bounds checks; if it fails, the old checked body runs, so the safety guarantee and the error message are unchanged. It applies only to loops whose body ends with `i++`/`i = i + 1` and that do not modify the guarded container in the body.
  The slice header and data are kept valid for the duration of access by the compiler's ownership/move rules; normal builds do not perform region-ledger checks. In `--reclaim` mode the full checking path is used for tagged pointer validation. `len(slice)` and `for (v in slice)` read the length from the header directly.
- A slice with a zeroed struct field that is empty (null) gives a clean `unsafe memory access` error when accessed.

### Dynamic list (`list<int>`, `list<byte>`)
```
var xs: list<int> = [1, 2, 3];   // or [] (empty)
push(xs, 4);        // appends to the end; doubles the capacity if needed
var ys: list<int> = listCopy(xs); // independent deep copy
len(xs);             // number of elements (from the header)
```
Stored on the heap with a `[len:8][cap:8][data...]` header. `push` automatically updates `xs` to the new pointer if needed. `push` is reserved by the compiler; `len`/`listCopy` are in the `std/std.rapid` library.

`xs[i]` read/write and `for (x in xs)` work on both slices (`T[]`) and `list<int>`/`list<byte>`. A `list<T>` can only hold `int`/`byte`; use a slice for other element types.

---

## 9. Strings

```
var s: string = "merhaba\ndunya";   // escapes \n \t \" \\ are supported
var t: string = s + "!";            // concatenation (rapidc_strcat)
s == t;  s != t;  s < t;            // strcmp-based comparison
s[i];                                 // read a byte (no write)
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
Fields are separated by `;` or `,` — a separator is required **after every field** (including the last one); omitting the trailing separator is a parse error. The field order in a struct literal does not have to match the declaration order. `private struct` restricts it to its file. Field access can be chained (`o.inner.a`), and nested struct fields are supported.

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
If a member has no value, it is the previous member's value + 1 (the first member starts at 0). `private enum` restricts it to its file.

---

## 12. Pointers

```
var x: int = 42;
var p: int* = &x;      // take address
var pp: int** = &p;    // pointer to pointer
var ppp: int*** = &pp; // three-level pointer

*p;          // dereference (read)
*p = 100;    // dereference (write)
**pp;        // double dereference
***ppp;      // triple dereference
```
`T*` can be applied to any `base_type`. `void*` is implicitly compatible with any `T*` (assignment, argument, return, comparison); dereferencing, indexing and pointer arithmetic on `void*` are rejected. `T**` and `T***` are supported. Two pointers can be compared with `==`/`!=`/`< <= > >=`/`-` (difference); if their pointee types differ (and neither is `null`), it is a semantic error. `null` can be compared with any `T*` (it has no fixed pointee type of its own).

`&` can only be applied to an "addressable" lvalue (a variable of a type for which `type_ptr_ok()` holds, such as `int`/`byte`) — the address of `float`/`double` lvalues cannot be taken.

### 12.1 Pointer arithmetic (C semantics)

`+` and `-` between `T*` and `int` are supported (and the reverse order `int + T*`); `T* - T*` gives the number of **elements** between two pointers (not the byte difference). The operation is scaled by the pointee type — `p + 1` moves forward by the byte size of the pointed-to type (8 for `int*`, 1 for `byte*`). `p++`/`p--` work with the same scaling rules.

```
var a: int[] = [10, 20, 30, 40, 50];
var p: int* = &a[0];
io::out(*(p + 1));   // 20  — scaled: a[1]
io::out(*(2 + p));   // 30  — int + T* also works
var q: int* = p + 3;
io::out(q - p);      // 3   — element difference
p++;
io::out(*p);         // 20
```

Direct `p[i]` read/write on `T*` is also supported (equivalent to C's `p[i] == *(p+i)`), with the same scaling:

```
io::out(p[1]);        // a[1] == 20
p[2] = 300;           // writes a[2] (while p is at a[0])
io::out(a[2]);        // 300
```

Only `+` and `-` can be used; `int - T*` (reverse subtraction) and other arithmetic such as `*`/`/`/`%` on pointers are semantic errors — mirroring C's same restrictions.

---

## 13. `io::` — input/output

```
io::out(x);                        // single value + newline
io::out("Merhaba, {}! Yas: {}", name, 25);  // formatting with {} placeholders
var line: string = io::in();       // read one line from stdin (trailing \n is removed)
```
Multi-argument `io::out(fmt, ...)` replaces each `{}` in `fmt` with the arguments in order (int/byte/string can be mixed); **float/double are not supported** in this form — only the single-argument `io::out(f)` prints a float, using the `%g` format.

**File I/O (raw syscall wrappers):**
```
io::open(path: string, flags: int, mode: int): int   // returns fd; on error: negative
io::read(fd: int, buf: byte*|int*|string, count: int): int
io::write(fd: int, buf: byte*|int*|string, count: int): int
io::close(fd: int): int
io::errno(): int   // errno of the last io:: call (only meaningful on failure)
```
Common flag values (no constants in the language yet, so raw ints are passed):
`O_RDONLY=0 O_WRONLY=1 O_RDWR=2 O_CREAT=64 O_TRUNC=512 O_APPEND=1024`
(combined with bitwise or, e.g. `O_WRONLY|O_CREAT|O_TRUNC = 577`).

---

## 14. Systems programming primitives

```
var p: int* = alloc(64);   // malloc-like, size in bytes
*p = 42;
free(p);

var pid: int = syscall(39, 0, 0, 0, 0, 0, 0);  // raw Linux syscall (SYS_getpid)
```
`syscall` takes between 1 (number only) and 7 (number + 6 arguments) int arguments. `alloc`/`free`/`syscall` are reserved names.

**Memory safety:** the compiler tracks all heap blocks (alloc, lists, strings, slices, map/array) and the address regions of `&local`/`&global` in a runtime registry. Raw `T*` reads/writes, and list and string indexing, are validated; null, out-of-bounds, freed (use-after-free) or unknown addresses produce a clean `unsafe memory access` error. Compile-time checks apply to constant indices on slices; a proven access has zero checks, and a dynamic index uses a single unsigned comparison (see §8).

The language's **default memory model is generation-tagged reclamation**: freed blocks are reused immediately without quarantine, and the raw `alloc` pointer carries a 16-bit generation tag in its top 16 bits. An access or `free` through an old generation gives a `use after free` / `double free` error; even if the block is reused, an old pointer cannot read the new data. Lists, strings, slices and runtime blocks share the same pool. Generation tags are cleared by the code generator for pointers passed to `extern fn` (C FFI) calls; the C side always sees raw addresses. In a 10M alloc/free loop, peak RSS is about 13.6 MB. The `--reclaim` flag is accepted for backward compatibility and has no effect. On freestanding/baremetal targets there are no generation tags (`rapidc_alloc_tagged` = `rapidc_alloc`).

---

## 15. Modules (`use`)

```
use "file.rapid";              // import (source-level preprocessor)
use "file.rapid" as alias;     // import under an alias
```
`use` is a text-merging step that runs in `main.c` before `yyparse()` is called — the lexer/parser do not know it is more than one file. If the same file is `use`d from several places, it is included only once (diamond import); cyclic `use` is rejected at compile time.

With an aliased import, the public top-level names of that file are accessible only via `alias::name`:
```
use "vecmath.rapid" as vm;
io::out(vm::add(3, 4));
```

`private fn`/`efn`/`struct`/`enum` restrict the definition to its own file — no other file that `use`s it (even via an alias) can access it. A module's own `main` is always implicitly treated as private, except in the entry-point file (so two files' `main`s do not conflict).

Paths in `use` are relative to the file that uses them (absolute paths are also accepted).

---

## 16. FFI — external functions

For details see `docs/FFI-MANUAL.md`; short summary:

### extern fn — declaring a C function
```
extern fn strlen(s: string): int;
extern fn printf(fmt: string, ...): int;   // varargs: a trailing `, ...`
extern fn exit(code: int): void;
```
No body, ends with `;`, the return type must always be written explicitly. It can only be called directly by name (it cannot be taken as a function value).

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

No C helper file is needed. For details and supported types, see the `docs/FFI-MANUAL.md` and `docs/RAPID-MANUAL.md` sections.

### keyword — renamable FFI shortcut
```
keyword sqrt(x: double): double  => extern "sqrt" from "m";
keyword httpGet(url: string, out_status: int*): string
    => extern "rapidc_http_get";
```
`keyword NAME(...) => extern "csymbol" [from "library"];` is converted, in a purely textual expansion step (`module.c`) without touching the compiler code, into a `link` + `extern fn` pair (plus an `efn` forwarding wrapper if the name differs). It can be defined inside a `use`d file — so an "FFI keyword library" can be collected in a separate `.rapid` file and shared between projects. The standard library is built on top of this: `std/math.rapid` (libm, 28 functions) and `std/net.rapid` (simple HTTP GET via libcurl).

---

## 17. Error messages

`rapidc` checks the source in two stages:

**Syntax errors (parser):** printed as `file:N: parse error: message`, with the file path and line number (M42; for files included with `use`, the file's own line). The parser does not stop completely at a syntax error — it skips the broken statement/definition up to the next `;` or `}` and keeps parsing the rest of the file, so multiple syntax errors can be reported in one run. If there is any syntax error, compilation still fails with `parse failed`.

**Semantic errors (M42):** printed as `file:N: semantic error: message: name`. The location is the line of the innermost expression/statement containing the error; for expressions spanning several lines, the line of the last token may be shown. Rare errors without a location (e.g. `no main function found`) are printed in the old format (`semantic error: message: name`).
The semantic check also does not stop at the first error — it collects all errors, reports them all, and then fails with `semantic check failed`.

---

## 19. Standard core library: `std/std.rapid` and overloading (M41)

```
// len, listCopy, toInt, toString, toFloat, toDouble, syscall: NO use line is needed,
// std/std.rapid is automatically included in every program (to disable: rapidc ... -nostd)
io::out(toInt("42") + len("abc"));   // without prefix (legacy style)
io::out(std::toString(7));           // prefix optional
```
The library is written with `module std global;`: its names are not mangled, and the `std::` prefix is dropped. An explicit `use "std/std.rapid" as s;` also works as an additional prefix (`s::toInt`). If an explicit `use` path cannot be found relative to the file, it is searched for in `rapidc`'s directory.

**Overloading:** multiple `fn`/`efn` definitions with the same name but different parameter types are allowed:
```
fn show(x: int): string    { return "int"; }
fn show(x: string): string { return "str"; }
```
Selection is made by argument types (exact match is preferred over integer/float compatibility; on a tie, the first definition wins). An identical signature is a `redeclaration` error; `extern fn` cannot be overloaded.
The bare name of an overloaded function (`var f: fn(int): int = show;`) binds to the first definition.

Internal functions remaining in the compiler: `push`, `alloc`, `free`, `toInt(enum)`.

### 19.1 Library additions (`std/`)

The standard library uses a hierarchical `module::SubModule::Function(...)` (PascalCase) API; the full list of signatures is in `AGENTS.md` and `API_CONVENTION.md`.
Files: `std/std.rapid`, `sys.rapid`, `net.rapid`, `str.rapid`, `math.rapid`, `matrix.rapid`, `vec.rapid`, `ds.rapid`, `map.rapid`, `list.rapid`, `clib.rapid`, `simd.rapid`.
Examples: `std::Conv::ToInt(s)`, `sys::File::Read(path)`, `str::Edit::Trim(s)`, `math::Sqrt(x)`, `vec::Int::Push(v, x)`, `ds::Stack::Top(s)`, `matrix::Get(m, r, c)`, `map::StrInt::Set(m, k, v)`, `list::Sort(xs)`.

---

## 18. Known limits

- Slice bounds checking is removed entirely only for fixed indices that are proven at compile time. A dynamic index (`a[i]`) performs a single comparison at runtime; out-of-bounds access gives a clean error (as in Rust). If the slice length is not known at compile time (function parameters, call results, assignments from a slice whose length is unknown), even constant indices are checked at runtime.
- Slices cannot be produced from a raw pointer, and there is no `null` slice value (the type system rejects assigning `null` to a slice; slice access on a zeroed struct field gives a clean error). Slice ownership is managed by the compiler's copy/move rules; the user has no explicit lifetime or borrow syntax.
- For `float`/`double`: no pointers, no `++`/`--`, no `list<T>` element type (`float[]`/`double[]` are supported in slices), not supported inside multi-argument `io::out(fmt, ...)`, and no implicit conversion to integer types.
- For `int8..64`/`uint8..64`: no pointers (like `int32*`) — only `int*`/`byte*`.
- `fn(...)` closures copy the values they capture; `extern fn` cannot be taken as a function value.
- Passing/returning an `array`/`struct` by value to an `extern fn` has not been tested, so C ABI compatibility is not guaranteed.
- Generic functions have no explicit type arguments (`f<int>(...)`); a `T*` return type is rejected; the type cannot be inferred from a `T*` parameter whose pointee is a struct; there are no generic `struct`/`enum`s (see §7).
- Semantic error messages include the line number and source line (`file:line: semantic error: ...`); rare errors without a location (e.g. `no main function found`) print only the message.

---

## 20. Error handling (M43)

Error handling is a simple adaptation of Zig's "error union" model: there are no exceptions, no hidden control flow, and **ignoring an error is a compile error**.

### Syntax

```
fn parse(s: string): !int {          // `!T`: returns an int OR raises an error
    if (len(s) == 0) { fail error::Empty; }
    return toInt(s);
}

fn twice(s: string): !int {
    var v: int = try parse(s);       // if there is an error, exit from HERE with the same error
    return v * 2;
}

fn main() {
    io::out(twice("21") catch 0);    // default value on error: 42
    io::out(twice("") catch -1);     // -1
    io::out(errname(lasterr()));     // "Empty"
}
```

| Construct | Meaning |
|---|---|
| `: !T` | The function may return `T` or raise an error (also `!void`). |
| `fail error::Name;` | Exit this function with the error `Name`. Valid only in a `: !T` function. |
| `try call` | If there is an error, return with the same error; otherwise yield the value. Only in a `: !T` function. |
| `call catch default` | If there is an error, "catch" it and use `default`(evaluated only if an error occurs). For a `!void` call, the default is only for side effects (`f() catch io::out("error");`). |
| `error::Name` | An error value (an `int` code, ≥ 1). Automatically defined on first use. |
| `lasterr()` | The code of the most recent error caught by `catch` (from `std`; 0 if none has been caught). |
| `errname(code)` | The name of an error code (`error::Empty` → `"Empty"`). |

`catch` is the lowest-precedence binary operator (`a() catch b + c` = `a() catch (b + c)`).
`try` binds tightly like a unary operator (`try a() + try b()` = `(try a()) + (try b())`).

### Rules enforced by the compiler

- A call that can raise an error may **only** be used with `try` or `catch`. `var x: int = parse(s);` and a standalone `parse(s);` are semantic errors.
- `try` and `fail` are valid only in a function that is itself `: !T`. `main` cannot be `!T`: you must finish errors with `catch`.
- `try`/`catch` apply only to a **call** that can raise an error.
- The type of the `catch` default must be compatible with the call result (for a `double` result, `1.0` not `1`).
- A function that can raise an error cannot be taken as a function value (`var f: fn(): int = p;` is an error).
- A struct value cannot be returned from a `: !T` function (for now); an `extern fn` cannot raise an error.

### How it works

A function that raises an error writes a non-zero code into the global `rapid_err` variable at the moment of the error and returns an empty value. `try` checks this variable after the call and, if it is set, leaves the function; `catch` moves the code into `rapid_last` and clears it. Because the compiler does not allow errorable calls outside `try`/`catch`, `rapid_err` is always 0 in normal code. Cost: one memory read and one branch after each errorable call; no extra allocation, no `unwinding`, no runtime type information.

### Limits (deliberate or not yet done)

- An error has **no payload**: it has only a code and a name. There is no `catch |e|` binding; use `lasterr()` instead (it returns the most recently caught one).
- Error names are not declared: `error::Name` is defined on first use and lives in **a single shared namespace across all modules**. A typo (`error::NotFond`) silently becomes a new error.
- The error state (`rapid_err`/`rapid_last`) is not thread-local; `try`/`catch` and `fail` can affect the shared error across concurrent threads.
- `defer` runs in LIFO order on block/return/break/continue/fail exits; inside a `defer`, `return`/`break`/`continue`/`fail` and nested `defer` are forbidden.
- `thread::spawn(fn)` takes a zero-parameter function value and returns an `int` handle; `thread::join(h)` returns the result (`int`/`bool`/`byte`/`void`). The hosted runtime uses pthreads; there are no threads on freestanding/baremetal targets.
