# NIL-0271 — Derive an editable graph from a scalar function

**Status** Implemented December 29, 2026.

## Problem

A scalar reference and a hand-built Hivemind graph can disagree about a
constant, operand order, or when a conditional evaluates an expression.
The trail in Stillwater needed both versions of the same formula. Reading
the signature supplied its input names but left the calculation duplicated.

## Decision

Use a named annotation on a free function with a full import of
`nil.std.hive`. Keep the scalar function. Generate a second, ordinary NIL
function in the same module with the same visibility. It takes a module
name as text and returns a fresh `HiveValue` each time. An author can
then edit the graph and choose how to publish it.

```ny
import nil.std.hive

@kernel(build_cost)
fn cost(x: i32) -> i32
    let k = 2
    return x * k + k
end fn
```

```matrix
read nil.std.hive

note kernel with build-cost
cost receives x as override integer returns override integer begin paragraph
    value k is 2
    give x times k plus k
end paragraph
```

```python
from hive import annotation, current, fn, link, module, unit

@fn(annotations=[annotation("kernel", "build_cost")])
def cost(x):
    k = current()(2)
    return x * k + k

source = unit(module("author"), link("nil.std.hive"), cost)
```

Hivemind trees use `hvb.decorate(decl, hvb.annotation("kernel", "build_cost"))`.
All four forms pass through the same AST lowering before type checking.
The resulting builder calls qualified library functions. It never parses
generated text or runs the user's function at compile time. A builder
name cannot replace a declaration or become the program entry point.

Bind inputs once in declaration order. Bind each computed node once, so
reusing a local reuses its handle. Separate occurrences of an equal
constant remain independently editable. Direct negative decimal literals
use one signed record. The computed operand of reflected arithmetic is
materialized before a leading literal, matching the host builder. Editing
a literal preserves IDs. Rebuilding after a structural change can renumber
nodes, including graphs whose input numbering had gaps.

## Tradeoffs

Accept up to 128 immutable parameters of the declared signed i32 or i64
result width, up to 4096 instructions, immutable locals, arithmetic,
integer comparisons, strict selection and one final integer return.
A conditional needs equal-width integer alternatives. Both alternatives
execute in the graph. Reject division and remainder inside either arm
because a scalar branch can skip a fault. An already computed quotient
can be reused in an arm. Reject local width conversions, captures, calls,
effects, generics, contracts, foreign implementations and decorator hooks.
Signature accessors remain independent. These checks also run with
`--no-typecheck`.

The writer owns serialization. A caller chooses `hive_bytes` for a public
function, `hive_inline` for a private declaration or `hive_module` for
multiple exports. Keeping that choice at the call site allows previews
and edits without file writes. Programs that need richer control flow
can still use the full Hivemind frontend.

## Verification

From a matched Framework checkout, build with Djinn and run
`ctest --test-dir .execute/djinn-void/cmake -R '^nil.kernels$' --output-on-failure`.
[The test](../../tests/kernels.py) compares the scalar results, node IDs,
exact graph v1 bytes and replay results across textual NIL, binary NIL and
LLVM when enabled. It also checks a selectively imported public i64
builder, private access and diagnostics in both checking modes.
