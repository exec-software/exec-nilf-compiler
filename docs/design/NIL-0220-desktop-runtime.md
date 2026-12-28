# NIL-0220 — Preserve typed values across desktop runtime calls

- **Status** Proposed for the compiler and VM component.
- **Scope** The Matrix front end, shared Ny code generator, NIL loader and hosted runtime.

## Problem

A large desktop application could compile with library declarations that the
interpreter could not execute. Several failures appeared only when separate
modules were combined. An array loaded from a global lost its element type.
A conditional starting with an empty array or a generic choice constructor
could lose the concrete layout supplied by another arm. The Matrix parser
could consume the outer comma of `Result of Option of number, text` as a
second argument to Option. A calendar conversion returned a managed choice
but was marked as an integer in the foreign call.

## Decision

Keep the normal loader checks in force. Preserve the element type of global
arrays of text, booleans, u8, i32, i64, f32 and f64 in the existing optional
storage operand. Require consistent operands everywhere, prove stores and
check VM handles on both reads and writes. Continue to read legacy one-operand
globals. Native code can discard an unread array after evaluating its
initializer. Reject a native read until there is a storage ABI for it.

Respect standard choice arity when parsing nested Matrix types. Keep local
declarations independent. After checking branch compatibility, use a more
specific sibling type for a generic choice or empty array. Carry the checked
destination into otherwise unresolved conditional arms. Preserve the
declared choice owner, explicit pattern bindings and counted-loop bounds
even when a user binding shares a name. Emit the managed calendar result
schema for both direct calls and generated wrappers. Keep ordinary external
function calling conventions unchanged.

Implement shared operations in the runtime that owns their resources.
This includes rooted file snapshots, staged writes and mutations, supervised
jobs, local and TLS sockets, desktop leases, optional WebView extensions,
bounded text and binary processing, calendar conversion and structured data.
Look up optional provider functions individually. An unavailable extension
reports its own unsupported operation. Linux removal requires the directory
resolution flags and system calls needed to keep the target verified. If
any are missing, refuse the operation before staging anything.

## Large programs

In a large application, a single request may visit the same record type
thousands of times. Scanning and normalizing every declaration on each
array access delayed even the first health response. Reuse the existing
per-validation schema index while walking dynamic types. Keep the traversal
limits, exact matches and duplicate checks. Only memoize complete queries.
Avoid filling the bounded cache with arbitrary instruction operands.

Build a separate lazy lookup table for each VM program and each category
of array schema. Resolve exact spellings before legacy short names. Cache
ambiguous and missing short names separately from exact entries. Every load
resets the indexes and a live program exchange swaps them with the matching
immutable declarations. Indexed lookups still validate each stored value.

## Tradeoffs

The compiler and runtime must ship together for these programs. Older
readers can reject a typed array operand or a new intrinsic. Platform
operations and optional codecs need explicit build coverage. The common
interpreter keeps one checked representation for both languages, at the
cost of more metadata and load-time validation. An SDK can omit optional
dependencies for consumers that do not need them.

## Verification

From a framework checkout with this component and the matching standard
library, configure the Linux desktop options in NIL-0226 and build the
compiler, interpreter, assembler, linker and runtime test targets. Run
`ctest --test-dir build --output-on-failure -R 'ny.global-contract|matrix.expression-joins|nil.calendar-conversion|nil.webview|^io[.]|^process[.]|^net[.]'`.
Run `python3 -B nilstd/tests/desktop/run.py build/bin` as well.
Include `nil.class-contract` to test reloading unique, ambiguous and exact
schema names in the same VM. The tests exercise text and binary NIL, rejected array stores, class and
enum identities, calendar folds and gaps, unsupported operations, file
identity changes and provider lifetimes. Also build with LLVM and optional
desktop services disabled to check the minimal configuration.
