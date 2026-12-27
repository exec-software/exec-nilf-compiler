# WebView provider contracts · 12 November 2026

The frontend, loaded-NIL interpreter and native backend check
`webview.v1.*` against nominal `Result<number,text>` and `Result<text,text>`
schemas. The selected native library stays loaded for the process lifetime.
Only fixed-width fields and borrowed text cross its C boundary.

A UI-thread context owns window and event handles. Copy each event before
releasing the provider snapshot, including on malformed output. Closing a
window invalidates its retained snapshots. Browser state stays outside VM
checkpoints. A window has at most one pending operation. After a timeout,
close and recreate it. Cancellation cannot guarantee stopped JavaScript.

Origin and frame metadata require matching engine capabilities. Keep missing
provenance unknown. Distinguish undefined, exceptions, failed serialization
and unsupported promises. Retain serialized JSON as bounded UTF-8 text,
preserving escaped UTF-16 units without decoding them. Depth 64 is accepted
and 65 is rejected.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-12-matrix-webview.md`
