# Darwin native output and desktop ownership · November 2026

## Object identity

For thin little-endian Mach-O 64-bit objects on x86-64 and arm64, the
version 2 execution context lives in `__DATA,__nyctx`. Retention uses
`llvm.used` and no-dead-strip metadata. Universal, 32-bit and byte-swapped
objects were outside the admission profile.

The AArch64 inline-assembly profile covered 14 operations on i64 values,
at most eight inputs and one early-clobber output. Immediate shifts range
from 0 through 63. The interpreter preserves the representation and rejects
execution. The validator recorded 351 checks.

## AppKit

Accessibility requests need a responsive Cocoa event loop. The native
provider replaced GTK on these hosts. A generic window list or `isVisible`
could not establish release. Test the provider’s own views with a live
delegate, then verify their teardown.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-04-macos-parity-plan.md`
