# NIL-0286 — Pack scaled BGR24 pixels into a checked byte window

**Status** Implemented December 30, 2026.

## Problem

Stillwater's desktop writer used 16,241,339 VM instructions to extract
three channels and write each pixel of a 512 by 288 frame. Tripling the
scale repeats that graph for nine times as many pixels. The destination
already exists and includes space for a header. Building another full
image would increase peak memory.

## Decision

Give the VM, LLVM and JIT a common typed operation

```text
INTEROP_CALL intrinsic image.try_pack_bgr24 6 bool
```

The fixed parameters are an array of i32 pixels, i32 width, height and
scale, an array of u8 bytes and an i32 destination offset. Check them in
the compiler, loader and execution backends. Lower both direct calls and
annotated native wrappers to `nyrt_image_try_pack_bgr24`. Preserve the
boolean result. The six arguments need their own runtime entry point.

The shared packer first checks positive dimensions and scale, a valid
offset and sufficient source pixels. The product of two positive i32
dimensions fits in 62 bits. Divide the remaining destination space by
three and by the scale twice before comparing with this product. A
failed layout returns false without visiting either array. Invalid
typed calls are diagnostics.

Read the low 24 bits as RGB and emit B, G, R in that order. Repeat each
pixel horizontally and each row vertically. The VM can write both
ordinary and compact bytes. The native implementation checks the array
handles and writes directly into the existing typed storage.

## Tradeoffs

This operation deliberately supports one tightly packed format, with
no alpha, header, file handling or interpolation. Top-to-bottom order
and integer scaling suit simple image export. The VM profiler sees a
single pack operation even though the work scales with output bytes.
The graph and binary formats stay unchanged. Programs using the packer
require a matching runtime.

## Verification

In the paired framework checkout run

```sh
ctest --test-dir .execute/djinn-void/cmake --output-on-failure -R 'pack-bgr24|raster-info'
```

Check the three frontends, direct NIL metadata, LLVM JIT and native
execution. Verify signed high bytes, prefix and suffix guards, both
scale axes, arrays with a short final byte and signed limits.
