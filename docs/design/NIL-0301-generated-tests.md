# NIL-0301: Run generated tests with bounded integer inputs

**Status** Implemented December 31, 2026.

## Problem

A hand-written example exercises one set of inputs. Testing a range of
values also requires a way to reproduce a failure and compare the VM
with native execution. Drawing values inside the program could send the
two routes different inputs and would make a failing case harder to replay.

## Decision

Use the existing function annotations in Ny, Matrix and Hivemind. A
module-level `@test` function may declare one `@generate` with one
positional upper bound per parameter. For example, save this as
`addition.ny`.

```ny
@test
@generate(100, 8)
fn undo_addition(left: i64, right: i64) -> void
    assert.equal((left + right) - right, left)
end fn
```

The two domains are 0 through 99 and 0 through 7. Require one to eight
mandatory, by-value `i64` parameters (Matrix `number`). Check the typed
annotation arguments so quoted digits, named arguments and expressions
cannot stand in for positional decimal integers. Bounds must be between
1 and 2147483647 inclusive. Reject repeated `@generate` annotations,
missing or extra bounds, references, defaults and variadic parameters.

Keep the ordinary test rules for a concrete, non-generic function with
a body returning `void`. Methods and native dispatch declarations are
ineligible. Without `@generate`, a test function still takes no arguments.
Reject a generator without `@test`, a generator on a test block, standalone
`property` blocks and `@property`. Production builds prune test functions.

Discovery keeps one stable test ID for the function. The `nil.tests.v1`
entry has kind `property` and an ordered numeric `bounds` array. Ordinary
entries omit that field. Before listing or generating a harness, verify
that each ID is unique and selects one function with the required signature
and matching bounds.

The runner chooses a tuple once and can pass the same values to both
routes or replay them directly. The compiled harness takes the ID followed
by exactly one decimal argument per bound. A shared NIL decoder accepts
one to ten ASCII digits, with no leading zero except for zero itself.
It checks the exclusive bound during conversion and returns that bound
as an invalid sentinel. Invalid selection or input returns status 2
before any user initialization. On success the harness initializes globals,
calls the selected function with the decoded values in declaration order
and returns the existing completion status 77.

## Tradeoffs

Each trial can run in a fresh process with its own globals. Process startup
costs more than looping inside a test. The integer domain keeps conversion
bounded and portable, including in `--no-stdlib` builds. The decoder is
emitted only for modules with generated tests. This needs no new opcode
or runtime interface. Replaying a tuple reproduces the inputs. A test
that reads time or external state must control those dependencies separately.

## Verification

With a matching LLVM-enabled SDK on PATH, run

```sh
nilcompiler --test-list addition.ny
niltest run addition.ny --target all
```

Expect one property with bounds `[100,8]` and matching results on both
routes. In the paired framework checkout, run the regression suite with

```sh
ctest --test-dir .execute/djinn-void/cmake --output-on-failure --no-tests=error -R '^niltest[.]properties$'
```

Check all three frontends, ordinary tests alongside properties, rejected
declarations and replay of a failing tuple. Invoke the harness directly
with the discovered ID and `99 7` and expect status 77. Try `100 7`,
`0 8`, `01 0`, a signed argument and the wrong argument count. Expect
status 2 on both routes and no output from user initializers.
