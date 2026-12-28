# NIL-0236: Preserve workspace identity and terminal ownership on native routes

**Status:** Implemented for hosted applications.

## Problem

The interpreter could inspect a directory and check its identity again
during a bounded file read. Djinn also queried the terminal and read input
without a newline. Native lowering stopped at these calls. Replacing a
verified read with a plain pathname read would lose a guarantee the caller
depends on. Raw mode also belongs to one active invocation, even when a
worker starts and ends its own runtime context.

## Decision

Use the same workspace operations as the VM. Expose inspection and verified
snapshot reads as separate C entry points and register both for JIT. The
verified entry point always uses the supplied identity. The existing plain
snapshot entry point retains its ABI. All snapshots share the same byte,
timestamp and digest construction. Validate argument types, nominal Result
variants and named record fields before emitting native code. Copy each
field into the standard record by name.

Use the existing ordinary I/O result ABI for the seven terminal operations.
Flush output before entering or leaving raw mode and before waiting for
input. Capture the current attributes at each acquisition. Only the owning
invocation may read or release raw input. Invocation teardown restores the
attributes, with a process exit hook as a fallback. Interrupted poll calls
share one deadline.

## Tradeoffs

Verified directory operations currently require Linux. POSIX hosts share
the terminal implementation. Windows reports zero for the two detection
calls and returns a checked error for measurements and raw input. Native
text cannot carry embedded NUL, so the native read reports a checked error
for that chunk. Terminal restoration cannot run after forced process
termination. Rebuild native applications with the matching runtime.

## Verification

In the parent framework, run `io.verified-rooted-snapshot-routes`,
`nil.rooted-file-snapshot-contract`, `nil.terminal-routes`,
`nil.terminal-ownership`, `nil.hosted-io-abi` and `nil.process-capture-abi`.
Check stale directory identity, exact snapshot bytes and limits, redirected
streams, worker teardown, repeated acquisition, normal exit and fault
restoration. Compile Djinn's Matrix entry point with `--native` and run
the managed CMake driver against a temporary project.
