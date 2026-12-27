# Memory model — invisible, compile time

This document records the design and implementation history of Rapid's memory
model. The current state for slices, struct slices and slice safety is in the
"Slice safety (T4/T5)" section; for the memory-safety layer (M66–M71) see the
relevant headings below. Verified current suite results:
LLVM 163/0/4 (default), m71 12/12, m73 3/3 (passed/failed/skipped). QBE removed.

Constraints:
1. The language syntax does not change. No new keyword, type, marker or
   annotation.
2. The output of correctly working existing programs does not change.
3. O(1) cost at runtime, deterministic destruction, automatic deallocation.

The user only sees their own code. The compiler statically chooses
sharing/moving/copying decisions and deallocation points.

## Status (implementation)

**A1 implemented** (local list variables, parameters, returns, assignments).
Test suite: `tests/m45` (7 tests). Verification: normal suite, freestanding
suite, ASan (`cc -fsanitize=address`) over the whole suite with 0 memory
errors, 0 leaks in m45 tests.

Rules implemented:
- The local ownership flag (`owned`) changes only at declaration and
  assignment; it is path-independent.
- Move (D1): if the source local is the LAST reference and at the same block
  depth. Otherwise copy (D3, O(n)). Fresh values (calls, literals) are owned
  directly.
- Parameters: a list parameter that is `push`ed or reassigned in the body is
  copied on entry (owned); others are borrowed (no copy).
- Destruction: at block exit, in reverse declaration order; on `return`
  (except the local whose value is returned), `break`, `continue`, `try`/`fail`
  error exits, and function end.

Deliberate deviations:
- At the A1 stage D2 (shared borrow) did not exist yet: every non-last alias
  was a copy (O(n)); D2 was added in A2 (see below).
- Borrow scope is not lexical but "last reference" based (simple, safe side).

Bugs fixed at this stage:
- `b = [..]` assignment left the literal on the stack (not wrapped in heap).
- In-block list declarations were not added to the local table (ownership
  could not be tracked).
- `push` into a list parameter freed the caller's header, causing a double free.

**A2 and D2 also implemented** (test suite `tests/m46`, 5 tests; total 92 tests).
- D2 (read-only sharing): if neither side mutates and the target lives inside
  the source's block, `var b = a;` shares the header (O(1), no copy). While a
  view exists, the owner cannot move. A view flag prevents the owner from
  destroying.
- A2 (ownerless results): a list discarded with `f();` is freed immediately;
  temporary lists used as arguments such as `len(f(x))`, `g(f(x))` are freed
  at statement end (and before `return`). Loop conditions and `&&`/`||`
  operands free their own temporaries in the block where they are evaluated.

**A3 also implemented** (test suite `tests/m47`, 2 tests; total 94 tests).
- List fields of a struct belong to the struct: in a literal the list field is
  wrapped in heap; `var c: S = b;` is a deep copy (fields copied);
  `b.xs = e;` frees the old value and takes ownership of the new one; a struct
  local is freed with its fields on scope exit, `return`, `break`/`continue`
  and function end (except the returned struct).
- A struct parameter whose field is mutated in the body is deep-copied on entry.
- Generics: each instance is compiled with its own type, so list-typed instances
  need no separate drop mechanism. A bug that broke the name of a list-typed
  instance (`ident__list<int>`) was fixed at this stage.

Additional bugs fixed:
- A list literal passed as an argument was read as a raw block header on the
  stack (wrong length).

**A5 implemented** (test suite `tests/m65`, 2 tests).
- Slices (`T[]`) joined the ownership model. Header `{length, data, owner}`:
  a slice literal owns its data and its header; `list<T>` → `T[]` conversion
  and slice copies always deep-copy the data (O(n)); header/view sharing was
  removed because it violated value semantics (see §2). Slice locals are
  deterministically freed on scope, `return`, `break`, `continue` exits; on
  `return` an owned local slice is moved, parameters/borrows are copied.
  Slice headers and data do not leak; expression-temporary slices are freed
  at statement end.
- Safe raw `alloc` locals: `var p: T* = alloc(n);` is treated as owned if the
  variable is neither manually `free`d nor escapes (returned, passed as call
  argument, assigned elsewhere, `&p` taken, used as I/O argument). In that case
  the compiler frees it automatically at block exit/`return`/`break`/`continue`.
  If it escapes or is returned, behavior stays as before (user-managed); auto-free
  is conservative and never frees incorrectly.
- `io::out(double)` temporary string copy is now freed.
- Verification: normal suite; ASan (`-fsanitize=address`, `detect_leaks=1`) on
  m65 tests and slice/alloc scenarios: 0 leaks, 0 memory errors.

