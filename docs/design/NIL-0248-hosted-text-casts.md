# NIL-0248: Share explicit scalar text conversions across hosted runtimes

**Status:** Implemented for Ny and Matrix.

## Problem

A program could parse a numeric field or serialize a floating value in the
interpreter, then fail native assembly on the same source. Reusing interpolation
for every conversion changes the values written by applications. For example,
an explicit cast of true produces `1` and a cast of 2.5 produces `2.500000`.

## Decision

Use the existing full-span decimal parser to obtain a signed 64-bit word.
Apply the same width conversions used by numeric casts, including unsigned
masking. Parse floating text with the VM's classic-locale finite binary64
parser and apply the existing binary32 rounding rule for `f32`. Share a
locale-independent fixed six-place formatter between the VM and hosted
runtime. Keep shortest round-trip interpolation separate.

Lower a checked Boolean-to-text conversion to `TO_STRING i64`. For numeric
parsing and floating output, lower `CAST` only when the scalar metadata and
physical representation agree. Register the three hosted helpers for JIT
as well as linked programs. Preserve nominal types, pointer checks and
the existing freestanding boundary. No NIL encoding changes are required.

## Tradeoffs

Regenerate older Boolean casts from source to retain the checked type.
Applications that use the new helpers need a matching runtime. The decimal
input range remains signed even when the target is unsigned. A finite
binary64 number can become infinity when narrowed. Invalid input terminates
an explicit cast, so use checked conversions when handling recoverable errors.

## Verification

Run the framework's `ny.cast-contract`, `native.runtime-abi`,
`native.shared-runtime-abi` and both `native.dynamic-values-*` tests with
LLVM enabled. Compare signed zero, both signed limits, rounded binary32
values and the largest negative binary64 value. Check rejection of partial
numbers and incompatible handles. Run the formatted text contracts separately
to confirm that interpolation retains its original spelling.
