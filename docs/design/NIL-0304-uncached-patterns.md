# NIL-0304 — Compile a pattern for one request without thread-local storage

**Status** Implemented January 1, 2027.

## Problem

The A2E pattern probe reads one request, calls the NIL matcher and
exits. Its Anomalous target has no thread-local storage or thread-exit
destructor registry. The hosted matcher keeps a thread-local cache of
compiled programs and shares ownership between the cache and callers.
The probe cannot reuse a program after its only request.

## Decision

Keep the hosted cache enabled by default. Define
`NIL_PATTERN_NO_CACHE=1` when compiling `src/pattern_engine.cpp` to
give each call exclusive ownership of its immutable program through
`std::unique_ptr`. The CMake option `NIL_PATTERN_NO_CACHE=ON` selects
this mode for the pattern engine in both runtime libraries.

Both paths use the same parser, instruction compiler and matcher.
Each line search compiles once and shares its execution budget across
lines. The public header, match statuses, capture spans, limits and
deque of backtracking choices stay the same.

## Tradeoffs

The uncached engine releases its program when the call finishes.
Repeated searches pay the parsing and compilation cost each time.
The target still needs C++17 containers, allocation and exceptions.
This switch affects only the pattern engine. Other runtime components
can still require thread-local storage. The engine's resource limits
can exceed an embedded target's available memory.

## Verification

From a paired framework checkout with this compiler source, run

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DNIL_PATTERN_NO_CACHE=OFF
cmake --build build --target nil_pattern_engine_tests nil_uncached_pattern_tests
ctest --test-dir build --output-on-failure --no-tests=error -R '^nil[.]pattern-engine'
```

The default build runs the framework's pattern tests against both
implementations. Verify the runtime option separately with

```sh
cmake -S . -B build-single -DBUILD_TESTING=ON -DNIL_PATTERN_NO_CACHE=ON
cmake --build build-single --target nil_pattern_engine_tests
ctest --test-dir build-single --output-on-failure --no-tests=error -R '^nil[.]pattern-engine$'
```

For a direct ELF build, run the following from the compiler source root.
Inspect the resulting object for TLS symbols, thread-exit registration
and shared ownership. All three searches should be empty.

```sh
c++ -std=c++17 -O2 -DNIL_PATTERN_NO_CACHE=1 -c src/pattern_engine.cpp -o pattern.o
readelf -Ws pattern.o | awk '$4 == "TLS"'
nm -C pattern.o | grep -E '__tls_get_addr|thread_atexit'
nm -C pattern.o | grep -E 'shared_ptr|_Sp_counted'
```
