# NIL-0198: Reserve stack space for Windows compilation

- **Status:** Implemented for the MSVC compiler executable.
- **Scope:** The hosted Windows `nilcompiler` process.

## Problem

The Matrix Web suite built on Linux, but its first compile exited on
Windows without a diagnostic. The job originally reported 4294967295.
Preserving the full Windows process status identified `0xC00000FD`, a
stack overflow. The same inputs are needed by downstream developers.

## Decision

Use the MSVC linker to reserve 8 MiB of virtual address space for the
compiler's main thread. Apply the option privately to `nilcompiler`.
Keep the default initial commit size. The runtime, interpreter and
programs built by the compiler retain their own settings.

## Tradeoffs

The larger reserve accommodates the existing workload, but it does not
eliminate recursion or guarantee compilation at arbitrary nesting depths.
The cost is a larger address reservation per thread using the image
default. Windows commits pages on demand.

## Verification

Build the compiler with MSVC in Release mode. Check the PE optional
header's stack reserve and run the Web unit compilation and HTTP suite
with that executable. Confirm ordinary Matrix compilation still works
on a host using a different linker.
