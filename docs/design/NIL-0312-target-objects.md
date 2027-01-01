# NIL-0312: Select conditional source and the object ABI together

**Status** Implemented in the development compiler.

## Problem

Compiling loose NIL and then choosing an unrelated target triple can put
the host's source branch into a foreign object. Even a matching CPU and
object format can be insufficient. ARM64 iOS devices and simulators need
different platform metadata. Windows x64 MSVC and MinGW use different
stack probe symbols.

## Decision

Expose `nilcompiler --list-targets` as `nil.targets.v1` JSON. The host
identifies the compiler, while each profile gives the source pair, triple,
format, entry symbol and availability of the object backend. Build the
X86 and AArch64 backends when the LLVM distribution provides them.

Require one explicit `--cfg-target=OS/ARCH` and `-o FILE` with
`--emit-object`. Use the same pair during preprocessing and LLVM code
generation. Ny, Matrix and Hivemind share checked NIL lowering. Inspect
consumed paths including textual includes and inline graphs before writing
a staged object. Refuse incompatible options, missing backends and
destinations that name source inputs. Publish only the completed object.

Hosted profiles use position-independent code. The Anomalous x86-64
profile uses static relocation, the large code model, manual memory,
`__ny_entry`, no hosted context registration and no red zone. The vessel
linker places code at a high address and rejects a global offset table.

Accept `--general-regs-only` on that profile or through the paired
freestanding assembler. Require x86-64 ELF with the 64-bit ABI. Reject
reachable floating-point signatures and operations, vectors and inline
assembly. Disable floating-point and SIMD features on the target machine
and each definition. Mark definitions `noimplicitfloat`. Integer arguments
alone do not prevent the optimizer from using vector registers for copies.

## Tradeoffs

Profiles bind explicit deployment baselines. Adding an ABI requires an
entry and an independent object-format test. A compiler without LLVM can
still select source and emit loose NIL. Object availability does not cover
external runtimes, linking, signing or execution. The register restriction
can cost performance and applies only to the code generated here.

## Verification

From a paired checkout, run the framework's `nil.platform-builds`,
`nil.general-registers`, `nil.source-target` and `nil.cross-target-objects`
tests. Repeat with LLVM disabled for the source and availability checks.

```sh
nilcompiler --list-targets
nilcompiler --emit-object --cfg-target=ios-simulator/arm64 -o sim.o main.ny
llvm-readobj --file-headers --macho-version-min sim.o
nilcompiler --no-stdlib --emit-object --cfg-target=anomalous/x86_64 \
  --general-regs-only -o vessel.o leaf.ny
llvm-objdump -d vessel.o
```

Use an integer-only entry for `leaf.ny`. Check the simulator load command,
the ELF entry symbol and every disassembled instruction. Check the entire
linked vessel independently before use.