**M66 implemented:** runtime memory safety for the whole language
(test suite `tests/m66`). Verification: 3 application tests
(`test_m66_app_matrix/ring/map`) with 0 errors/leaks under ASan;
`fuzz/run_fuzz_mem.sh` with 620 valid programs under ASan+LSan with 0 errors;
`fuzz/run_fuzz_bad.sh` with 350 deliberate violations caught at runtime;
`fuzz/run_mutate.sh` (ASan+UBSan on the compiler) with 3300+ mutations found
two compiler memory bugs and fixed them (`codegen.c` dangling local buffers,
`module.c` end-of-file read overrun); the ownership fuzzer found the old QBE
backend's loop-back-edge spill bug; QBE removed. Final rounds: zero memory
errors, zero missed violations, zero sanitizer findings.
- **Registry:** every heap block is tracked in hosted and freestanding/baremetal
  runtimes (lists, strings, slices, map/array, runtime temporaries) — hash
  based, O(1) average lookup.
- **Raw `T*` access:** every `*p` read/write and `p[i]` read/write (all
  widths, including struct copies) is validated at runtime. Null, out of
  bounds, freed (use-after-free) or unknown addresses produce a clean error
  (`unsafe memory access ...`) before memory is corrupted.
- **Local/global addresses:** `&local`, `&param`, `&field` and `&global` are
  registered. Function-outliving locals (`return &x`) are invalid; use gives
  an error. Global addresses are valid for the whole program.
- **`free`:** double free, freeing an interior pointer and `free(NULL)` are
  handled safely. In the default model a freed block is reused immediately
  without quarantine; a raw `alloc` pointer carries a generation tag in its top
  16 bits (see §M71/M74). Pointers of an old generation are caught as
  UAF/double-free; the registry is periodically compacted. Thus long
  alloc/free workloads do not grow memory with total allocation count.
- **Leak-free:** on program end (`main` return, `rapidc_exit`, destructor) all
  still-allocated blocks are freed deterministically. Forgotten `destroy`,
  `alloc` written into a struct field and escaping raw pointers therefore do
  not leak. Verified with ASan (`detect_leaks=1`): 0 leaks.
- **Bounds:** `extern fn` arguments that are pointers are freely usable on the
  C side; memory safety of C code is the outside world's responsibility.
  Dereferencing an unregistered pointer returned from C on the Rapid side
  safely errors.

**A4 and bounds work also implemented** (test suites `tests/m45`–`tests/m47`;
total 96 tests).
- Strings: every string local is owned and lives on the heap. Literals and
  other sources are copied; `null` is preserved in copies
  (`rapidc_strdup_nn`). A string written into a container (array element,
  struct field) is copied; the container owns its own copy.
  The old `strcat_tmp` mechanism is the compiler's static temporary list (not
  a runtime registry); statement-end frees were added to it.
- Struct return: `return` copies the struct into a heap shell (stack memory is
  not returned). The caller frees the shell after a byte copy; struct call
  results in the middle of an expression are registered as temporaries and
  freed together with their list fields.
- Accessing a field of a struct call result (`mk(2).xs`) is supported.
- `push` works on a list field of a struct (the header is written back to
  the field).
- Warning for raw `alloc`: if an `alloc` result is assigned to a local that is
  never `free`d and does not escape, a warning is emitted (escape analysis is
  conservative).
- Explicit `free(x)` frees an owned local and sets the variable to NULL.

Known remaining limits (after M66; do not affect correctness):
- Maps (`std/map.rapid`) are also reclaimed by program-end cleanup even if
  `map::*::Free` is not called.
- Raw `alloc` results written into struct fields are tracked by the M66
  registry and cleaned up at exit.
- List/slice copies never share headers (see §2); copying is O(n), only D1
  move is O(1).
- `T*` and explicit `free` are checked at runtime; the C/FFI (`extern fn`)
  boundary is trusted.

---

## Slice safety (T4/T5, current state)

Slices `T[]` are no longer fixed-size arrays but a value-semantics type: header
`{length, data, owner}` (24 bytes, heap) plus a separate heap data block. The
element type can be scalar, `string` or `struct`.

- **Struct slices:** `Point[]` and similar struct-element slices; field
  assignment `a[0].x = 9`, `a[1].y += 10`, struct element copy
  (`var b: Point = a[0]`) and nested struct literals
  (`Line{a: Point{...}, b: Point{...}}`) are supported. Value semantics are
  preserved at element level.
- **Global slices:** `var g: Point[] = [Point{x: 1, y: 2}];` can only be
  initialized with constant literal elements (nested struct literal fields
  included; recursive `glob_struct_lit_ok` validation). The data block and
  header are set up at `main` start via `rapidc_slice_alloc`. On assignment to
  a global, local/global RHS is deep-copied, a call result or slice literal is
  taken directly, the old value is freed before assignment, and `g = g;` is a
  no-op.
