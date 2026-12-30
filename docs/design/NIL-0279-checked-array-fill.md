# NIL-0279 — Fill a checked array window in one typed operation

**Status** Implemented December 30, 2026.

## Problem

A color span in Stillwater ran a graph loop or repeated stores at five
special widths. The existing generic Matrix fill function checked the
right bounds but still dispatched a loop for every element. Moving the
work to an intrinsic also exposed a parser issue. Bodyless Matrix
declarations dropped their generic parameters before specialization.

## Decision

Keep generic parameters on both ordinary and intrinsic Matrix paragraphs.
Lower the four arguments of `array.try_fill_range` through the shared
typed array contract. For an integer array the instruction is

```text
INTEROP_CALL intrinsic array.try_fill_range 4 bool i32
```

The operands on the stack are the array, a signed i32 offset, a signed
i32 count and one matching item. Check the handle, element and argument
types with the existing array rules. Share a range predicate between
the VM and the native runtime. Check the offset first and compare count
with the remaining length. An invalid window returns false without a
write. The empty suffix succeeds. An invalid typed operation remains a
diagnostic.

The VM fills either compact bytes or the ordinary value vector after
canonicalizing the item once. LLVM emits the same runtime call for
annotated functions and direct instructions. Retain descriptors and
shallow aliasing through the existing array storage functions. Register
the symbol for JIT use too.

## Tradeoffs

The fill takes linear work. It appears as one call in a VM profile and
does not expose a debugger stop per element. A typed binary using the new
operation needs a matching interpreter. Native objects need a runtime
providing `nyrt_array_try_fill_range`. No opcode or graph version changes.

## Verification

In the matching framework checkout, run

```sh
ctest --test-dir .execute/djinn-void/cmake --output-on-failure -R 'ny.native-array-contract|ny.routes.checked-array'
```

Cover the three frontends, compact bytes, records, nested arrays,
overlapping aliases, empty ranges, signed limits and rejected windows.
Check direct metadata, annotated wrappers, text and binary interpretation,
bundles, native compilation and JIT.
