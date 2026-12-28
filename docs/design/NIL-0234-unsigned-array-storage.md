# NIL-0234: Preserve unsigned 64-bit array elements on hosted routes

**Status:** Implemented.

## Problem

The native compiler rejected the field `items: array<u64>` in the standard
`vec<u64>` used by Djinn. Treating this as an alias of `array<i64>` would
let a signed array pass an unsigned handle check. Matrix also lost the
declared element type when constructing an array from integer literals.

## Decision

Give unsigned words a new storage kind, `NYRT_ARRAY_U64 = 15`. Retain the
existing kind numbers, use eight bytes per element and compare the exact
element type when validating nested handles. Store and load all 64 bits
through the existing array word ABI.

Share the set of supported scalar array elements between the source
emitter and the NIL loader. Preserve unsigned element annotations in
Matrix literals. The VM accepts every 64-bit word in an unsigned array,
including values with the high bit set.

## Tradeoffs

Native objects using this kind require the matching runtime. The change
adds no raw pointer, owned buffer or parallel worker operations. The VM's
integer representation is still a word. Signedness comes from typed NIL.

## Verification

Run the parent framework's unsigned array fixtures in Ny and Matrix.
Check the high bit and maximum value after growth, nested access and
vector operations. Run the native ABI tests for signed handle rejection
and verify mixed nested types fail in the standalone assembler.
