# NIL-0245: Elide redundant integer conversions

- **Status** Implemented December 28, 2026.
- **Scope** The shared NIL instruction emitter for Ny, Matrix and Hivemind.

## Problem

The code generator inserted a scalar conversion when storing or returning
a value, even immediately after an operation that had already produced
the same integer representation. The extra dispatches appeared in the
Stillwater terrain walk and recurred inside its animation loops. Removing
graph temporaries instead would hide values needed by live probes.

## Decision

When emitting an implicit scalar boundary, examine only the preceding
instruction in the current function. Omit the generated `CAST` if that
instruction is typed integer arithmetic, a bitwise operation, a shift,
negation or a cast with exactly one operand matching the target, on the
same debug line. The supported targets are `i32`, `i64`, `u8`, `u16`,
`u32` and `u64`. Both the VM and LLVM produce the specified width at
these operations. A label interrupts adjacency.

Keep explicit casts, unchecked arithmetic without a width, changes of
width or signedness, and conversions after loads, calls and literals.
In particular `PUSH_CONST` produces an integer word even for a small
literal used as `i32`. Retain every graph binding and source stop.

## Tradeoffs

This local rule needs no data flow analysis or wire change. It leaves
some redundant work across statements and intentionally does not infer
representation from a variable declaration. Instruction positions and
counts can change when rebuilding. Graph IDs and byte offsets do not.

## Verification

Run `ny.scalar-boundaries` in the parent framework. Inspect the generated
NIL for all supported widths, signed wraparound, shifts, division,
explicit casts, multiline expressions and real conversions. Compare
text NIL, binary NIL and native outputs. Run the scalar and Hivemind
tests, then compare the same Stillwater inputs, probes and warm animation
ticks on the previous and current SDKs.
