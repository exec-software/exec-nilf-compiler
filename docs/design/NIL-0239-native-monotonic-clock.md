# NIL-0239 — A monotonic clock for hosted native programs

- **Status** Proposed for the compiler component.
- **Scope** Ny and Matrix on the hosted VM, LLVM JIT and native object routes.

## Context

Fission needs elapsed time for input freshness. A Ny probe using
`nil.std.datetime.monotonic_milliseconds()` ran in the VM, but
`nilassembler` refused the emitted `std_time` call. Using the Unix
clock for elapsed durations would make deadlines sensitive to wall
clock changes.

## Decision

Keep the existing standard library declaration and bytecode. Recognize
only `INTEROP_CALL std_time monotonic_milliseconds 0 i64` in native
lowering. Bind the zero-argument operation to the additive hosted
runtime symbol `nyrt_time_monotonic_ms_v1` for both JIT and linked
objects. All other interop calls retain their existing checks.

Share the VM's millisecond conversion of `std::chrono::steady_clock`
with that runtime symbol. Consecutive readings can be equal. Compare
readings in the same process. The epoch is unspecified and the value
cannot be used as a calendar timestamp.

## Tradeoffs

New objects calling the clock need the matching runtime at link time.
Existing objects keep their ABI. No new opcode, syntax or foreign library
loader is needed. Suspend behavior depends on the host's steady clock.
Freestanding profiles remain outside this decision.

## Verification

Build the compiler with LLVM and testing enabled. Run the
[clock regression](../../tests/native_monotonic_clock.py) with
`ctest --test-dir build -R nil.native-monotonic-clock --output-on-failure`.
Exercise both languages and verify elapsed time across a short sleep.
Check rejection of the wrong library, operation, argument list and return
type. Separately assemble the same Ny and Matrix output with
`nilassembler`, link it with `nillinker` and run both programs against
the matching hosted runtime.
