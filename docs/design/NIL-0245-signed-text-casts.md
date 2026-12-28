# NIL-0245: Lower signed integer casts to typed decimal formatting

**Status:** Implemented for Ny and Matrix.

## Problem

A directory listing could print a signed file size but failed native assembly
when it built a label with `entry.size as text` or `entry.size becomes text`.
The compiler emitted `CAST text`. The VM formats a signed word on that
instruction, while the native backend requires a compatible text handle.

## Decision

Normalize the checked source and target spellings in the shared cast
lowering. When an `i32` or `i64` becomes text, emit `TO_STRING` with the
source width. This follows the unsigned formatting path in NIL-0049.
Keep ordinary native `CAST` checks for handles and leave the NIL instruction
set and runtime ABI unchanged.

## Tradeoffs

Source needs recompilation for older NIL that contains `CAST text`.
The new instruction preserves the decimal spelling at both signed limits.
Boolean and floating-point casts keep their legacy VM formatting. Routing
them through typed interpolation would change `1` to `true` and `2.500000`
to `2.5`, contrary to the distinction recorded in NIL-0014.

## Verification

Run the framework's `ny.cast-contract` with LLVM enabled. Inspect loose NIL
for a Ny `i32` and a Matrix `number` converted to text. Expect
`TO_STRING i32` and `TO_STRING i64`, respectively. Compare the resulting
labels across the VM, bundles, native executables and JIT. Check that
incompatible handle conversions still fail.
