# NIL-0303: Check selected service implementations and report their call paths

**Status** Implemented January 1, 2027.

## Problem

A test can reach a service through several helpers or global initialization.
Fixing wall time alone cannot reproduce a failure that depends on another
function. A late change to a checked function can also invalidate a proof or
an effect limit the caller relied on.

## Decision

Mark a free function with `@service("shop.price")` and optionally supply
one private `@test_provider("shop.price")` in the same file and module.
Ny, Matrix and Hivemind use the same declaration checks. Each ID is unique
per role in the source graph. The compiler accepts one text argument of
1 to 63 ASCII bytes. Each dot-separated segment matches
`[a-z][a-z0-9_]*`. Keep `time.now` for the [wall clock](NIL-0302-test-clock.md).

Accept distinct function names and require matching parameter names,
types and return type. Use non-generic source functions, mandatory
by-value scalar or text parameters and a scalar, text or void result.
The service owns contracts, effect limits and attached tests. Give
the provider its own body without separate obligations or attached tests.

Allow up to eight distinct `--test-provider NAME` selections with `--test`
or `--test-list`. Bind the selected body to the original declaration
before checking the program. This preserves the original callable name,
parameter bindings, contracts, effect ceiling and test IDs. Remove the
provider declaration from callable scope, including in editor analysis.
The inactive implementation still needs valid syntax and a matching
signature. Run both configurations to check both bodies.

With `--services`, walk checked NIL from `main` or from each test in
`--test-list`. Include global initialization, direct calls and parallel
workers. Report one shortest path in emitted function names for each
reachable service and wall-clock read. Capture paths before replacing
clock reads with literals. Use `default` for the real implementation,
the source implementation name for a replacement, and `fixed` for a
frozen clock. Discovery generates neither an executable nor side effects
from user code.

## Tradeoffs

One selection applies across the build. Calling the service from its
replacement recurses. Put shared behavior in another function. Production
executables omit provider code, while source-bearing libraries retain
original source. This requires no new VM instruction or runtime permission.

The report is static and may include untaken branches. Ordinary intrinsics
other than the wall clock are outside the named service inventory. Unknown
calls, dynamic dispatch, opaque foreign code, inline assembly and traversal
limits leave an explicit reason and set `complete` to false. Index at most
65,536 functions and visit at most 1,048,576 annotations and instructions
per root. Limit reported paths to 128 steps, names to 1,024 bytes and
entries to 64 KiB per root, plus a limit notice. Never infer purity or
grant authority from these reports.

## Verification

Save the following as `price.ny` and run the commands below.

```ny
@service("shop.price")
fn price(x: i64) -> i64
    return x + 10
end fn

@test_provider("shop.price")
fn fake_price(x: i64) -> i64
    return x + 1
end fn

@test
fn quote() -> void
    println(price(42))
end fn

fn main() -> i32
    println(price(42))
    return 0
end fn
```

```sh
nilcompiler --services price.ny
nilcompiler --test-list --services --test-provider shop.price price.ny
niltest run price.ny --target all --provider shop.price --services
```

The program path starts at `main` with the default provider. The test
path starts at `quote`, selects `fake_price` and prints 43 per route.
The framework tests `niltest.services` and `nil.proof-contract` also check
wrong signatures, incomplete paths, isolation and rejected substitutions.
