# NIL-0319: Resolve a function that shares its module's name

**Status** Implemented in the development compiler.

## Problem

The mixed-language example imports `greeting::greeting`. The type checker
records the module in a synthetic type slot so that static member lookup
can find it. That slot also won a bare identifier lookup. A Matrix named
call then lost its Ny parameter names. A positional call could still
reach the function during lowering, hiding the missed checks.

## Decision

When a bare identifier resolves to a module declaration, defer that
synthetic binding while resolving current-module and imported functions.
Use the existing import selection, ambiguity and visibility rules. Keep
the namespace binding when lookup yields no function. Lexical variables
retain priority. Explicitly qualified names and dotted module references
keep their existing handling.

The resulting declaration provides the argument order, checked callback
labels, type information and canonical name used by code generation.
Do this for both direct calls and references to functions.

## Tradeoffs

An ambiguous call that previously reached lowering by accident now needs
a selector or an explicit qualification. The extra lookup only applies
to unqualified names backed by module declarations. No new syntax, NIL
encoding or runtime support is required.

## Verification

Run `nil.imported-functions` and `matrix.named-arguments` in a paired
framework checkout. Check that `read everything from greeting` accepts
`greeting with name being "Ny and Matrix"` and rejects the wrong label.
Exercise the same function as an immutable callback. Cover reversed
labels, two competing imports, a lexical shadow and an explicit selector.
