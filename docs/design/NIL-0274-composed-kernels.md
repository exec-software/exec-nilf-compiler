# NIL-0274 — Compose integer kernels in one graph

**Status** Implemented December 29, 2026.

## Problem

Stillwater interpolates three channels with one calculation. The
[first kernel builder](NIL-0271-kernel-builders.md) required the whole
calculation in one body. Copying the math into a larger body duplicated
work for the author. Exporting a separate graph call for every helper
would also require publishing those helpers in every consumer.

## Decision

Expand direct positional calls between uniquely declared kernel functions
in the same module. Ordinary scalar calls keep their normal semantics.
Build a module index before consuming the annotations. A later declaration
can supply a helper. A local binding, an ordinary overload, a method or an
import cannot silently select a different target.

```ny
import nil.std.hive

@kernel(build_adjust)
fn adjust(x: i32, k: i32) -> i32
    return x * k + k
end fn

@kernel(build_cost)
fn cost(x: i32) -> i32
    return adjust(x, 2)
end fn
```

```matrix
read nil.std.hive

note kernel with build-adjust
adjust receives x as override integer, k as override integer returns override integer begin paragraph
    give x times k plus k
end paragraph

note kernel with build-cost
cost receives x as override integer returns override integer begin paragraph
    give adjust with x, 2
end paragraph
```

```python
from hive import annotation, fn, link, module, unit

@fn(annotations=[annotation("kernel", "build_adjust")])
def adjust(x, k):
    return x * k + k

@fn(annotations=[annotation("kernel", "build_cost")])
def cost(x):
    return adjust(x, 2)

source = unit(module("author"), link("nil.std.hive"), adjust, cost)
```

Evaluate each argument once, left to right, in the caller. Bind those
handles in a fresh scope and emit the helper into the same graph.
Reusing `k` reuses its node. Each call has independent local names,
including the synthetic names used by the Hivemind binary reader.
The resulting graph has no call, dependency or helper return record.
The caller can keep a snapshot, recover the graph with `hive_graph_of`
and extend the result before taking a second snapshot.

## Tradeoffs

Expansion can increase the graph size. Bound each root independently
to 32 simultaneously active bodies, 4,096 calls, 65,536 visited expressions
and the existing 4,096 emitted instructions. The call and expression
budgets also cover identity functions and chains of aliases. Reject
recursion. Passing a completed result back to the same helper is valid.

The argument and result expressions must already have the declared
integer width. Losing a conversion at an inlined boundary could change
overflow behavior. Propagate the strict-selection guard through every
helper binding so that an unselected arm cannot start dividing by zero.
Named or generic calls, ordinary unannotated helpers and cross-module
expansion are outside this pass. All ordinary language calls remain
available outside generated kernels.

## Verification

Run `ctest --test-dir .execute/djinn-void/cmake -R '^nil.kernels$' --output-on-failure`
in the matched Framework checkout. [The fixtures](../../tests/kernels.py)
compare individual node IDs, exact output bytes and replay results for Ny,
Matrix and both Hivemind representations on text NIL, binary NIL and LLVM
when enabled. They also cover narrow argument and result expressions,
guarded helper locals, cycles, overloads, shadowing and each expansion
budget with both settings of the ordinary type checker.
