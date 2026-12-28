# NIL-0242: Separate emitted source labels from diagnostic paths

**Status:** Implemented. This revises ordinary assertion locations in
[NIL-0196](NIL-0196-library-assertion-paths.md). Library labels are unchanged.

## Problem

An application built from source retained absolute application and SDK
filenames in native memory profiling calls. Lowering a binding reference
also inserted a source capsule into otherwise ordinary NIL. A third copy
could appear in a compiler-generated assertion message. Stripping arbitrary
strings after linking could corrupt data supplied by the application.

## Decision

Keep the physical source path for type checking, dependency tracking and
diagnostics. Emit source capsules for generated binding cells only with
source debugging enabled. Read native profile paths exclusively from
instruction capsules. Profiles without capsules still report functions
and available line numbers.

Default application assertions identify the filename and line. Tests and
explicit debug compilations keep their source locations. Library assertions
keep the logical label from the library source table.

For application builds, accept repeatable `--source-prefix-map=FROM=TO`.
Canonicalize existing absolute directory roots, match whole path components
and prefer the deepest match. The last rule for the same root wins. A
nonempty portable relative label and the remaining components form the
emitted path. Reject duplicate labels, invalid text and excessively long
labels. Map assertion sites and requested debug metadata only. The switch
does not turn on source debugging.

## Tradeoffs

Two files may share a basename. A mapped project directory can disambiguate
their release assertions. Mapped debug locations need a corresponding local
source tree for navigation. Unmatched debug locations are still absolute.
User strings, embedded source contents and application context are unchanged.
Third-party code and linker output may carry their own metadata.

## Verification

Run `nil.library-assertion-paths`, `nilbuild.release-source-paths` and
the framework's source test contracts. Inspect Ny and Matrix output from
bundling, textual and binary NIL, assembly, direct native compilation and
project builds. Check the explicit debug controls, mapping precedence,
unchanged user strings and failed-build preservation.