- **Compile-time bounds checking:** `semantic.c` folds constant integer
  expressions; a negative constant index and an out-of-bounds constant index on
  a slice whose length is known at compile time is a compile error. Length is
  tracked (`known_len`) for literals and locals copied from literals; it is
  reset on other assignments. In-bounds constant indices are marked
  `bounds_proven`.
- **Zero-cost access:** in normal builds slice indexing makes no region-registry
  call (`rapidc_ptr_check_addr` / `_idx`); header and data validity are
  guaranteed by the ownership/move/copy rules. `bounds_proven` accesses have
  no bounds check either. Dynamic indices keep a single unsigned comparison;
  out-of-bounds access reports `out of bounds ... in slice index`. `len(slice)`
  and for-in length read the header directly. A null header (zero-initialized
  struct field) gives a clean error. Because the generation-tagged memory model
  is the default, the full check path is always active for tagged-pointer
  resolution; freestanding/baremetal runtimes have the same slice helpers
  (`rapidc_slice_data_alloc`, `rc_slice_hdr`, data validation).
- **Tests:** `tests/m64/test_m64_slices`, `test_m64_struct_slices`,
  `test_m64_struct_slice_values`, `test_m64_global_struct_slice`,
  `test_m64_global_struct_slice_nested`, `test_m64_global_slice_assignment`,
  `test_m64_slice_compile_time_bounds`; compile-error tests
  `test_m64_slice_const_oob_error`, `test_m64_slice_const_negative_error`,
  `test_m64_slice_const_assign_oob_error`. `tests/m68/run_m68.sh` verifies that
  dynamic out-of-bounds slice access reports a clean error.

## 1. Existing bug

```rapid
fn main() {
    var a: list<int> = [1, 2];
    var b: list<int> = a;   // independent copy (D3), no header sharing
    push(b, 3);             // affects only b
    io::out(len(a));        // 2
}
```

Under the old model this program behaved wrongly (header sharing led to a
dangling pointer). After A1 the copy is independent. So invisibility also
covers this bug fix: the wrong output becomes correct, correct ones are
untouched.

---

## 2. Invisible decisions: four cases for every alias

For every `var b = a;` (and `b = a;`, parameter passing, `return`) the
compiler decides in this order. Each case is O(1) or provably O(n).

**D1 — Move (move), O(1).** If `a` is never used after this point (last-use
analysis), the header transfers to `b`. No destructor is generated for `a`.

**D2 — Header sharing (removed).** Previously the header was shared when neither
side mutated. This changed value semantics through paths mutation scanning did
not see (writes inside calls, C intrinsics, copy into struct fields): `b[0] = 99`,
`b[0].x = 9` or `sort(b)` given a copy affected the other copy. Header/view
sharing was therefore removed entirely from list and slice copies.

**D3 — Copy (copy), O(n).** Every alias point other than D1 (move) deep-copies
the data; copies are fully independent.

