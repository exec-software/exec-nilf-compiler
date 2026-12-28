# NIL-0231: Inherit terminal streams for foreground child processes

**Status:** Implemented in the VM and hosted LLVM runtime.

## Problem

The interpreter could launch an interactive program, while LLVM rejected the
same standard function. Djinn relies on a direct parent, inherited streams
and an exit code. A captured child would run in a different process group
and its output would only be available after it finished.

## Decision

Share argument validation, platform argument encoding and the foreground
wait between the VM and native runtime. Flush buffered output first. Launch
the program directly and wait for its status. Keep POSIX children in the
foreground process group and retry interrupted waits. On Windows, share
an attached console or explicitly pass the redirected standard handles.

Lower only the hosted declaration
`process.run_foreground(text, array<text>) -> Result<i64,text>`.
Register `nyrt_process_run_foreground_v1` for JIT and linked executables.
Preserve the standard nominal result and keep the captured record checks
specific to the two existing capture variants.

## Tradeoffs

The child can interact with the user's terminal. There is no output cap
or timeout for this call. A caller that needs a deadline must use `run`.
A nonzero child status is a successful launch. Failure to start or wait
returns a checked error. POSIX signal termination maps to 128 plus the
signal number.

## Verification

Run the matching framework's `nil.process-foreground-routes`,
`nil.process-capture-routes` and `nil.process-capture-abi` tests. Check
the redirected input and output order, literal arguments, nonzero exit,
missing programs and private POSIX terminal. Also check the interpreter
and bundled applications in a build with LLVM disabled.
