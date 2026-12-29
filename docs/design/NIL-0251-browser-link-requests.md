# NIL-0251: Deliver explicitly enabled browser link requests

**Status:** Implemented for the Linux hosted runtime with a compatible provider.

## Problem

A mounted browser can navigate within its view, but a user can also activate
a link addressed to another window. Only the host knows whether to offer a
new panel. Treating these requests as load events would change the existing
event format and could confuse a proposed destination with the current URI.

## Decision

Extend the command range of the existing checked `webview.v1.browser`
operation. The VM, JIT and linked runtime all call `Context::browser`.
After enabling browser mode, command 10 opts the view into link requests.
The provider must return one and empty text. The public action returns
`"1"`. Command 11 requires a zero numeric result and copies either a
bounded UTF-8 HTTP(S) destination or the empty string when drained.
Return the address unchanged, without an event prefix.

The existing provider call checks context ownership, handle lifetime and
the text buffer. Reject malformed successes through the context fault path.
Check scheme, host presence and raw separators at the boundary. The provider
and browser engine own URL parsing and the user-activated GET requirement.
The host decides whether to use the address. The runtime never opens a
window or initiates a request.

## Tradeoffs

The two commands need a cooperating provider. A rejection from a legacy
provider is an ordinary checked error and leaves its old commands usable.
No extra public symbol, v1 table slot or event kind is needed. The address
cannot establish an opener, an origin or the identity of a message sender.

## Verification

Run `nil.webview-runtime` and `nil.webview-intrinsic-contract`. Require the
same behavior from strict VM, JIT and native code for opt-in, ordering,
drain, malformed replies and older providers. Check a real Linux mount
with the matching provider and the external `nilwebview.links` book.
