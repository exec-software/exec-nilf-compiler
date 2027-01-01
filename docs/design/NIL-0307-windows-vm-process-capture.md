# NIL-0307 — Drain both Windows VM process streams under one deadline

**Status** Implemented January 1, 2027.

## Problem

A Windows build launched through `process.run` could stop while the compiler
was writing diagnostics. The VM waited for stdout to close before reading
stderr. When stderr filled its pipe, the child could finish neither the
write nor the build. The VM started its timed wait only after both blocking
reads, so even a quiet child could outlive its deadline.

## Decision

In the Windows VM, check both pipes for available bytes and read at most
8 KiB from each per turn. Keep draining after retaining the first 16 MiB
of each stream. Check the child status on every turn and drain any final
buffered writes after it exits. Close the parent's write handles at launch
and keep its read handles out of the child.

Use one steady clock for capture and process completion. A positive timeout
terminates the direct child on expiry and reports the existing timeout
diagnostic. `run_wait` still waits without a deadline. Foreground execution
and POSIX capture are unchanged.

## Tradeoffs

Polling keeps one owner for both streams and avoids blocking reader threads.
When both pipes are idle, a one-millisecond process wait limits CPU usage.
The scheduler can round up this interval. Timeout cleanup waits up to five
seconds for the direct child. The VM does not terminate a process tree or
wait for descendants to close inherited writers after the child exits.

## Verification

From a paired framework checkout with this compiler, run

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --config Release --target nilcompiler nilinterpreter
ctest --test-dir build -C Release --no-tests=error --output-on-failure -R '^nil[.]vm-capture[.]'
```

The bundle launches itself as a child. A three-second sleep must return a
150 ms timeout well before the sleep completes. A delayed stderr write and
exit code 23 must survive `run_wait`. A final child writes 128 KiB to stderr
before its first stdout byte, then alternates the streams beyond both caps.
Verify that it exits with code 17 and that each stream retains 16 MiB.
