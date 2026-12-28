# NIL-0227: Mount a WebView with an explicit website profile

**Status:** Implemented for Linux in the hosted interpreter and LLVM runtime.

## Problem

An embedded view can work with temporary storage. A browser needs to
select a persistent website profile before its engine creates the view.
An older provider only knows how to mount ordinary views. Falling back to
that operation would report success and lose continuity on restart.

## Decision

Give the checked intrinsic `webview.v1.mount_profile` two parameters,
`i64` and `text`, with the same `Result<i64,text>` as `webview.v1.mount`.
The type checker, NIL call validation and native lowering share the
signature. Both execution routes use the same host implementation.

Validate the directory as nonempty, absolute Linux text within the v1
byte limit, with valid UTF-8 and no NUL. Resolve the optional symbol
`nilwebview_provider_v1_mount_profile_gtk4` on the configured module.
Pass the UTF-8 span by value and borrow its bytes for that call. A missing
symbol returns a checked error. Resolve the ordinary mount symbol only
when the caller requests an ordinary view.

Both routes use the existing UI reservation, window limit, handle
allocation, event ownership and parent teardown path. The application
coordinates exclusive access to an existing private directory. The provider
validates the storage and controls the lifetime of its engine state.

## Tradeoffs

The runtime cannot promise durable storage on its own. It does not open
profile files or perform a second filesystem check before the provider.
Separating the request from the base table keeps older binaries usable
and leaves browser navigation, permissions and the default mount unchanged.
Other platforms return an unsupported result.

## Verification

Use the matching framework branch and build with Djinn. Run
`nil.webview-runtime`, `nil.webview-intrinsic-contract` and `nil.ui-display`
with GTK4, Xvfb and LLVM. Exercise the old symbol alone, UTF-8 transfer,
rejection before dispatch, provider failure and a successful retry.
Verify that mixed views share the 32-window limit and release their slots.
Use a real provider and a separate application restart to test persistence.
