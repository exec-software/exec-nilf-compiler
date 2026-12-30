# NIL-0267 — Typed arithmetic on records

- **Status** Implemented December 29, 2026.
- **Scope** Ny, Matrix and Hivemind source, shared type checking and lowering.

## Problem

A graph author wants to write `(x + y) * (x - y)` where each operand names a
node in an existing graph. Performing arithmetic on the record handles would
lose the graph, the operation and its provenance. Calling a builder by name
at every level makes the formula harder to author and review.

## Decision

The module declaring a record may attach one arithmetic symbol to an
ordinary two-argument function. These declarations implement the same
operation on a record containing one integer field.

```ny
@operator("+")
fn combine(a: Point, b: Point) -> Point
    return Point { n: a.n + b.n }
end fn
```

```matrix
note operator with "+"
combine receives a as Point, b as Point returns Point begin paragraph
    give build Point with n being (a.n plus b.n)
end paragraph
```

```python
from hive import annotation, fn, struct

@fn(annotations=[annotation("operator", "+")])
def combine(a: "Point", b: "Point") -> "Point":
    return struct("Point", n=a.field("n") + b.field("n"))
```

Use `a + b` in Ny or Hivemind and `a plus b` in Matrix. The original
function remains callable by name. The available symbols are `+`, `-`,
`*`, `/` and `%`. Remainder syntax maps to the same operator as `%`.
The left operand must be a concrete, non-generic record owned by the
function's module. The right operand and the explicit result may each
be a concrete record or a numeric scalar. Both parameters must be
required, typed and passed by value.

Index declarations after normalizing signatures and before checking
bodies. Match the operator and both canonical operand types exactly.
An import of the defining module makes its visible operators available.
A selective import must expose the function, either directly or through
a public re-export. Duplicate definitions and missing or hidden operations
are errors, including with `--no-typecheck`.

Check the operands once, in source order, then pass those types through
the ordinary direct-call checker. Replace the expression with that checked
call before assignment, ownership, effects, proofs and code generation.
Keep the source location and any conversions established by a containing
expression. The original Hivemind source and graph node IDs stay intact.

## Tradeoffs

There is no runtime overload search, new opcode or backend-specific
implementation. Existing primitive arithmetic and pointer rules keep
their meanings. The operator notation has ordinary function costs and
effects. There is no implicit widening, reversal of operands, inferred
generic operator or extension from another module. Explicit conversions
and named functions cover those cases.

## Verification

Run `nil.record-operators` in the Djinn build. It checks text and binary
NIL, plus native output when LLVM is enabled. The cases cover operand
order, nested calls, numeric results boxed into `anything`, each frontend
declaring an operator, public and selective imports, and a real
`nil.std.hive` graph whose third operation produces node 5. Negative
cases cover malformed metadata, duplicate or hidden functions,
primitive overrides, argument shape and effect checks.

## Optional native route

An empty generator expression left an empty argument in the LLVM-off
CTest command. The test driver rejected it before checking either VM
route. Select the optional `--native` flag at configure time, since
LLVM support is fixed for the build tree. This adds a small CMake
branch and keeps the driver strict. Run `nil.record-operators` with
`NIL_ENABLE_LLVM` both off and on and check that only the latter
command includes `--native`.
