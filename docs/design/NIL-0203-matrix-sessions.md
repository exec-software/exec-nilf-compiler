# NIL-0203: Restore hosted Matrix submissions in the compiler unit

- **Status:** Implemented for the hosted compiler and interpreter.
- **Scope:** Matrix syntax, the checked submission profile, the command line and VM.

## Context

The original shell change reached a feature branch after the framework had
already merged that branch. The last monolithic compiler and the first
standalone compiler therefore both lacked the submission commands. The
original work used a global name scan. Since then, the Matrix parser has
gained lexical scopes, source preprocessing and inline Hivemind programs.

## Decision

Port the accepted submission work from framework commit `83c4e65` onto
the current compiler. Use the same lexical scopes as a Matrix page for
bindings inside a submission. Seed external names from the session's
committed values. Keep source preprocessing off for submissions, so a
fragment cannot depend on page directives or include resolution. Check
the source, generated NIL and execution limits for the pure profile.
Publish new bindings only after evaluation and value capture succeed.

## Tradeoffs

The interactive session retains immutable values in memory. It does not
run system commands, call arbitrary libraries or compile to native code.
Ordinary pages still support their full set of compiler features. This
adds a second compiler entry point but keeps the parser, type checker
and execution engine shared.

## Verification

Build the parent framework with Djinn. Run the Matrix submission and
session tests, including the structured request and pure VM fixtures,
and the ordinary Matrix parser, proof and Hivemind tests. The following
session should produce a value of 42 from the second submission.

```sh
printf 'value amount is 40\namount plus 2\n:quit\n' | nilcompiler --matrix-shell
```

The [framework manual](https://github.com/exec-software/exec-nilf/blob/master/docs/tools/matrix-submissions.md)
describes the request format and session behavior.
