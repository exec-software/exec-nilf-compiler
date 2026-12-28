# NIL-0196 — Portable assertion paths in compiled libraries

- **Status** Implemented. [NIL-0242](NIL-0242-source-labels.md) updates
  ordinary application builds.
- **Scope** Ny and Matrix assertions in `--emit-library` output.

## Context

Building the Anomalous host tools with two NIL SDK generations exposed
different bytes in the compiled testing module. A failed assertion named
the build machine's temporary SDK directory. That directory disappears
when the SDK is published. Even with identical sources, the private stage
name changed the library checksum.

## Decision

When the compiler validates the logical names of embedded library sources,
keep a map from each primary input path to its logical name. Use that map
when generating the source label of an assertion. Preserve its line and
assertion kind. Leave paths without a corresponding embedded source alone.

## Tradeoffs

The library label identifies the source within the package. A debugger
needs the package root to locate a local copy. Application labels follow NIL-0242. Compiler diagnostics and user string
literals stay untouched. Rewriting serialized strings would also modify
user text that happens to contain a source path.

## Verification

Build `nilcompiler` in a framework checkout with testing enabled. Run
`ctest --test-dir build/cmake -R nil.library-assertion-paths --output-on-failure`.
The [regression test](../../tests/library_assertion_paths.py) compiles
identical inputs under different roots, compares library bytes and checks
ordinary diagnostics. For the SDK integration, package the standard
library into two private staging directories and compare the complete
`nillib` trees. The testing library should report `testing/package.matrix`
and the original source line.
