#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Top-level statements are an executable entry, never import-time code."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


NY = """module notes
let mut visits: i32 = 39
println(visits)
visits = visits + 1
let doubled = visits * 2
fn answer() -> i32
    return doubled + 2
end fn
println(answer())
"""
MATRIX = """book notes
variable visits is 39
say visits
set visits to visits plus 1
value doubled is visits times 2
answer returns number begin paragraph
    give doubled plus 2
end paragraph
say answer with nothing
"""


class Scratchpad(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="scratch entry ")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def write(self, name, source):
        path = self.root / name
        path.write_text(source, encoding="utf-8")
        return path

    def invoke(self, *cmd, status=0, source=None):
        result = subprocess.run(cmd, cwd=self.root, text=True, input=source,
                                capture_output=True, timeout=45)
        self.assertEqual(result.returncode, status, (cmd, result.stdout, result.stderr))
        return result

    def execute(self, path, expected, status=0):
        image = self.root / "program.nil"
        for flags in ([], ["--emit-binary-nil"]):
            self.invoke(TOOLS.compiler, "--quiet", "--no-stdlib", "--no-bundle",
                        *flags, path, "-o", image)
            result = self.invoke(TOOLS.interpreter, "--strict-bounds", image, status=status)
            self.assertEqual(result.stdout, expected)
        if TOOLS.llvm == "ON":
            app = self.root / "program.exe"
            self.invoke(TOOLS.compiler, "--quiet", "--no-stdlib", "--native", path, "-o", app)
            self.assertEqual(self.invoke(app, status=status).stdout, expected)

    def test_order_and_helper_visibility(self):
        for extension, source in (("ny", NY), ("matrix", MATRIX)):
            with self.subTest(language=extension):
                path = self.write("notes." + extension, source)
                self.execute(path, "39\n82\n")
                result = json.loads(self.invoke(TOOLS.compiler, "--analyze", path).stdout)
                self.assertTrue(result["success"], result["diagnostics"])
                # Skip a leading module header and keep the same entry semantics.
                self.execute(self.write(path.name, source.split("\n", 1)[1]), "39\n82\n")

    def test_blocks_and_exit_status(self):
        self.execute(self.write("branch.ny", """let mut n = 3
while n > 0 do
    println(n)
    n = n - 1
end while
return 7
"""), "3\n2\n1\n", 7)
        self.execute(self.write("branch.matrix", """when true then
    value Foo-Bar is 1
    say Foo-Bar
end when
value foo_bar is 2
say FOO_BAR
give 7
"""), "1\n2\n", 7)

    def test_terminal_branches(self):
        for lang, source, unreachable in (
            ("ny", "if true then\n    return 1\nelse\n    return 2\nend if\n", "println(3)\n"),
            ("matrix", "when true then\n    give 1\notherwise\n    give 2\nend when\n", "say 3\n"),
        ):
            with self.subTest(language=lang):
                path = self.write("terminal." + lang, source)
                self.execute(path, "", 1)
                for suffix in ("", unreachable):
                    self.write(path.name, source + suffix)
                    result = json.loads(self.invoke(TOOLS.compiler, "--analyze", path).stdout)
                    warnings = [d for d in result["diagnostics"] if d["code"] == "NIL2001"]
                    self.assertEqual(len(warnings), int(bool(suffix)), result)
                    if suffix:
                        self.assertEqual(warnings[0]["start"], len(source))

    def test_explicit_entry_and_old_placeholder_name(self):
        source = """fn __anonymous_top_level() -> i32
    return 42
end fn
fn main() -> i32
    println(__anonymous_top_level())
    return 0
end fn
"""
        self.execute(self.write("regular.ny", source), "42\n")

    def test_ambiguous_entries_and_imports(self):
        def reject(message, *args):
            image = self.root / "rejected.nil"
            result = self.invoke(TOOLS.compiler, "--quiet", "--no-bundle", "-I", self.root,
                                 *args, "-o", image, status=1)
            self.assertIn("NIL0005", result.stderr)
            self.assertIn(message, result.stderr)
            self.assertFalse(image.exists())

        a = self.write("a.ny", "module a\nprintln(42)\n")
        b = self.write("b.matrix", "book b\nsay 42\n")
        for path in (a, b):
            reject("library", "--emit-library", "--emit-binary-nil", path)
        for inputs in ((a, b), (b, a)):
            reject("Only one input", *inputs)
        main = self.write("app.ny", "fn main() -> i32\n    return 0\nend fn\n")
        reject("explicit 'main'", a, main)
        reject("explicit 'main'", main, b)
        reject("Imported pages", self.write("read.ny", "import b\nprintln(1)\n"))
        reject("Imported pages", self.write("read.matrix", "book client\nread a\nsay 1\n"))
        reject("before scratchpad", self.write("late.ny", "println(1)\nmodule late\n"))

    def test_entry_diagnostics_and_type_checking(self):
        for lang, source in (("ny", "println(42)\nfn main()\nend fn\n"),
                             ("matrix", "book app\nsay 42\nmain begin paragraph\nend paragraph\n")):
            source_path = self.root / ("unsaved." + lang)
            result = self.invoke(TOOLS.compiler, "--analyze", "--source-stdin", source_path,
                                 source=source, status=1)
            report = json.loads(result.stdout)
            error = next(d for d in report["diagnostics"] if d["code"] == "NIL0005")
            self.assertEqual(error["path"], str(source_path))
            # Definition cells compile alongside a notebook-generated main.
            self.assertIn("declarations and imports", error["message"])
            self.assertEqual(error["start"], source.index("say" if lang == "matrix" else "println"))
        bad = self.write("bad.ny", "let x = 2\nprintln(x)\nlet y = x\ny = 10\n")
        result = self.invoke(TOOLS.compiler, "--no-bundle", bad, "-o", self.root / "bad.nil", status=1)
        self.assertIn("immutable", result.stderr)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--interpreter", type=Path, required=True)
    parser.add_argument("--llvm", choices=("ON", "OFF"), required=True)
    TOOLS = parser.parse_args()
    unittest.main(argv=[__file__])
