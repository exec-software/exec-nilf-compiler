# Function identity and checked conversions · 20 November 2026

A renamed function could pass analysis and still emit an unresolved alias
(F34). Preserve the checker-selected declaration for calls, generic
specialization and function values. Keep local precedence, module isolation,
the final-name span and the canonical bare name of root generics. Test both
source-file orders and both source and binary libraries.

A provider claiming a custom `Result` could produce the standard runtime tag
and silently miss a match (F36). Validate the standard nominal owner and
exact payload and error types during checking, unchecked emission, NIL
loading and native generation. Preserve tested namespace aliases and legacy
wire forms.

The suite recorded 142 alias and 129 conversion-provider checks. Array
lowering had already resolved F33, as 226 checks on the unchanged `7419ac1`
SDK confirmed. Reading an unassigned local (F21) still needed source-level
definite-assignment analysis at this checkpoint.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-20-compiler-correctness.md`
