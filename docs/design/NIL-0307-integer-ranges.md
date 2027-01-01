# NIL-0307: Check integer ranges at record construction

**Status** Implemented January 1, 2027.

## Problem

A length known to fit a 4 KiB object should stay valid when passed to
another function. An alias for an integer still accepts any integer.
A function precondition alone makes every caller establish the bound
again. Values read at runtime also need a recoverable failure path.

## Decision

Use `@range(0, 4096, "try_length")` on a module-level, non-generic record
with one `i64` field. Ny annotations, Matrix notes and Hivemind metadata
reach the same checker. Compare signed decimal integers exactly, including
both endpoints. Follow immutable local constants by declaration identity.
Reject a dynamic argument to a literal or positional constructor.

The optional third argument names a function with the record's visibility
and module. Require the standard Option declaration. Pass the candidate
once, reject values outside the interval with None, and return Some of
the initialized record otherwise. Insert a normal checked function before
name resolution. Only the compiler-created literal after both comparisons
can consume the dynamic candidate directly. Rechecking a program rebuilds
the generated declarations. Resolve aliases before positional emission.

Reject uninitialized storage, mutation of the field and implicit
substitution of a different nominal type, including in generic containers.
A mutable binding can still receive another checked value. The default
is enabled. `--no-refinements` rejects the declaration, including imported
interfaces. Diagnostic continuation cannot suppress these checks.

## Tradeoffs

The representation stays an ordinary record. The check applies to
typed source. It adds no runtime metadata or checks to externally
supplied bytecode. Restricting constants to exact literals and immutable
bindings keeps the decision independent of the proof solver. Arithmetic
and data-dependent predicates need an explicit runtime check. The helper
uses the existing standard Option rather than adding a new failure ABI.

## Verification

In a paired framework build, run the following.

```sh
ctest --test-dir .execute/djinn-void/cmake --no-tests=error --output-on-failure -R '^nil[.](refinement-.*|feature-options|class-result|anything-contract)$'
```

Check both signed extrema, adjacent values, helper collisions, aliases,
field writes and changes of compiler policy. The mixed-language programs
must print the same results on the strict VM and LLVM native route.
