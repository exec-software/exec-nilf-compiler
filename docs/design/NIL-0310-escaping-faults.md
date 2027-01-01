# NIL-0310: Report escaping typed faults from checked NIL

**Status** Implemented January 1, 2027.

## Problem

Searching for `raise` misses faults from other functions and counts locally
handled faults. Guard evaluation, rethrows and cleanup can change the type
that a caller observes. A missing call target can make an empty answer
misleading.

## Decision

Expose a read-only `nilcompiler --faults` query over the checked production
module. Use the loader's validated region and saved-slot boundaries. Follow
the real exception edges and split the saved type at each handler match.
Only adjacent literal booleans prune ordinary branches. A handler or cleanup
may raise a replacement through a different region.

Propagate possible normal returns, nominal payload names and unresolved
effects to direct callers until recursive groups stabilize. The globals
initializer is a real call from the entry point. Every function has its
own result, including functions unreachable from the entry. A worker is
isolated by its concurrency contract. A fatal trap is outside this model.

Emit one witness site per escaping type and one per category of unresolved
operation. Keep incompleteness visible through calls even when a catch-all
can handle the unknown payload. Declared functions win over builtin names.
Do not execute user code or emit an artifact.

## Tradeoffs

This optional query leaves ordinary compilation and optimization untouched.
It may overestimate faults along data-dependent branches. It cannot promise
a handler will run. It reports lowered names and concrete instantiations.
A report is limited to 65536 functions, 4194304 work units, 262144 frame
and slot entries per traversal, and 16 MiB of JSON. Exceeding a budget fails
the query before output. Consumers must check the exit code and each
function's completeness before using an empty answer.

## Verification

From a paired checkout with tests enabled, run the following.

```sh
ctest --test-dir .execute/djinn-void/cmake -R '^nil[.]fault-report' --no-tests=error --output-on-failure
```

Compare reports with strict VM and native execution. Cover recursive calls,
initializer failure, distinct generic instances, replaced exits, rethrows,
guard failure, indirect calls and rejected artifact options.
