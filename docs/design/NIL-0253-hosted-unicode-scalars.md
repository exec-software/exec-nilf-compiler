# NIL-0253: Lower single Unicode scalar conversions in hosted programs

**Status:** Implemented for Ny and Matrix.

## Problem

A page parser decoding a numeric character reference could print 🚀 in the
interpreter. The assembler rejected the reachable `convert.i32_to_char`
intrinsic. A byte cast would lose characters outside ASCII.

## Decision

Share the interpreter's shortest-form UTF-8 scalar encoder and decoder with
the hosted runtime. Require exactly one scalar. Reject surrogate values,
out-of-range integers, malformed encodings, empty input and trailing bytes.
Keep the public signatures `(i32) -> text` and `(text) -> i32` and validate
the NIL declaration and LLVM representation before emitting a call.

Use a 32-bit integer at the C boundary and a word in NIL. Own the encoded
string in the runtime. Inspect at most five bytes when decoding native text.
Expose both helpers to JIT and linked applications. Freestanding programs
still reject these hosted operations.

## Tradeoffs

This preserves scalar validation without bringing in a Unicode database.
A grapheme can contain several scalars. The VM can round-trip U+0000.
Native text is NUL-terminated, so encoding U+0000 produces an explicit
runtime error. Represent arbitrary octets in byte arrays. Applications
using either conversion need the matching hosted runtime.

## Verification

Build the framework with LLVM and run `ctest -R 'unicode-scalar|native[.](runtime-abi|shared-runtime-abi|dynamic-values)'`.
The route tests exercise the public wrappers in both languages and check
invalid signatures and freestanding declarations. Static and shared C ABI
tests also cover malformed UTF-8 that cannot occur in a source literal.