**D4 — Parameters.** A list parameter is borrowed. If the body `push`es into it
or reassigns it, a copy is taken at entry (D3). Element assignment
(`xs[i] = v`) works on the borrowed data and affects the caller's list
(`std/list.rapid`'s in-place helpers such as `list::Reverse` rely on this).

**D5 — Return.** `return a;` is D1 (move) for a local `a`. Returning a
parameter borrows, so it is copied (D3).

**Why not always copy:** on last use in the same block the header is moved
(D1, O(1)); all other alias points stay on the safe side and copy.

---

## 3. Destruction (deallocation)

- An owning variable is freed at scope exit in reverse declaration order.
- Exit paths: scope end, `return`, `break`, `continue`, `fail`, `try`
  propagation. Every live owning list is destroyed at each exit.
- Moved (D1) variables are not destroyed.
- Conditional move: if moved in one branch but not the other, the compiler
  treats that variable as unconditionally owned and separates copy/destruction
  decisions per branch. No runtime flag is needed; each branch gets its own
  destruction statically.
- List elements are scalars, so destruction is a single `free`: O(1).

---

## 4. Scope: what can be invisible and what cannot

| Item | Invisible? | Note |
|---|---|---|
| `list<int>`, `list<byte>` locals | Yes | D1–D5 |
| List parameters and returns | Yes | D4, D5 |
| List fields inside structs | Yes | Fields freed in field order; drop glue |
| Lists in generic functions | Yes | Monomorphization gives concrete copies |
| Runtime string temporaries | Yes | Static destruction points instead of `strcat_tmp` |
| `alloc`/`free` and `T*` | **Yes (M66)** | Runtime registry: bounds/liveness/double-free checks |
| `extern fn` and FFI calls | Partial | If a raw pointer is passed, responsibility is the caller's |

**Why the "no" part is "no":** `alloc` returns a `T*` that can be copied
without limit, stored via pointer arithmetic and passed to C. Tracking its
use statically would require either visible rules for the user or rejecting
programs; both are visible. Therefore raw `T*` access is not proven at compile
time; from M66 it is checked by the runtime registry (null, bounds,
use-after-free, double free return clean errors). The compile-time ownership
model applies to list, string, struct and slice values; slice access
additionally gets compile-time bounds checking (see "Slice safety" above).

**Strings.** String literals are static data and are not destroyed. Strings
produced at runtime follow the same D1–D3 rules; today's `strcat_tmp` tracking
is replaced by the compiler's static destruction points. This does not change
output; it only removes the runtime registry.

---

## 5. Error messages

The compiler emits a warning — but does not reject the program — in the one
case where the invisible solution is insufficient (e.g. the user stores an
`alloc` result in two places and frees one). This warning is written with the
existing diagnostic infrastructure. No new language element is needed.

---

## 6. Rejected alternatives

- **Always copy:** every alias O(n). Correct but unacceptably costly.
- **Runtime reference counting:** a counter on every assignment. Violates the
  "no runtime tracking" goal.
- **New syntax (`own`, `&T`, `box`):** burdens the user base; rejected.
- **Visible move error (E-MOVE):** instead of rejecting correct programs, the
  invisible copy/sharing alternative is preferred in that case.

---

## 7. Implementation stages

| Stage | Scope | Test suite |
|---|---|---|
| A1 | List locals: D1–D3, scope-exit and exit-path destruction | `tests/m45` |
| A2 | Parameters and returns (D4, D5) | `tests/m46` |
| A3 | Struct fields and generics (drop glue) | `tests/m47` |
| A4 | String temporaries, removal of `strcat_tmp_*` | `tests/m48` |

At each stage: the existing 80 and 65 tests must still pass unchanged; new
tests show programs with wrong output now work correctly (§1 example); UAF/leak
checks with ASan (`-fsanitize=address` via the `cc` wrapper).

---

## 8. Open questions

1. **Scope of last-use analysis:** should last use inside loops be treated as
   the whole loop body (simple, safe) or finer? Recommended: simple.
2. **Raw `alloc`:** should the compiler only warn, or stay completely silent?
   Recommended: warn only.

**M68 implemented** (test suite `tests/m68`): speed and safety tightening.
- **Inlined bounds check:** list, slice and string indexing now use a single
  unsigned comparison + branch on the hot path; on failure the same runtime
  checker is called and exits with the same message. Safety is identical; call
  cost is removed (in a 160M-access loop benchmark on the same machine:
  ~1.0 s → ~0.35 s).
- **Null string indexing safety:** `s[i]` now checks `s == null` first;
  previously `s[0]` passed the bounds check on a null string and accessed
  address 0 (segfault). Now it reports `unsafe memory access (null string)`.
  Hosted and freestanding runtimes behave the same.
- **Constant folding:** integer constant expressions (arithmetic, bitwise,
  shifts, division/remainder, comparison, unary minus, narrow-type truncation)
  are evaluated at compile time; division by zero is not folded, the runtime
  error is preserved. Shift overflow and `INT64_MIN / -1` wrapping semantics
  are preserved exactly.

## M69: performance optimizations and memory model

M69 raises speed while preserving the M66/M68 safety rules:

- **Division/remainder by constant divisor:** `x / d` and `x % d` (d a
  positive constant, `1..2^52`) use a floating-point multiplier and a single
  correction step; values with `|x| > 2^52` use `idiv`/`rem`. Results match C
  semantics (truncation toward zero) for every signed 64-bit value; division
  by zero is preserved.
- **Hot range cache:** pointer indexing compares against `rapidc_hot_lo` /
  `rapidc_hot_hi` inline; outside the range (or on error) the full runtime
  check runs. `free`, growth via `realloc`, scope change and a new region
  registration clear the cache, so access to a freed block still reports
  `use after free` (generation tag mismatch).
  Accesses inside a block but outside the cache (e.g. after `&a[1]`) go
  through the full check and are handled correctly.
- **Registry buckets:** address→block buckets use one node per 4 KB page
  (previously 64 bytes); registry memory and setup time drop for large arrays.
  With no live block, a dead record is returned, so double-free and
  use-after-free are still caught; after a `realloc` move, the live record is
  preferred even if the address is reused.
- **List growth:** `push` writes inline when capacity is available. When full,
  blocks grow via `realloc`; the old address is marked dead and freed
  immediately. View sharing between list and slice is no longer produced
  (`var v: int[] = l;` copies the data); the old view path is kept in code
  for backward compatibility.

## M70: shortening generated code

M70 does not change safety rules; it only reduces generated machine code:

- **Assembly peephole:** the QBE backend was removed, so the old amd64 `.s`
  peephole pass is gone too; LLVM `-O2` output is used directly.
- **Pointer checks:** hot-path checks drop to 8 instructions; `free`,
  growth and scope changes also reset `rapidc_hot_nlo`.
- **Constant `%`:** remainder division-fixup (q±1) is no longer generated;
  results are identical, the slow path for `rem` is kept for large values.
- **Runtime:** `runtime.o` and `runtime-musl.o` are built with `-O2`.

## M71/M74: generation-tagged memory reclamation (default model)

Generation-tagged reclamation is now **the language's default memory model**:
it is enabled in every compiled hosted program (`g_reclaim = 1`,
`rapidc_set_reclaim(1)` at `main` start). The `--reclaim` flag is accepted
for backward compatibility and has no effect. In the default model:

- **Immediate reuse:** `free(p)` frees without quarantine. If the same address
  is reallocated, the old registry record is revived; no new record is added,
  so the record/hash set does not grow.
- **Generation tag:** every raw `alloc` result carries a 16-bit generation
  number in its top 16 bits (address in the lower 48 bits).
  `rapidc_ptr_check_addr` and `rapidc_ptr_check_idx` strip the tag, verify the
  live block record and generation match; access uses the untagged address.
- **Error detection:** access through a pointer of an old generation reports
  `use after free`; a second `free` or freeing an old-generation block
  reports `double free`; freeing an interior pointer reports
  `invalid free (interior pointer)`. Out-of-bounds/null accesses report the
  same `unsafe memory access ...` diagnosis as the default mode. A freed and
  reused block is not readable through an old pointer
  (`tests/m71/case_reuse_generation.rapid`); it reports UAF.
- **Memory:** 10M alloc/free loop peak RSS ≈ 13.6 MB. Records are cleaned of
  dead blocks by periodic compaction; the tombstone ring preserves generation
  info during compaction.
- **All blocks:** besides raw `alloc`/`free`, list, string, slice and runtime
  blocks (`rc_alloc`/`rc_release`) join the same pool: they return an untagged
  pointer, call `free()` at release time and run registry/generation checks.
  `realloc`/growth takes a new block and frees the old one immediately; no
  quarantine queue.
- **Two pointer kinds:** a user `alloc(...)` result is a tagged pointer
  carrying the generation in its top 16 bits (`rapidc_alloc_tagged`); internal
  codegen uses (struct shells, lambda environments, closure records) get a raw
  untagged pointer (`rapidc_alloc`). `free` accepts both.
- **FFI boundary:** generation tags are stripped from `T*`/`string` arguments
  going to `extern fn` calls by codegen (`shl 16` + `shr 16`); C always sees
  the raw address.
- **Limits:** the 16-bit generation wraps after 65536 alloc/frees; if the same
  address and generation are reproduced, an old pointer is indistinguishable.
  Freestanding and baremetal targets have no generation tag:
  `rapidc_alloc_tagged` equals `rapidc_alloc`, and `rapidc_ptr_untag` and
  `rapidc_set_reclaim` are no-ops. M71 safety tests (`tests/m71/run_m71.sh`)
  are run separately on both backends.

Addresses escaping a function (e.g. `return &x`) are invalid; use reports an
error. Global addresses are valid for the whole program.
- **`free`:** double free, freeing an interior pointer and `free(NULL)` are
  handled safely. In the default model a freed block is reused immediately
  without quarantine; a raw `alloc` pointer carries a generation tag in its top
  16 bits (see §M71/M74). Pointers of an old generation are caught as UAF/
  double-free; the registry is periodically compacted. Thus long alloc/free
  workloads do not grow memory with total allocation count.
- **Leak-free:** on program end (`main` return, `rapidc_exit`, destructor) all
  still-allocated blocks are freed deterministically. Forgotten `destroy`,
  `alloc` written into a struct field and escaping raw pointers therefore do
  not leak. Verified with ASan (`detect_leaks=1`): 0 leaks.
- **Bounds:** pointers passed to `extern fn` (C/FFI) can be used freely on the
  C side; memory safety of C code is the outside world's responsibility.
  Dereferencing an unregistered pointer returned from C on the Rapid side
  safely errors.

**A4 and bounds work also implemented** (test suites `tests/m45`–`tests/m47`;
total 96 tests).
- Strings: every string local is owned and lives on the heap. Literals and
  other sources are copied; `null` is preserved in copies
  (`rapidc_strdup_nn`). A string written into a container (array element,
  struct field) is copied; the container owns its own copy.
  The old `strcat_tmp` mechanism is the compiler's static temporary list (not
  a runtime registry); statement-end frees were added to it.
