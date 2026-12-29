# NIL-0255: Start game audio on the first playback request

**Status:** Implemented in the shared game runtime and Linux provider.

## Problem

Opening a drawing canvas started the audio mixer. On Linux, even a
graphics availability check loaded ALSA and replaced the process-wide
diagnostic handler. A text-only application could open the default audio
device and run a background thread without ever playing a sound.

## Decision

Keep audio idle through availability checks, window creation, rendering,
sound decoding and invalid playback calls. Queue the first valid voice,
then ask the platform for output once per open window. A missing device
keeps the existing silent behavior. Closing or resetting the context stops
the platform before releasing voices and allows a fresh attempt next time.

Resolve Linux playback symbols separately from graphics. If ALSA provides
a thread-local diagnostic handler, save and restore it around device setup,
mixing and teardown. Leave the process-wide handler untouched. Windows uses
the same first-play rule with its existing output thread. The platform
interface, game API and NIL instructions are unchanged.

## Tradeoffs

The first sound can incur device startup latency. A failed attempt stays
silent until the window reopens. With older ALSA versions, requested audio
may produce system diagnostics. A drawing-only application avoids audio
work altogether.

## Verification

Run the framework's `nil.game-input` and `nil.game-display` tests. The first
uses a counting platform without a display. The second uses private Xvfb,
software rendering and a test audio provider. Confirm no audio calls while
drawing or rejecting invalid input, one attempt across repeated playback,
and a fresh attempt after close, including when the device is unavailable.
