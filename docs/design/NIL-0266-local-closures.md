# NIL-0266 — Local closures with explicit snapshots

- **Status** Implemented in the compiler component, December 29, 2026.
- **Scope** Ny, Matrix and Hivemind local bindings, analysis, the VM and native code.

## Problem

A small transform often needs a parameter of the enclosing function. Repeating
that parameter at every call makes the calling code responsible for choosing
the right binding and the right moment to read it. An ordinary anonymous
function cannot borrow an enclosing frame. A function pointer alone also
has nowhere to keep a captured value.

## Decision

Use an explicit capture list followed by a typed anonymous function. Bind
the result to an inferred, immutable local. The following forms compute 42
even after the enclosing code changes the value of `bias`.

```ny
let mut bias: i64 = 40
let add = close_over(bias, fn(x: i64) -> i64
    return x + bias
end fn)
bias = 90
println(add(2))
```

```matrix
variable bias as number is 40
value add is close-over with bias, (anonymous receives x as number returns number begin paragraph
    give x plus bias
end paragraph)
set bias to 90
say add with x being 2
```

The Hivemind authoring kit uses the existing call and lambda records. These
statements belong in the body of a function.

```python
bias, x = refs("bias", "x")
statements = (
    let("bias", 40, "i64", mut=True),
    let("add", close_over(["bias"], [("x", "i64")], "i64", ret(x + bias))),
    set_(bias, 90),
    log(call("add", 2)),
)
```

Resolve names by lexical scope in the common AST before type checking.
Read each listed binding once at the declaration, preserving its source
location. Lift the body to a private function in the same module with
immutable leading parameters for the snapshots. Expand direct calls with
the saved values, retaining argument labels for named calls. A shadowing
declaration affects only its own scope. A local omitted from the capture
list is an error even when a global has the same name.

## Tradeoffs

Each invocation passes one additional argument per capture. Checking and
execution use existing direct calls, including the ordinary definite
assignment, mutability and return checks. No environment allocation,
new opcode, persistent VM object or changed native calling convention is
required.

This form supports scalar and text value parameters, explicitly typed locals
and locals initialized by simple literals. Annotate a computed local before
capturing it. Capture names must be distinct from each other and from the
lambda parameters. The lambda takes typed value parameters without defaults.
References, aggregates and owned handles cannot be captured. The local
callable cannot be assigned, returned or passed elsewhere. An escaping
closure would need a separate lifetime and ownership decision. Existing
plain anonymous functions retain their original semantics.

## Verification

Build the framework with Djinn and run the compiler's
`tests/local_closures.py` with `--compiler`, `--interpreter`, `--hive-root`
pointing at the Hivemind source directory and `--llvm ON` on a native build.
The test checks text and binary NIL under strict VM bounds, native execution,
editor analysis, nested calls, lexical shadowing, named arguments and
rejections with and without `--no-typecheck`.
