# NIL-0304 — Compile a pattern for one request without thread-local storage

**Status** Implemented January 1, 2027.

## Problem

The A2E pattern probe reads one request, calls the NIL matcher and
exits. Its Anomalous target has no thread-local storage or thread-exit
destructor registry. The hosted matcher keeps a thread-local cache of
compiled programs and shares ownership between the cache and callers.
The probe cannot reuse a program after its only request.

The request `(a{1000}){1000}` also exposed a limit diagnostic that
depended on available memory. Growing the instruction vector while
lowering this pattern could exhaust the task heap and return status 5
before reaching the shared 16,384-instruction limit (status 4).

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

After parsing, run the same lowering code once to count instructions
and once to emit them. The first pass writes to a scratch instruction
and skips collecting branch patches. It visits nodes, instructions and
loop slots in emission order, so competing limits keep their original
diagnostics. Only a successful count can reserve the instruction vector.
Reset the counters for emission and keep the same checks in both passes.

## Tradeoffs

The uncached engine releases its program when the call finishes.
Repeated searches pay the parsing and compilation cost each time.
Both modes traverse a valid program twice on a cache miss. Reserving
the counted size avoids vector growth and can reduce the capacity
charged to the cache. The cache retains its byte and entry limits.

The target still needs C++17 containers, allocation and exceptions.
This switch affects only the pattern engine. Other runtime components
can still require thread-local storage. Parsing, storing a valid program
and matching still require heap space. Genuine allocation failures
continue to return an error.

## Verification

From a paired framework checkout with this compiler source, run

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DNIL_PATTERN_NO_CACHE=OFF
cmake --build build --target nil_pattern_engine_tests nil_uncached_pattern_tests nil_pattern_preflight_tests
ctest --test-dir build --output-on-failure --no-tests=error -R '^nil[.]pattern-engine'
```

The default build runs the framework's pattern tests against both
implementations. Verify the runtime option separately with

```sh
cmake -S . -B build-single -DBUILD_TESTING=ON -DNIL_PATTERN_NO_CACHE=ON
cmake --build build-single --target nil_pattern_engine_tests nil_pattern_preflight_tests
ctest --test-dir build-single --output-on-failure --no-tests=error -R '^nil[.]pattern-engine'
```

The preflight test caps individual allocations in its own process at
the largest request needed to compile `a{1000}`. It checks syntax and
limit diagnostics under memory pressure and verifies that a legal
program at the exact instruction boundary can compile once storage is
available. The allocator cap applies only to this test.

For a direct ELF build, run the following from the compiler source root.
Inspect the resulting object for TLS symbols, thread-exit registration
and shared ownership. All three searches should be empty.

```sh
c++ -std=c++17 -O2 -DNIL_PATTERN_NO_CACHE=1 -c src/pattern_engine.cpp -o pattern.o
readelf -Ws pattern.o | awk '$4 == "TLS"'
nm -C pattern.o | grep -E '__tls_get_addr|thread_atexit'
nm -C pattern.o | grep -E 'shared_ptr|_Sp_counted'
```
