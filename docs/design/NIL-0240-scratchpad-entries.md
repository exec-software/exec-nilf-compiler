# NIL-0240 — Scratchpad entries in Ny and Matrix

- **Status** Implemented in the compiler component, December 28, 2026.
- **Scope** Executable inputs, analysis, the VM and native code.

## Problem

Running a few lines required a named entry function. Ny parsed loose
statements into separate placeholder functions, losing their order as
an executable body. Matrix required a header and a paragraph. Moving
every declaration into a wrapper would hide globals from helpers.
Moving all initializers ahead of the wrapper would reorder side effects.

## Decision

Keep `main` as the normal application entry. Only an executable statement
at file scope requests a scratchpad. Matrix permits a headerless page
in that case. Preserve the original statements and their lines until
the driver knows the set of directly supplied and imported pages.
Diagnose imported scripts, library output, a late module header,
multiple scratch pages and competing entries as `NIL0005`. Analysis
uses the same decision, including unsaved editor buffers.
The mixed-entry diagnostic identifies declarations and imports as the
permitted companions to `main`. Notebook definition cells supply their own
entry and rely on this guidance when someone enters a statement.

Lower one ordered block into an ordinary zero-argument `main` returning
`i32`. Reuse the checker's structural exit test before adding a zero
return. Keep each module binding in the declaration table. After the
first statement, schedule its initializer at that point in the block
using its resolved global storage name. Check it once in module scope.
Keep nested locals lexical. Exclude parser carriers from source indexes.

## Tradeoffs

No command switch, opcode, runtime entry hook or second scope model is
required. A declaration-only file still defines a module. Globals before
the first statement initialize at startup. Later initializers run each
time execution reaches them, even in a live VM. An early return can
skip them. A helper reading an uninitialized global keeps the ordinary
runtime error. Existing type, ownership and mutability rules apply.

## Verification

Build the framework with testing enabled and run
`ctest --test-dir build -R 'nil[.]scratchpad|hive[.]scratchpad' --output-on-failure`.
The [compiler cases](../../tests/scratchpad.py) cover both source
languages in text and binary NIL, strict VM execution and native code
when LLVM is available. Check helper visibility, source order, terminal
branches, real unreachable statements, explicit exit status, import
isolation and analyzer spans. The framework cases exercise the same
entry contract with Hivemind and across live edits.
