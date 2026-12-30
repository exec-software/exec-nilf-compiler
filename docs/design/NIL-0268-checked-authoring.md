# NIL-0268 — Check function hooks, signature accessors and lexical cleanup together

**Status** Implemented December 29, 2026.

## Problem

A builder needs the names and types of a function's inputs, reusable code
around its execution and cleanup on every exit. Repeating that logic in
each producer risks drift. A builder that inspects Python objects alone
cannot see the parameters of a declaration written in Ny or Matrix.

## Decision

Lower these forms in the shared compiler AST before checking. Treat the
annotation arguments as names. They never contain executable source.
All three examples acquire a value, release it before the result hook
runs and return the adjusted value. Define the hooks as ordinary functions
in the same module or import them into scope.

```ny
@signature(info)
@decorate(adjust, observe)
fn cost(x: i64) -> i64
    let item = managed(acquire(x), release)
    return item + 1
end fn
```

```matrix
note signature with info
note decorate with adjust, observe
cost receives x as number returns number begin paragraph
    value item is managed with (acquire with x), release
    give item plus 1
end paragraph
```

```python
@fn(annotations=[annotation("signature", "info"),
                 annotation("decorate", "adjust", "observe")])
def cost(x: "i64") -> "i64":
    with managed(acquire(x), release) as item:
        ret(item + 1)
```

Use unquoted names for Matrix hooks such as `add-fee`. Quoted metadata
and binary strings use the canonical identifier `add_fee`.

### Signature inspection

Generate ordinary functions with the declaration's visibility. For this
example the five calls return the following values.

| Call | Type | Value |
| --- | --- | --- |
| `info()` | text | `cost(x: i64) -> i64` |
| `info_arity()` | i64 | `1` |
| `info_names()` | array of text | `["x"]` |
| `info_types()` | array of text | `["i64"]` |
| `info_result()` | text | `"i64"` |

Arrays are fresh on every call. Metadata describes the declared types
before specialization and without evaluating defaults. The display form
includes ref, mutable and variadic parameter markers. An omitted type is
shown as `?` and an omitted result as `void`. Reject generated names that
collide with a function, a global or the entry point.

### Decorator ordering

`@decorate(adjust)` calls a user-defined unary result function after a
successful return. The optional second hook receives the original arguments
before entering the body. Hooks are checked direct calls. The first written
decorator is outermost. Before hooks run in source order and result hooks
run in reverse. Moving the old body into a private function lets its cleanup
finish before the first result hook. Recursive calls name the wrapper.
A raised fault skips the remaining result hooks.

### Managed bindings

An immutable local initialized by `managed(value, release)` protects the
rest of the block. Evaluate the initializer once outside its own attempt.
The recovery block calls the named release function with the acquired
value. Later acquisitions nest, so cleanup runs in reverse order on normal
completion, return, break, continue and typed fault propagation. A failed
acquisition only unwinds earlier registrations. The existing recovery
semantics apply if release itself raises.

## Tradeoffs

The wrapper adds a direct call and the signature family adds five named
accessors per opted-in declaration. Neither requires a runtime registry.
Hooks apply to concrete free functions returning values with typed,
non-variadic value parameters and no proof contracts. They cannot replace
the body, intercept faults or change the wrapper's call signature.
Use explicit attempt and recovery for more control. The two-argument
unqualified `managed` form is reserved. An explicit module-qualified call
remains available for a library function with that name.

## Verification

Run `nil.authoring` in the Djinn build. Compare the three frontends on
text NIL, binary NIL and LLVM native. Check the ordered trace, empty
signature arrays, faults during acquisition and after entry, loop exits,
malformed metadata, shadowed hooks and generated name collisions. Invalid
cases must produce diagnostics even with `--no-typecheck`.
See also [local closures](NIL-0266-local-closures.md) and
[record operators](NIL-0267-record-operators.md).
