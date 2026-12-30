# NIL-0287: Preserve embedded zero bytes in hosted text

**Status:** Implemented in the interpreter, hosted LLVM backend and runtime.

## Problem

The interpreter treats text as bytes. Native code used C string operations,
so a valid U+0000 could disappear, a suffix could go unchecked or compilation
could fail. Passing a truncated filename or process argument to the host could
also select a different resource.

## Decision

Preserve the pointer-sized text slot and trailing terminator. Keep a sparse
table of byte counts in each runtime context for values containing zero.
The compiler gives those literals address-significant, immutable storage and
registers their payload lengths when materialized. Owned copies record a
length when needed. Free, collection and context teardown retire the entries.
A borrowed ordinary C string keeps its existing meaning. The runtime never
reads a header before a foreign pointer.

Length, unsigned byte comparison, concatenation, slicing, scalar conversion,
parsing and output use full spans. The same helpers are available to the JIT
and linked applications. Forward counted payloads to the shared host adapters,
including those for files, process capture, game text and random bytes. Keep
existing field validation. Reject NUL in host filenames, executable names,
arguments, window titles and foreign C string parameters before dispatch.

Freestanding objects keep the existing region hooks. They reject embedded
NUL literals and do not import the new hosted helpers.

## Tradeoffs

The common C string case needs no per-value entry, but still scans for the
terminator. Zero-bearing values add lookup and allocation costs. Counts
belong to the exact start address in the active invocation. Native embedders
must keep literal storage immutable and alive for the invocation. Use a byte
pointer with a length for arbitrary foreign payloads. Recompile native objects
and link the matching runtime together, since older generated calls to libc
cannot recover a hidden suffix.

## Verification

Run the framework's `nil.native-symbol-surface`, `nil.unicode-scalar-contract`,
`nil.ordinary-io-native` and `nil.game-display` tests. Check a valid C call and
a rejected embedded NUL on both LLVM routes. Check the static and shared
runtime tests, dynamic values and managed GC, including collection, explicit
free and a new context reusing literal storage. Verify freestanding imports
and refusal before an object is emitted.
