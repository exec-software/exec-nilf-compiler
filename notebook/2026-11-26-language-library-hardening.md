# Lexical analysis, typed arrays and binary32 · November 2026

## Scope and initialization

Limit Matrix pre-scanning to module declarations. Use lexical ranges and
activation offsets for parsing and completion. The F93 regression passed
six routes. F21 uses a shared post-resolution analysis that requires
assignment on every reachable path. Prune literal constant branches and
handle exhaustive matches and exact fault cleanup. Keep unknown calls
and mixed fault sources conservative. Bounded Ny pattern lookahead stops
a preceding arm from consuming a guarded or tuple arm.

## Native storage

Preserve exact element descriptors through records, variants, nested
arrays, classes and `ref` wrappers. A new constructor or empty array can
take its checked destination type. Existing array and reference types stay
invariant. Copying an array can share a record or child array. Replacing
a slot leaves earlier extracted handles intact.

Validate each reachable recursive schema once within the graph bounds.
Construction requires initialized values, including a terminating variant
or empty array before cycles form. Preserve `ref<Self>` receiver identity
and evaluate receivers once. Carry both receiver and method type arguments
through specialization, including the result type of `Option.map`.

## Binary32

`f32` rounds to nearest with ties to even. Convert integers directly to
avoid double rounding. Keep signed zero, subnormals and infinities.
NaNs are canonical without a sign or payload guarantee. Arrays use four
bytes per element. Widened function and field carriers retain distinct
metadata. Promotion orders `f64` before `f32` before integers. Matrix
spells the type `override single`. The scope excludes a new C float ABI,
raw floating pointers and parallel workers.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-26-language-library-hardening.md`
