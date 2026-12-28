# NIL-0233: Lower both forms of substring on hosted LLVM

**Status:** Implemented.

## Problem

Djinn's Matrix sources reach a library call to `String__substring`.
The VM accepts a start offset and an optional byte count. Native compilation
stopped during call resolution because it only recognized `String__substr`
with an explicit count.

## Decision

Use the VM's argument range for the native `substring` fallback. The
assembler and both LLVM call validation passes share declaration lookup.
A user-defined function of the same name keeps its own signature. The
existing `substr` spelling still requires the count.

Lower both forms to `nyrt_text_substr`. For a missing count, pass the
largest signed 64-bit count. The runtime clamps it to the remaining bytes
before computing an end offset. Keep the existing text and integer checks.

## Tradeoffs

Offsets count bytes, so slicing can split a UTF-8 sequence. The change
preserves the VM's indexing and the existing native text ABI. It does
not add embedded NUL support to native text. The internal C++ arity
query now returns a range, so rebuild the assembler with the compiler.

## Verification

Run the framework's `ny.routes.stdlib-native-primitives` and
`ny.routes.stdlib-native-primitives-shadow` tests. They cover omitted
counts, empty text, negative and oversized bounds, UTF-8 byte offsets and
a one-argument user definition. Run `ny.native-array-contract` to check
that invalid counts, receivers and bounds fail during assembly.
