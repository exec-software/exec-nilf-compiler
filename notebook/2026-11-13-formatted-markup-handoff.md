# Scanning multiline and markup expressions · 13 November 2026

A multiline opener must end its line. A suffix such as `end markupExtra`
remains content. Scan holes using the active frontend’s quote, character
and comment rules. Raw-text recognition must skip comments, attributes and
expressions.

A URL hole supplies a complete dynamic URL or a component after a fixed
safe prefix. Account for leading controls and embedded tab, LF and CR
before checking the scheme. Code-bearing and URL-list attributes require
an explicit trusted `raw` escape. Raw holes cannot provide tag names,
attribute names or comment content.

Reject self-closing syntax on non-void HTML elements. Each conditional
arm must restore the complete element stack and lexical state. Tests
covered unfinished tags, comments and quotes, replacement of a parent at
the same depth and alternatives after a final else. Rejected input must
preserve the prior output artifact.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-13-formatted-markup-handoff.md`
