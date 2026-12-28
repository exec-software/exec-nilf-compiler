# NIL-0213: Observe the logical heap at live frame boundaries

- **Status:** Implemented for the hosted VM.
- **Scope:** Owner-thread live profiling in `src/vm.hpp`.

## Context

An animation can allocate the same number of bytes on every frame while
its heap grows. Instruction allocation counters alone cannot distinguish
that pattern from a stable working set.

## Decision

Expose a read-only `liveHeap()` snapshot of logical payload bytes and
heap block count. Use the same `profileHeapBytes()` accounting as the
memory profiler. Expose the VM's cumulative `liveCollections()` counter
separately so a frame can record a baseline in constant time after a
rerun or replacement. Both queries run on the VM owner thread.

## Tradeoffs

Sampling visits each heap block once when a profiled frame completes.
It never forces collection. The snapshot includes unswept blocks and
excludes host allocations and storage overhead. It cannot establish
reachability, peak usage or process memory consumption. Ordinary VM
execution and instruction dispatch have no new bookkeeping.

## Verification

Package the compiler with Djinn and check that the archive contains
this decision and `src/vm.hpp`. Build the framework with the matching
interpreter from NIL-0214 and run `hive.live-profile`. Compare a frame
that keeps an array with a frame that releases it. Check collection
deltas across reruns and confirm that observing the heap does not cause
a collection.
