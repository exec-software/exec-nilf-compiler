# NIL-0227: Mount a WebView with an explicit website profile

**Status:** Implemented for Linux in the hosted interpreter and LLVM runtime.

## Problem

An embedded view can work with temporary storage. A browser needs to
select a persistent website profile before its engine creates the view.
An older provider only knows how to mount ordinary views. Falling back to
that operation would report success and lose continuity on restart.
If the VM releases the application's lock before the provider finishes
closing, another instance can start changing storage during teardown.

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

Use one cleanup path for invocation termination and VM destruction.
On the owning thread, detach the UI first, reset the game context, then
close WebView and display providers before releasing any remaining file
locks. This matches the native provider ordering. A paused VM keeps
its resources until execution ends, it is reset or the host destroys it.

## Tradeoffs

The runtime cannot promise durable storage on its own. It does not open
profile files or perform a second filesystem check before the provider.
Separating the request from the base table keeps older binaries usable
and leaves browser navigation, permissions and the default mount unchanged.
Other platforms return an unsupported result.

Keeping all invocation locks through provider shutdown can extend contention
for unrelated files. It avoids guessing which lock belongs to a provider.
Applications that explicitly release locks still control their lifetime.

## Verification

Use the matching framework branch and build with Djinn. Run
`nil.webview-runtime`, `nil.webview-intrinsic-contract` and `nil.ui-display`
with GTK4, Xvfb and LLVM. Exercise the old symbol alone, UTF-8 transfer,
rejection before dispatch, provider failure and a successful retry.
Verify that mixed views share the 32-window limit and release their slots.
In `nil.durable-vm-lifecycle`, try to acquire the lock independently during
provider destruction and again after VM cleanup. Only the latter can succeed.
Use a real provider and a separate application restart to test persistence.