- Struct return: `return` copies the struct into a heap shell (stack memory is
  not returned). The caller frees the shell after a byte copy; struct call
  results in the middle of an expression are registered as temporaries and
  freed together with their list fields.
- Accessing a field of a struct call result (`mk(2).xs`) is supported.
- `push` works on a list field of a struct (the header is written back to
  the field).
- Warning for raw `alloc`: if an `alloc` result is assigned to a local that is
  never `free`d and does not escape, a warning is emitted (escape analysis is
  conservative).
- Explicit `free(x)` frees an owned local and sets the variable to NULL.

Known remaining limits (after M66; do not affect correctness):
- Maps (`std/map.rapid`) are also reclaimed by program-end cleanup even if
  `map::*::Free` is not called.
- Raw `alloc` results written into struct fields are tracked by the M66
  registry and cleaned up at exit.
- List/slice copies never share headers (see §2); copying is O(n), only D1
  move is O(1).
- `T*` and explicit `free` are checked at runtime; the C/FFI (`extern fn`)
  boundary is trusted.

---

## Dilim güvenliği (T4/T5, güncel durum)

Slices `T[]` are no longer fixed-size arrays but a value-semantics type: header
`{length, data, owner}` (24 bytes, heap) plus a separate heap data block. The
element type can be scalar, `string` or `struct`.

