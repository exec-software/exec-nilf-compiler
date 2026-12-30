# NIL-0277 — Report disk inputs from a checked binary build

**Status** Implemented December 30, 2026.

## Problem

A live client needs the bytes that produced a particular image. Running
editor analysis first reads and checks the project twice. An edit between
processes can also change which imports the second process resolves.
Production builds and editor analysis have different test semantics.

## Decision

Add an opt-in report for a single entry compiled to an unbundled binary
NIL program. Keep the normal production frontend, test pruning, type
checking, proof checks, debug information and binary writer.

```sh
nilcompiler --dependency-report --no-bundle --emit-binary-nil --debug-info -o program.nil main.ny
```

On success stdout is one JSON object. Its schema is `nil.dependencies.v1`,
`dependenciesComplete` is true and `dependencies` is an array of canonical
disk paths and lowercase SHA-256 digests in path order. Each item has
`path` and `digest` fields. Read the report only on exit status zero.

Share the dependency collector with analysis. Capture source, include,
inline Hivemind and binary library bytes at the point of consumption.
A library container accounts for its embedded pages. Refuse conflicting
reads, a missing entry, more than 4096 files or a report over 8 MiB.
Prepare the report before emission and print it only after the image
has been written successfully.

## Tradeoffs

Digesting input costs CPU on opted-in builds. A disk receipt describes
consumed files only. It cannot identify files added later, certify a
toolchain for a build cache or guarantee that files stayed unchanged.
Clients must still check the inputs before publishing the image. Keep
editor analysis for diagnostics, overlays and checking test bodies.

## Verification

In the matching framework checkout run
`ctest --test-dir .execute/djinn-void/cmake -R 'nilbuild.analysis-dependencies|hive.live-session' --output-on-failure`.
Compare images with and without the option, nested text includes, binary
libraries and inline graph edits. Check test pruning, invalid option
combinations and failed builds without success reports.
