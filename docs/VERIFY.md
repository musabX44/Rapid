# Rapid `verify` library — tutorial

`std/verify.rapid` is an **optional** contract and mathematical verification
library for critical systems. On a failed condition it prints a message and
the program ends with `exit(1)`.

## 1. Setup

```rapid
use "std/verify.rapid";
```

Calls use the `verify::` prefix:

```rapid
verify::Assert(x > 0, "x must be positive");
verify::Requires(n >= 0, "n cannot be negative");
```

Submodules are reached with PascalCase: `verify::Float::ApproxEqual(...)`,
`verify::Int::Gcd(...)`, `verify::Verify::SortedAscending(...)`.

## 2. Disabling checks

```rapid
verify::Enabled = false;   // skip all checks
```

When `Enabled` is `false`, `Assert`/`Requires`/`Ensures`/`Invariant`/`NotNull`/
`RangeInt`/`NonNegative`/`Positive` do nothing. `Check` returns `true`
(no warning). Used for performance tests or release builds.

## 3. Basic checks

| Function | Meaning |
|---|---|
| `Assert(cond, msg)` | General condition. On failure: `VERIFY FAILED (assert)`. |
| `Requires(cond, msg)` | Precondition (on entry). |
| `Ensures(cond, msg)` | Postcondition (on exit). |
| `Invariant(cond, msg)` | Invariant (loop/internal state). |
| `Check(cond, msg): bool` | Prints a warning, does not exit; returns `cond`. |
| `NotNull(p: int*, msg)` | Error if the pointer is `null`. |
| `RangeInt(value, lo, hi, msg)` | Error if `value < lo` or `value > hi`. |
| `NonNegative(value, msg)` | Error if `value < 0`. |
| `Positive(value, msg)` | Error if `value <= 0`. |

## 4. Contract pattern

```rapid
fn divide(a: int, b: int): int {
    verify::Requires(b != 0, "divisor is zero");
    var r: int = a / b;
    verify::Ensures(r * b == a || (a % b) != 0, "division inconsistent");
    return r;
}
```

Invariants in loops:

```rapid
var i: int = 0;
while (i < n) {
    verify::Invariant(i >= 0 && i <= n, "i out of range");
    // ...
    i++;
}
```

## 5. Panic

```rapid
verify::Panic("unexpected state");
```

Always prints the message and ends with `exit(1)`. Not affected by the
`Enabled` flag.

## 6. Mathematical helpers

**Float (`double`):**

| Function | Meaning |
|---|---|
| `Float::ApproxEqual(a, b, eps): bool` | `\|a-b\| <= eps` |
| `Float::IsFinite(x): bool` | not NaN and not Inf |
| `Float::IsNaN(x): bool` | is NaN |
| `Float::IsInf(x): bool` | is Inf |

**Int:**

| Function | Meaning |
|---|---|
| `Int::InRange(v, lo, hi): bool` | `lo <= v <= hi` |
| `Int::NonNegative(v): bool` | `v >= 0` |
| `Int::Positive(v): bool` | `v > 0` |
| `Int::Even(v): bool` | even? |
| `Int::Odd(v): bool` | odd? |
| `Int::Abs(v): int` | absolute value |
| `Int::Gcd(a, b): int` | greatest common divisor |
| `Int::IsPrime(n): bool` | prime? |
| `Int::Triangular(n): int` | `0+1+...+n` |

Example:

```rapid
io::out(verify::Int::Gcd(12, 18));        // 6
io::out(verify::Int::IsPrime(17));         // true
io::out(verify::Float::ApproxEqual(0.1+0.2, 0.3, 0.000001));  // true
```

## 7. Verification templates

Ready-made checks for arrays (`int*`):

| Function | Meaning |
|---|---|
| `Verify::SortedAscending(arr, n): bool` | sorted ascending? |
| `Verify::AllNonNegative(arr, n): bool` | all elements >= 0? |
| `Verify::Sum(arr, n): int` | sum of elements |

Example:

```rapid
var a: int[] = [1, 2, 3, 4];
verify::Assert(verify::Verify::SortedAscending(&a[0], len(a)),
               "array not sorted");
io::out(verify::Verify::Sum(&a[0], len(a)));   // 10
```

## 8. Full example

```rapid
use "std/verify.rapid";

fn factorial(n: int): int {
    verify::Requires(n >= 0, "n cannot be negative");
    if (n <= 1) {
        verify::Ensures(true, "base case");
        return 1;
    }
    var r: int = n * factorial(n - 1);
    verify::Ensures(r > 0, "result positive");
    return r;
}

fn main() {
    verify::Assert(factorial(5) == 120, "5! == 120");
    verify::Assert(verify::Int::IsPrime(13), "13 is prime");
    io::out("all checks passed");
    return;
}
```

With `verify::Enabled = false;` the program runs faster; contract violations
pass silently.

## 9. Notes

- `NotNull` takes only `int*`; for other pointer types use `Assert(p != null, msg)`.
- A failed condition ends via `rapidc_exit(1)`; it cannot be caught by `try`/`catch`.
- The library is written with `module verify;`, so it is mangled:
  `verify::Assert` → `verify__Assert`. Submodule functions are mangled with a
  double underscore, e.g. `Float__ApproxEqual`.