- **Struct slices:** `Point[]` and similar struct-element slices; field
  assignment `a[0].x = 9`, `a[1].y += 10`, struct element copy
  (`var b: Point = a[0]`) and nested struct literals
  (`Line{a: Point{...}, b: Point{...}}`) are supported. Value semantics are
  preserved at element level.
- **Global slices:** `var g: Point[] = [Point{x: 1, y: 2}];` can only be
  initialized with constant literal elements (nested struct literal fields
  included; recursive `glob_struct_lit_ok` validation). The data block and
  header are set up at `main` start via `rapidc_slice_alloc`. On assignment to
  a global, local/global RHS is deep-copied, a call result or slice literal is
  taken directly, the old value is freed before assignment, and `g = g;` is a
  no-op.
- **Compile-time bounds checking:** `semantic.c` folds constant integer
  expressions; a negative constant index and an out-of-bounds constant index on
  a slice whose length is known at compile time is a compile error. Length is
  tracked (`known_len`) for literals and locals copied from literals; it is
  reset on other assignments. In-bounds constant indices are marked
  `bounds_proven`.
- **Zero-cost access:** in normal builds slice indexing makes no region-registry
  call (`rapidc_ptr_check_addr` / `_idx`); header and data validity are
  guaranteed by the ownership/move/copy rules. `bounds_proven` accesses have
  no bounds check either. Dynamic indices keep a single unsigned comparison;
  out-of-bounds access reports `out of bounds ... in slice index`. `len(slice)`
  and for-in length read the header directly. A null header (zero-initialized
  struct field) gives a clean error. Because the generation-tagged memory model
  is the default, the full check path is always active for tagged-pointer
  resolution; freestanding/baremetal runtimes have the same slice helpers
  (`rapidc_slice_data_alloc`, `rc_slice_hdr`, data validation).
- **Tests:** `tests/m64/test_m64_slices`, `test_m64_struct_slices`,
  `test_m64_struct_slice_values`, `test_m64_global_struct_slice`,
  `test_m64_global_struct_slice_nested`, `test_m64_global_slice_assignment`,
  `test_m64_slice_compile_time_bounds`; compile-error tests
  `test_m64_slice_const_oob_error`, `test_m64_slice_const_negative_error`,
  `test_m64_slice_const_assign_oob_error`. `tests/m68/run_m68.sh` verifies that
  dynamic out-of-bounds slice access reports a clean error.

## 1. Existing bug

```rapid
fn main() {
    var a: list<int> = [1, 2];
    var b: list<int> = a;   // independent copy (D3), no header sharing
    push(b, 3);             // affects only b
    io::out(len(a));        // 2
}
```

Under the old model this program behaved wrongly (header sharing led to a
dangling pointer). After A1 the copy is independent. So invisibility also
covers this bug fix: the wrong output becomes correct, correct ones are
untouched.

---

## 2. Invisible decisions: four cases for every alias

For every `var b = a;` (and `b = a;`, parameter passing, `return`) the
compiler decides in this order. Each case is O(1) or provably O(n).

**D1 — Move (move), O(1).** If `a` is never used after this point (last-use
analysis), the header transfers to `b`. No destructor is generated for `a`.

**D2 — Header sharing (removed).** Previously the header was shared when neither
side mutated. This changed value semantics through paths mutation scanning did
not see (writes inside calls, C intrinsics, copy into struct fields): `b[0] = 99`,
`b[0].x = 9` or `sort(b)` given a copy affected the other copy. Header/view
sharing was therefore removed entirely from list and slice copies.

**D3 — Copy (copy), O(n).** Every alias point other than D1 (move) deep-copies
the data; copies are fully independent.

