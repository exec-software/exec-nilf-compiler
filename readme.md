# NIL Compiler

Compile Ny and Matrix programs into NIL bytecode and native code.

The shared compiler core, virtual machine, hosted runtime and language front ends are built together. LLVM enables the native backend.

Use `nilcompiler --matrix-shell` for an interactive Matrix session.
The compiler can also check or evaluate one bounded submission from a
file or standard input.

```sh
printf '40 plus 2\n' | nilcompiler --evaluate-submission -
```

## Component references

- [Hosted Matrix submissions and sessions](docs/design/NIL-0206-matrix-sessions.md)
- [Persistent Linux WebView mounts](docs/design/NIL-0227-webview-profile-mount.md)
- [Approved Linux WebView downloads](docs/design/NIL-0238-approved-webview-downloads.md)
- [Browser link requests](docs/design/NIL-0251-browser-link-requests.md)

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
- [Captured process execution](docs/design/NIL-0230-hosted-process-capture.md)
- [Foreground child processes](docs/design/NIL-0231-foreground-child-processes.md)
- [Native substring calls](docs/design/NIL-0233-native-substring.md)
- [Unsigned 64-bit array storage](docs/design/NIL-0234-unsigned-array-storage.md)
- [Hosted workspace and terminal I/O](docs/design/NIL-0236-hosted-workspace-and-terminal.md)
- [Native directory listing and conditional replacement](docs/design/NIL-0240-native-workspace-operations.md)
- [Portable assertion and debug labels](docs/design/NIL-0242-source-labels.md)
- [Signed integer casts to text](docs/design/NIL-0245-signed-text-casts.md)
- [Hosted scalar text conversions](docs/design/NIL-0248-hosted-text-casts.md)
- [Single Unicode scalar conversions](docs/design/NIL-0253-hosted-unicode-scalars.md)
- [Game audio on first playback](docs/design/NIL-0255-defer-game-audio.md)
- [Counted hosted text](docs/design/NIL-0287-counted-hosted-text.md)
- [Indexed native array ownership](docs/design/NIL-0290-index-array-owners.md)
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
