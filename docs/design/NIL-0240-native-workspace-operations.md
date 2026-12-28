# NIL-0240: Preserve directory entries and conditional saves on native routes

**Status:** Implemented for hosted applications.

## Problem

The hosted compiler could inspect a workspace and read a verified snapshot.
A file browser still needed the VM to enumerate that directory or save an
edit against the digest it had read. Native listing also needs to preserve
the record type and its two text values across garbage collection.

## Decision

Lower both ordinary and verified listings and replacements to the existing
host operations used by the VM. Use an explicit verification flag. An absent
or empty identity cannot select an ordinary operation on a verified call.
Pass byte arrays to the writer after checking their native kind, ownership
and bound. Reserve storage for the returned digest before the writer runs.

For listing, require the standard Result and RootedDirectoryEntry schemas.
Resolve each field by name and pass its word position to the runtime. Accept
only a permutation of four slots. Return a context-owned record array with
its nominal descriptor even when empty. The collector traces the array,
each record and its name and kind. Both entry points are available to JIT.

## Tradeoffs

The record layout requires 64-bit native words. The array is materialized
in one bounded call, which avoids a second enumeration and a new iterator
lifetime. Replacement copies the input into the shared writer's byte vector.
The host contract currently requires Linux. Other hosts return a checked
error and freestanding builds reject the operations.

## Verification

In the framework run the tests named `io.rooted-workspace-contract`,
`io.rooted-workspace-runtime` and `nil.hosted-io-abi`. Compare plain and
verified routes, force a collection with only a reordered array rooted,
and check that mismatched schema, flags and identities fail before a write.
