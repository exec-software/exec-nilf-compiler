# Windows code generation and source resolution · November 2026

## Console, objects and events

Select UTF-8 console handling only for an actual console handle. A redirected
stream must preserve all 256 byte values. The native PE/COFF object carries
execution-context data in `.nyctx`.

In the Win32 provider, nested containers must pass `WM_COMMAND` to the
owning context. Use `WS_EX_CONTROLPARENT` with `IsDialogMessageW` and
deliver the key event before dialog navigation consumes it.

## Source lookup

The per-compilation cache stores a successful resolution under the exact
source spelling and ordered root spellings. Keep failure behavior and binary
lookup unchanged. The `262ceda` comparison observed approximately 8.37–9.33
seconds before and 1.35–1.52 seconds after the change on the recorded
workload. Those samples describe one environment.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-02-windows-port.md`
