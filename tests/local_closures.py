#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Exercise lexical snapshots through the shared compiler and both execution engines."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


NY = """fn main() -> i32
    let mut bias: i64 = 40
    let add = close_over(bias, fn(x: i64) -> i64
        return x + bias
    end fn)
    bias = 90
    println(add(2))
    println(add(3))
    return 0
end fn
"""
MATRIX = """book closures
main returns number begin paragraph
    variable bias as number is 40
    value add is close-over with bias, (anonymous receives x as number returns number begin paragraph
        give x plus bias
    end paragraph)
    set bias to 90
    say add with x being 2
    say add with x being 3
    give 0
end paragraph
"""


class LocalClosures(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="local closures ")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def invoke(self, *cmd, status=0):
        result = subprocess.run(cmd, cwd=self.root, text=True, capture_output=True, timeout=45)
        self.assertEqual(result.returncode, status, (cmd, result.stdout, result.stderr))
        return result

    def source(self, name, source):
        path = self.root / name
        path.write_bytes(source if isinstance(source, bytes) else source.encode("utf-8"))
        return path

    def execute(self, name, source, expected):
        path = self.source(name, source)
        module = self.root / "program.nil"
        for flags in ([], ["--emit-binary-nil"]):
            self.invoke(TOOLS.compiler, "--quiet", "--no-stdlib", "--no-bundle",
                        *flags, path, "-o", module)
            if not flags:
                text = module.read_text(encoding="utf-8")
                self.assertNotIn("PUSH_FN_PTR", text)
                self.assertNotIn("CALL_INDIRECT", text)
                self.assertNotIn("close_over", text)
            result = self.invoke(TOOLS.interpreter, "--strict-bounds", module)
            self.assertEqual(result.stdout, expected)
        if TOOLS.llvm == "ON":
            binary = self.root / "program.exe"
            self.invoke(TOOLS.compiler, "--quiet", "--no-stdlib", "--native", path, "-o", binary)
            self.assertEqual(self.invoke(binary).stdout, expected)

    def test_textual_frontends(self):
        for name, source in (("closure.ny", NY), ("closure.matrix", MATRIX)):
            with self.subTest(name=name):
                self.execute(name, source, "42\n43\n")
                report = json.loads(self.invoke(TOOLS.compiler, "--analyze", self.root / name).stdout)
                self.assertTrue(report["success"], report["diagnostics"])

    def test_hivemind(self):
        if not TOOLS.hive_root:
            self.skipTest("No Hivemind source kit provided")
        sys.path.insert(0, str(TOOLS.hive_root))
        self.addCleanup(sys.path.pop, 0)
        from hvb import call, close_over, fn, let, log, named, refs, ret, set_

        bias, x = refs("bias", "x")
        add = close_over(["bias"], [("x", "i64")], "i64", ret(x + bias))
        self.execute("closure.hvb", fn("main", (), "i32",
                     let("bias", 40, "i64", mut=True), let("add", add),
                     set_(bias, 90), log(call("add", 2)), log(named("add", x=3)),
                     ret(0)), "42\n43\n")

    def test_bindings_and_nested_calls(self):
        self.execute("scope.ny", """fn calculate(bias: i64) -> i64
    let factor = 2
    let scaled = close_over(bias, factor, fn(x: i64) -> i64
        let product = close_over(factor, fn(y: i64) -> i64
            return y * factor
        end fn)
        return product(x + bias)
    end fn)
    if true then
        let bias: i64 = 90
        println(scaled(1))
        let scaled = close_over(bias, fn(x: i64) -> i64
            return x + bias
        end fn)
        println(scaled(1))
    end if
    let prefix = "before"
    let show = close_over(prefix, fn()
        println(prefix)
    end fn)
    show()
    return scaled(2)
end fn
fn main() -> i32
    println(calculate(19))
    return 0
end fn
""", "40\n91\nbefore\n42\n")

    def test_rejection(self):
        # A same-named global cannot supply a local omitted from the capture list.
        omitted = ("let factor: i64 = 100\n" +
                   NY.replace("let add =", "let factor: i64 = 2\n    let add =")
                     .replace("x + bias", "x + bias + factor"))
        reference = """fn read_value(ref bias: i64) -> i64
    let read = close_over(bias, fn() -> i64
        return bias
    end fn)
    return read()
end fn
fn main() -> i32
    return 0
end fn
"""
        cases = (
            (reference, "scalar or text"),
            (NY.replace("return 0", "return add"), "can only be called directly"),
            (NY.replace("println(add(2))", "let alias = add"), "can only be called directly"),
            (NY.replace("let add =", "let mut add ="), "immutable"),
            (NY.replace("close_over(bias,", "close_over(bias, bias,"), "distinct local names"),
            (NY.replace("close_over(bias,", "close_over(bias + 1,"), "distinct local names"),
            (NY.replace("return x + bias", "bias = x\n        return bias"), "immutable"),
            (NY.replace("let mut bias: i64 = 40", "let mut bias: i64"), "before definite assignment"),
            (NY.replace("let mut bias: i64 = 40", "let mut bias = [40]"), "scalar or text"),
            (omitted, "missing from close_over"),
            (MATRIX.replace("say add with x being 2", "value alias is add"), "called directly"),
        )
        for index, (source, message) in enumerate(cases):
            name = "bad.matrix" if source.startswith("book") else "bad.ny"
            path = self.source(name, source)
            for flags in ([], ["--no-typecheck"]):
                with self.subTest(index=index, flags=flags):
                    image = self.root / "rejected.nil"
                    result = self.invoke(TOOLS.compiler, "--quiet", "--no-stdlib", "--no-bundle",
                                         *flags, path, "-o", image, status=1)
                    self.assertIn(message, result.stderr)
                    self.assertFalse(image.exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--interpreter", type=Path, required=True)
    parser.add_argument("--llvm", choices=("ON", "OFF"), required=True)
    parser.add_argument("--hive-root", type=Path)
    TOOLS = parser.parse_args()
    unittest.main(argv=[__file__])
