# Freestanding text comparison · 9 November 2026

Text operators and both forms of variant-tag comparison share one target
selection rule. Hosted code uses `strcmp`. Freestanding output calls
`nyrt_str_compare` only when required. Generated code consumes the sign of
the result, comparing NUL-free text by unsigned byte. Comparison needs no
allocation.

The ELF check distinguished both import lists. A linked program comparing
`alpha`, `beta` and a second `alpha` returned 7, covering equality,
inequality and ordering. The resulting suites recorded 23 symbol checks
and 14 freestanding-runtime checks. Consumers still needed an explicit
SDK update and qualification.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-09-anomalous-abi.md`
