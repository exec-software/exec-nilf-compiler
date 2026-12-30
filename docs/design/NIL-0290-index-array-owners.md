# NIL-0290: Index native array owners by descriptor address

**Status:** Implemented in the hosted runtime.

## Problem

The pattern replacement contract works with thousands of matches and arrays.
Every access scanned all live array owners before checking the descriptor.
Keeping intermediate results until invocation teardown made the same operation
increasingly expensive. An unmanaged run exceeded its deadline on a shared host.

## Decision

Use one address-keyed table of owning pointers per runtime context. Check
membership before reading a descriptor, including when checking a nested
array's element kind. Retain the kind, stride, length, capacity and schema
checks. Collection removes ownership and the table entry together. Rehashing
moves entries without moving the descriptors. The ABI is unchanged.

## Tradeoffs

Hash buckets and nodes cost additional host memory. Lookup takes constant
time on average and no second ownership index can become stale. Collection
still visits each live descriptor. Reported managed bytes continue to count
descriptors and payloads, excluding internal bookkeeping.

## Verification

Run `native.managed-gc` to exercise 8,192 live handles, preserve two across
collection and reject every swept handle. Run the static and shared ABI,
nested array and pattern operation contracts. Compare the same unmanaged
pattern object linked against the previous and current runtime with memory
profiling enabled. Check the output and object counts as well as CPU time.
