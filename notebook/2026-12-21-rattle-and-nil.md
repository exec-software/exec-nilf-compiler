# Shared static checks for Ny and Matrix · 21 December 2026

## Calls and bounded scans

Ny `where (predicate)` and Matrix `requires predicate` impose duties on
the caller. Expand resolved, direct, acyclic bodies and preserve argument
order, short-circuit behavior and numeric narrowing. Binary imports use
the checked source interface. A return guard narrows its own guarantee.

Check loop invariants at entry, across an arbitrary iteration, on progress
and at exit. Report locations in `reflection.invariants`. Length is 64-bit,
so a 32-bit scan counter needs a proven length bound. Proving that a result
selects a negative element leaves the first-match property to regression
tests. Bind a result once if two uses must refer to the same exit.

## Ownership and effects

Project moves onto bindings visible at the actual branch destination.
Every repeating path must preserve outer owners. Check cleanup against
entry bindings first. A cleanup that always replaces a transfer can make
a pending continue unreachable. Continue checking inner loops and switches
against their own targets.

Cache the pair of function and allowed effects. A pure caller cannot call
a helper declared to allow output, even if it currently prints nothing.
Require local initialization and intersect stored names at each NIL branch
destination so a missing local cannot expose a global.

## Associated types and inherited bodies

Deep-copy each implementation’s default method before writing inferred
types or resolved callees. Check the original body even if overridden.
Receiver calls select the concrete implementation. Free helpers retain
their declaring module. Preserve the full generic receiver through native
signatures and reverse import order in same-name regression fixtures.

`--associated-types` and `--trait-defaults` are independent and enabled
by default. `reflection.trait_defaults` points from an implementation to
the source declaration. See the [trait reference](https://github.com/exec-software/exec-nil-framework/blob/master/docs/language-reference/traits.md).

---

Source record · NIL Framework `22516aa` · `notebook/2026-12-21-rattle-and-nil.md`
