# NIL-0230: Share captured process execution between the VM and LLVM

**Status:** Implemented for the hosted runtime.

## Problem

The VM implemented both overloads of `process.run` directly. LLVM rejected
the same standard-library declaration, so the compiler and assembler could
not build a native tool that captured a child process. The VM also gave the
child a second timeout after the output pipes closed. A descendant retaining
a writer could keep the parent waiting after the direct child exited.

## Decision

Use one [capture helper](../../src/process_capture.hpp) for the VM and the
hosted runtime. Pass arguments directly to the platform, keep stdout and
stderr separate, and drain both to EOF even after retaining 16 MiB from
each. Use a single monotonic deadline for polling and waiting. A negative
deadline is an error, and zero permits an indefinite wait. On expiration
stop the POSIX process group or Windows Job and wait for the direct child.
The foreground operation keeps its existing terminal behavior.

Lower the two- and three-argument declarations to `nyrt_process_run_v1`.
Check the argument types, the standard `Result` and the nominal
`process_result` record before emitting a hosted call. The runtime returns
field values separately. The backend resolves field indices by name and
publishes managed values before allocating a record, using the same code
for rooted file snapshots. Register the runtime function with the JIT.

## Tradeoffs

The VM can keep NUL bytes in output. Native text uses C strings, so the
native adapter returns a checked error if either captured prefix contains
NUL. The existing record has no truncation flag. A stream exactly at the
limit may be complete or truncated. Process groups and Jobs cover ordinary
inherited writers. They provide no general isolation guarantee.

## Verification

Build the owning framework with Djinn and LLVM enabled. Run
`nil.process-capture-routes`, `nil.process-capture-abi`,
`nil.rooted-file-snapshot` and `nil.rooted-file-snapshot-contract`.
Repeat the route test with LLVM disabled for the VM. Check both languages,
literal arguments, a nonzero exit, launch errors, NUL output, both pipe
close orders, overflow, a child closing its streams early and a descendant
that retains a writer. A rejected schema must preserve the prior object.