**D4 — Parameters.** A list parameter is borrowed. If the body `push`es into it
or reassigns it, a copy is taken at entry (D3). Element assignment
(`xs[i] = v`) works on the borrowed data and affects the caller's list
(`std/list.rapid`'s in-place helpers such as `list::Reverse` rely on this).

**D5 — Return.** `return a;` is D1 (move) for a local `a`. Returning a
parameter borrows, so it is copied (D3).

**Why not always copy:** on last use in the same block the header is moved
(D1, O(1)); all other alias points stay on the safe side and copy.

---

## 3. Destruction (deallocation)

- An owning variable is freed at scope exit in reverse declaration order.
- Exit paths: scope end, `return`, `break`, `continue`, `fail`, `try`
  propagation. Every live owning list is destroyed at each exit.
- Moved (D1) variables are not destroyed.
- Conditional move: if moved in one branch but not the other, the compiler
  treats that variable as unconditionally owned and separates copy/destruction
  decisions per branch. No runtime flag is needed; each branch gets its own
  destruction statically.
- List elements are scalars, so destruction is a single `free`: O(1).

---

## 4. Scope: what can be invisible and what cannot

| Item | Invisible? | Note |
|---|---|---|
| `list<int>`, `list<byte>` locals | Yes | D1–D5 |
| List parameters and returns | Yes | D4, D5 |
| List fields inside structs | Yes | Freed in field order; drop glue |
| Lists in generic functions | Yes | Monomorphization gives concrete copies |
| Runtime string temporaries | Yes | Static destruction points instead of `strcat_tmp` |
| `alloc`/`free` and `T*` | **Yes (M66)** | Runtime registry: bounds/liveness/double-free checks |
| `extern fn` and FFI calls | Partial | If a raw pointer is passed, responsibility is the caller's |

**Why the "no" part is "no":** `alloc` returns a `T*` that can be copied
without limit, stored via pointer arithmetic and passed to C. Tracking its
use statically would require either visible rules for the user or rejecting
programs; both are visible. Therefore raw `T*` access is not proven at compile
time; from M66 it is checked by the runtime registry (null, bounds,
use-after-free, double free return clean errors). The compile-time ownership
model applies to list, string, struct and slice values; slice access
additionally gets compile-time bounds checking (see "Slice safety" above).

**Strings.** String literals are static data and are not destroyed. Strings
produced at runtime follow the same D1–D3 rules; today's `strcat_tmp`
tracking is replaced by the compiler's static destruction points. This does
not change output; it only removes the runtime registry.

---

## 5. Error messages

The compiler emits a warning — but does not reject the program — in the one
case where the invisible solution is insufficient (e.g. the user stores an
`alloc` result in two places and frees one). This warning is written with the
existing diagnostic infrastructure. No new language element is needed.

---

## 6. Rejected alternatives

- **Always copy:** every alias O(n). Correct but unacceptably costly.
- **Runtime reference counting:** a counter on every assignment. Violates the
  "no runtime tracking" goal.
- **New syntax (`own`, `&T`, `box`):** burdens the user base; rejected.
- **Visible move error (E-MOVE):** instead of rejecting correct programs, the
  invisible copy/sharing alternative is preferred in that case.

---

## 7. Implementation stages

| Stage | Scope | Test suite |
|---|---|---|
| A1 | List locals: D1–D3, scope-exit and exit-path destruction | `tests/m45` |
| A2 | Parameters and returns (D4, D5) | `tests/m46` |
| A3 | Struct fields and generics (drop glue) | `tests/m47` |
| A4 | String temporaries, removal of `strcat_tmp_*` | `tests/m48` |

At each stage: the existing 80 and 65 tests must still pass unchanged; new
tests show programs with wrong output now work correctly (§1 example); UAF/leak
checks with ASan (`-fsanitize=address` via the `cc` wrapper).

---

## 8. Open questions

1. **Scope of last-use analysis:** should last use inside loops be treated as
   the whole loop body (simple, safe) or finer? Recommended: simple.
2. **Raw `alloc`:** should the compiler only warn, or stay completely silent?
   Recommended: warn only.

**M68 implemented** (test suite `tests/m68`): speed and safety tightening.
- **Inlined bounds check:** list, slice and string indexing now use a single
  unsigned comparison + branch on the hot path; on failure the same runtime
  checker is called and exits with the same message. Safety is identical; call
  cost is removed (in a 160M-access loop benchmark on the same machine:
  ~1.0 s → ~0.35 s).
- **Null string indexing safety:** `s[i]` now checks `s == null` first;
  previously `s[0]` passed the bounds check on a null string and accessed
  address 0 (segfault). Now it reports `unsafe memory access (null string)`.
  Hosted and freestanding runtimes behave the same.
- **Constant folding:** integer constant expressions (arithmetic, bitwise,
  shifts, division/remainder, comparison, unary minus, narrow-type truncation)
  are evaluated at compile time; division by zero is not folded, the runtime
  error is preserved. Shift overflow and `INT64_MIN / -1` wrapping semantics
  are preserved exactly.

## M69: performance optimizations and memory model

M69 raises speed while preserving the M66/M68 safety rules:

- **Division/remainder by constant divisor:** `x / d` and `x % d` (d a
  positive constant, `1..2^52`) use a floating-point multiplier and a single
  correction step; values with `|x| > 2^52` use `idiv`/`rem`. Results match C
  semantics (truncation toward zero) for every signed 64-bit value; division
  by zero is preserved.
- **Hot range cache:** pointer indexing compares against `rapidc_hot_lo` /
  `rapidc_hot_hi` inline; outside the range (or on error) the full runtime
  check runs. `free`, growth via `realloc`, scope change and a new region
  registration clear the cache, so access to a freed block still reports
  `use after free` (generation tag mismatch).
  Accesses inside a block but outside the cache (e.g. after `&a[1]`) go
  through the full check and are handled correctly.
- **Registry buckets:** address→block buckets use one node per 4 KB page
  (previously 64 bytes); registry memory and setup time drop for large arrays.
  With no live block, a dead record is returned, so double-free and
  use-after-free are still caught; after a `realloc` move, the live record is
  preferred even if the address is reused.
- **List growth:** `push` writes inline when capacity is available. When full,
  blocks grow via `realloc`; the old address is marked dead and freed
  immediately. View sharing between list and slice is no longer produced
  (`var v: int[] = l;` copies the data); the old view path is kept in code
  for backward compatibility.

## M70: shortening generated code

M70 does not change safety rules; it only reduces generated machine code:

- **Assembly peephole:** the QBE backend was removed, so the old amd64 `.s`
  peephole pass is gone too; LLVM `-O2` output is used directly.
- **Pointer checks:** hot-path checks drop to 8 instructions; `free`,
  growth and scope changes also reset `rapidc_hot_nlo`.
- **Constant `%`:** remainder division-fixup (q±1) is no longer generated;
  results are identical, the slow path for `rem` is kept for large values.
- **Runtime:** `runtime.o` and `runtime-musl.o` are built with `-O2`.

## M71/M74: generation-tagged memory reclamation (default model)

Generation-tagged reclamation is now **the language's default memory model**:
it is enabled in every compiled hosted program (`g_reclaim = 1`,
`rapidc_set_reclaim(1)` at `main` start). The `--reclaim` flag is accepted
for backward compatibility and has no effect. In the default model:

- **Immediate reuse:** `free(p)` frees without quarantine. If the same address
  is reallocated, the old registry record is revived; no new record is added,
  so the record/hash set does not grow.
- **Generation tag:** every raw `alloc` result carries a 16-bit generation
  number in its top 16 bits (address in the lower 48 bits).
  `rapidc_ptr_check_addr` and `rapidc_ptr_check_idx` strip the tag, verify the
  live block record and generation match; access uses the untagged address.
- **Error detection:** access through a pointer of an old generation reports
  `use after free`; a second `free` or freeing an old-generation block
  reports `double free`; freeing an interior pointer reports
  `invalid free (interior pointer)`. Out-of-bounds/null accesses report the
  same `unsafe memory access ...` diagnosis as the default mode. A freed and
  reused block is not readable through an old pointer
  (`tests/m71/case_reuse_generation.rapid`); it reports UAF.
- **Memory:** 10M alloc/free loop peak RSS ≈ 13.6 MB. Records are cleaned of
  dead blocks by periodic compaction; the tombstone ring preserves generation
  info during compaction.
- **All blocks:** besides raw `alloc`/`free`, list, string, slice and runtime
  blocks (`rc_alloc`/`rc_release`) join the same pool: they return an untagged
  pointer, call `free()` at release time and run registry/generation checks.
  `realloc`/growth takes a new block and frees the old one immediately; no
  quarantine queue.
- **Two pointer kinds:** a user `alloc(...)` result is a tagged pointer
  carrying the generation in its top 16 bits (`rapidc_alloc_tagged`); internal
  codegen uses (struct shells, lambda environments, closure records) get a raw
  untagged pointer (`rapidc_alloc`). `free` accepts both.
- **FFI boundary:** generation tags are stripped from `T*`/`string` arguments
  going to `extern fn` calls by codegen (`shl 16` + `shr 16`); C always sees
  the raw address.
- **Limits:** the 16-bit generation wraps after 65536 alloc/frees; if the same
  address and generation are reproduced, an old pointer is indistinguishable.
  Freestanding and baremetal targets have no generation tag:
  `rapidc_alloc_tagged` equals `rapidc_alloc`, and `rapidc_ptr_untag` and
  `rapidc_set_reclaim` are no-ops. M71 safety tests (`tests/m71/run_m71.sh`)
  are run separately on both backends.