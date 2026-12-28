# NIL-0238: Dispatch explicitly approved WebView downloads

**Status:** Implemented for hosted Linux with a compatible provider.

## Problem

A mounted view can request a download. The host needs to see the proposal,
choose a destination after approval or reject it. Existing providers must
remain usable and a page must gain no general file access.

## Decision

Use one checked intrinsic on the strict VM, LLVM JIT and linked runtime.
Validate the nominal text result, argument widths, context, owning thread,
live handle and command arguments. Resolve the optional
`nilwebview_provider_v1_download` symbol on the configured provider only.
Pass the provider's window ID and the path by value as a counted slice.
The original v1 table and permissions stay unchanged.

The provider owns the proposal queue and binds a transfer to its view.
The caller supplies the absolute path only when accepting a positive
transfer. The runtime never opens the destination. It copies bounded
UTF-8 text before returning and leaves the event document opaque.
Successful actions must have no text and every success has number zero.
A malformed provider reply latches the existing context fault.

## Tradeoffs

Older providers return a checked error. No fallback starts an external
downloader. The host still needs a trusted approval UI and must treat
page-provided names as suggestions. The provider owns file creation,
policy checks and any cancellation during close.

## Verification

Run `nil.webview-runtime` and `nil.webview-intrinsic-contract` in the
framework. Check missing support, invalid handles, input validation,
borrowed event lifetime, the empty queue, accept and cancel, and the
managed and native paths. Verify ordinary navigation still works when
the extension is absent.
