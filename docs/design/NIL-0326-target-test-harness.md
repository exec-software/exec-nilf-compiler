# NIL-0326 · Discover and compile tests for a destination

**Status** Implemented in the development compiler.

## Problem

Mobile builders need the tests selected for each destination. Host
discovery can omit device tests or select the wrong implementation.
A loose harness output could also alias a source file and overwrite it.

## Decision

Accept `--cfg-target=OS/ARCH` with `--test-list` and with
`--test --no-bundle`. Both use the normal checked source selection
before discovery and lowering. Keep the production object profile,
test discovery and host execution options mutually exclusive. A foreign
selector cannot produce a linked or bundled harness.

Use the same input recorder as object builds for every loose test harness.
Before writing, reject an inconsistent record or a destination equivalent
to any recorded input, including preprocessing dependencies.

## Tradeoffs

A builder must pass the same target to both operations and supply the
matching runtime. A host interpreter can test portable logic but cannot
qualify a device service. Recording inputs adds work to loose harness
compilation. Host discovery and ordinary test IDs keep their semantics.

## Verification

Run the framework `niltest.compiler-contract` and `nil.source-target`
CTest cases. Check destination-only branches in both languages, run each
portable harness by its discovered ID and verify refusal of incompatible
modes and preservation of input files.
