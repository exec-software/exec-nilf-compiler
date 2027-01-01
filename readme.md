# NIL Compiler

Compile Ny, Matrix and Hivemind programs into NIL bytecode and native code.

The shared compiler core, virtual machine, hosted runtime and language front ends are built together. LLVM enables the native backend.

The compiler source package includes the [Unicode data notice](third_party/unicode/LICENSE)
for its generated text tables and the [QR Code generator license](third_party/qrcodegen/LICENSE)
for builds that link the optional QR encoder.

Use an explicit `main` to organize an application. To try one idea, save
`println(40 + 2)` in `answer.ny` or `say 40 plus 2` in `answer.matrix`.
Compile the file normally. Top-level statements in one executable input
form a [scratchpad](docs/design/NIL-0240-scratchpad-entries.md).

Use `nilcompiler --matrix-shell` for an interactive Matrix session.
The compiler can also check or evaluate one bounded submission from a
file or standard input.

```sh
printf '40 plus 2\n' | nilcompiler --evaluate-submission -
```

Use `nil.std.datetime.monotonic_milliseconds()` for elapsed time in
hosted Ny programs. The same function is available to Matrix. It
uses the steady clock in the VM, LLVM JIT and linked native programs.
Link with the matching hosted runtime. For Unix timestamps use `now()`.

In test builds, pair `@test` with [`@generate`](docs/design/NIL-0301-generated-tests.md)
to run a function over bounded integer inputs. `nilcompiler --test-list`
reports the bounds. `niltest` runs, reduces and replays examples. Use
[`--test-clock-ms`](docs/design/NIL-0302-test-clock.md) with `--test`
or `--test-list` to fix wall time for one build.

Run [`nilcompiler --faults`](docs/design/NIL-0310-escaping-faults.md) on
a program to list possible synchronous faults per lowered function. Check
`complete` before relying on an empty `escapes` array.

Run [`nilcompiler --services`](docs/design/NIL-0303-test-providers.md) to
trace named services from `main`. Add `--services` to `--test-list` for paths
from each test. Select a checked `@test_provider` with `--test-provider NAME`
on a test build. The service's original contracts apply to the selected body.

Use [`@range(0, 4096, "try_length")`](docs/design/NIL-0307-integer-ranges.md)
on a record with one `i64` field. Direct construction checks integer
constants. Import `nil.std.core` to use the generated `try_length` with
runtime input. `--no-refinements` rejects these declarations.

The native backend can emit one freestanding function for x86-64 ELF or
macOS Mach-O. [NIL-0236](docs/design/NIL-0236-freestanding-export.md)
describes the signature and dependency checks. [NIL-0237](docs/design/NIL-0237-darwin-freestanding-export.md)
describes the Darwin target, C symbol prefix and verification commands.

## Target objects

Use `nilcompiler --list-targets` to discover the object formats, LLVM
triples and backends available in this build. Select the source and ABI
with one [target profile](docs/design/NIL-0312-target-objects.md).

```sh
nilcompiler --emit-object --cfg-target=android/arm64 -o app.o main.ny
nilcompiler --emit-object --cfg-target=ios-simulator/arm64 -o sim.o main.matrix
```

Supply the matching runtime and platform linker separately. Use
`windows/x86_64` for MSVC or `windows-gnu/x86_64` for MinGW.
`anomalous/x86_64` selects a freestanding entry and also accepts
`--general-regs-only`. Ordinary compilation still builds a host bundle.

## Component references

- [NIL-0245 — Elide redundant integer conversions](docs/design/NIL-0245-integer-boundaries.md)

- [NIL-0240 — Scratchpad entries](docs/design/NIL-0240-scratchpad-entries.md)

- [NIL-0239 — Hosted monotonic time](docs/design/NIL-0239-native-monotonic-clock.md)

- [Hosted Matrix submissions and sessions](docs/design/NIL-0206-matrix-sessions.md)

- [Engineering notes](notebook/README.md)
- [Inspectable executable context](docs/advanced/executable-context.md)
- [Native register assembly](docs/advanced/inline-assembly.md)
- [Compiler analysis and reflection](docs/analysis-api.md)
- [NIL-0033: Checked function properties](docs/design/NIL-0033-checked-properties.md)
- [NIL-0034: A vector field whose element is not a scalar, on the native route](docs/design/NIL-0034-native-vectors-of-structs.md)
- [NIL-0035: Disambiguating a name two modules both export](docs/design/NIL-0035-disambiguating-imported-names.md)
- [NIL-0036: A multi-payload variant binds a tuple that cannot be read](docs/design/NIL-0036-multi-payload-variant-patterns.md)
- [NIL-0093: executable context is artifact self-description](docs/design/NIL-0093-executable-context.md)
- [NIL-0196 — Portable assertion paths in compiled libraries](docs/design/NIL-0196-library-assertion-paths.md)
- [NIL-0220 — Preserve typed values across desktop runtime calls](docs/design/NIL-0220-desktop-runtime.md)
- [Record, replay and compare proofs](docs/tools/proof-records.md)

## Source package

[NIL Framework](https://github.com/exec-software/exec-nilf) mounts this
unit at `nilcompiler`. The [Execute project](djinn.nilf-compiler.nildata) and
[version](version) identify the source archive independently of SDK releases.

With the [Execute starter kit](https://github.com/exec-software/exec) CMake
driver installed, set `DJINN` to its `.execute/djinn.an` launcher. Run these
commands from this repository to inspect the unit and package its sources.

```sh
"$DJINN" inspect --project .
"$DJINN" package --project .
```

Find the archive in `.execute/djinn-void/packages/`. For integration testing,
use a framework checkout that pins this revision. The CMake target is `nilcompiler`.
Run the following from the framework root with its build prerequisites installed.

```sh
python3 scripts/nilf_units.py verify
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --target nilcompiler
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
```

See the [source packaging decision](docs/design/NIL-0181-version-framework-source-units.md)
for provenance and compatibility checks. Submit source changes here and
update the framework pin in a separate review.

[Contributors](contributors.md) · [MIT license](LICENSE) · [Security](SECURITY.md) · [Support Execute Software on Ko-fi](https://ko-fi.com/execsoftware)

Use [kernel builders](docs/design/NIL-0271-kernel-builders.md) to call an
integer function normally and build an editable Hivemind graph from the
same body. The guide includes Ny, Matrix and Hivemind examples.
[Compose kernels](docs/design/NIL-0274-composed-kernels.md) to reuse
a calculation inside one self-contained graph. Each positional argument
is evaluated once and shared across its uses.
