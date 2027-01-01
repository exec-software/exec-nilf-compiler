# NIL-0296: Fix wall time in a checked test build

**Status** Implemented December 31, 2026.

## Problem

Tests that call the SDK clock indirectly can cross a timestamp boundary
between runs. A fixed input seed cannot reproduce those reads. Changing
the process clock would also disturb the runner's deadlines and other
programs on the host.

## Decision

Accept `--test-clock-ms N` once with either `--test` or `--test-list`.
N is a Unix timestamp in milliseconds written as unsigned decimal digits
from 0 through 9223372036854775807. Only zero itself can start with zero.
Discovery checks the same module as compilation and keeps test IDs stable.
Without the option the compiler leaves clock reads alone.

After normal type checking and NIL generation, replace each operand-free
`TIME_NOW` and each exact zero-argument i64 call to `intrinsic time.now`
or `std_time now` with a single i64 `PUSH_CONST`. This covers direct reads,
Matrix's synthesized clock and SDK code compiled into the same module.
Keep source locations and strip the matching dispatch annotation on clock
wrappers so LLVM uses their new body. Check the declared result as well as
the call operands because interop can widen smaller scalar results to i64.
Reject mismatches in both discovery and compilation.

## Tradeoffs

The fixed value travels with the test artifact across VM and native routes.
Changing it requires rebuilding. Time never advances for those reads, even
during sleep. Use a monotonic clock for elapsed time. Process deadlines,
sleep, monotonic time, foreign libraries and independently built code
retain their own clocks. This adds no environment switch, runtime dispatch,
permission, production flag or NIL format change.

## Verification

With an LLVM-enabled SDK on PATH and `NIL_SDK` set to its root, save the
following as `clock.ny`.

```ny
import nil.std.datetime.std_time

test "sdk clock"
    println(nil::std::datetime::now())
end test
```

```sh
nilcompiler -I "$NIL_SDK" --test-list --test-clock-ms 0 clock.ny
nilcompiler -I "$NIL_SDK" --test --test-clock-ms 0 --no-bundle -o clock.nil clock.ny
nilcompiler -I "$NIL_SDK" --test --test-clock-ms 0 --native -o clock-native clock.ny
```

Append the discovered ID to `nilinterpreter --no-ai clock.nil --` and
`./clock-native`.
Both should print zero and return the test completion status 77. Repeat
with the maximum value. Confirm that a production build, duplicate flag,
sign, leading zero or overflow is rejected. In the test NIL, check that
monotonic reads and sleep remain intact. Repeat discovery with a clock
wrapper declared as returning i32 and expect a signature diagnostic.
