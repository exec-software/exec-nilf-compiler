# NIL-0282 — Validate a complete array layout before filling its rows

**Status** Implemented December 30, 2026.

## Problem

Filling a contiguous range is cheap, but a 100-pixel vertical line in a
row-major image still takes 100 range calls. If the last row is too short,
the caller can discover that after changing 99 rows. Padded grids, image
buffers and interleaved data all need the same bounds check.

## Decision

Keep the typed array instruction format. For an integer array, emit

```text
INTEROP_CALL intrinsic array.try_fill_rows 6 bool i32
```

The arguments are the array, offset, width, rows, stride and item. Measure
all four dimensions in elements and require signed i32 operands. The
loader checks the integer categories. The VM and LLVM lowering check
the i32 range and validate the array and value as for a contiguous fill.

Require an offset in the closed interval from zero through the length,
nonnegative width and rows, and stride at least width. Empty selections
succeed immediately after these checks. Otherwise validate the first
row, then require

```text
rows - 1 <= (length - offset - width) / stride
```

The divisor is positive and both subtractions have already been proved
safe. No multiplication is needed to authorize a write. Only after the
complete check does the shared row iterator call the storage-specific
writer. This keeps compact bytes, VM values and native typed storage on
the same bounds contract. The existing range operation is a single row
and retains its runtime symbol.

## Tradeoffs

The check takes constant time and the writes still take time proportional
to the selected element count. The profiler sees a single VM operation.
Padding can be arbitrary, but reversed or overlapping rows are outside
this contract. Invalid dimensions return false without any partial fill.
Type and representation errors remain diagnostics. A program using the
new operation needs a paired runtime providing `nyrt_array_try_fill_rows`.

## Verification

From the framework root with the matching standard library, run

```sh
ctest --test-dir .execute/djinn-void/cmake --output-on-failure -R 'ny.native-array-contract|ny.routes.checked-array'
```

Verify the final element, untouched gaps, a short final row, empty layouts,
extreme values, typed wrappers, compact bytes and alias identity on VM,
bundle, JIT and native routes. Check the existing range tests as well.
