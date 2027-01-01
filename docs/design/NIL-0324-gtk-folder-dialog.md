# NIL-0324 · Select a local directory through the GTK dialog provider

**Status** Implemented in the development runtime.

## Problem

A hosted window needs to ask for a directory while its mounted views keep
their existing state. The file chooser selects files. The response code
also tested the path and moved it in the same call, which could report
a successful selection as declined. After cancellation and a selection,
immediately dismissing the next chooser could leave GTK filesystem model
callbacks running after destruction. The first poll then crashed.

## Decision

Use the existing `ui.v1.dialog` call with kind `folder` and empty detail.
Only GTK opts in. Reject this kind in the common validator before Win32
can reach its open-file fallback. Use `GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER`
with the visible owner and the existing one-dialog limit.

Schedule native presentation on the GTK main context. A pending source
holds a weak context and a dialog handle. Dismissal, window close and
context cleanup cancel the source before destroying the chooser. A
same-turn dismissal therefore never starts directory enumeration.
Clear the source ID before showing the dialog to allow synchronous
responses during presentation.

For open, save and folder responses, obtain the local path, require an
absolute UTF-8 string and compute the acceptance bit before moving it.
Return one `DialogFinished` for the dialog handle. Cancellation, dismissal
and unusable paths yield false with empty content. Closing the owner
discards the pending dialog. Selection confers no filesystem permission.

## Tradeoffs

A nonlocal URI without a usable local path is indistinguishable from
cancellation. Applications can offer a different workflow on providers
without a directory chooser. No intrinsic, event layout or ABI changes.

## Verification

In the framework run `nil.ui-runtime` and `nil.ui-display` under CTest.
On an isolated GTK display select a local directory and verify the target,
absolute content and acceptance bit. Check dismissal, duplicate dialogs,
nonempty detail and Win32 rejection separately. After cancellation and a
successful selection, immediately dismiss the next chooser and continue
polling with GTK critical messages fatal. Run the Matrix controls
fixture in the interpreter and through native lowering.
