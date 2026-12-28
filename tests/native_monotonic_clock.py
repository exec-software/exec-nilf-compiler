#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Exercise the published clock declaration through both hosted front ends."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest


SOURCES = {
    "ny": """module probe
import nil.std.datetime

fn main() -> i32
    let started = monotonic_milliseconds()
    sleep(20)
    let finished = monotonic_milliseconds()
    println(finished - started)
    return 0
end fn
""",
    "matrix": """book probe
read nil.std.datetime.std_time

main returns number begin paragraph
    value started is nil.std.datetime::monotonic_milliseconds with nothing
    sleep for 20 milliseconds
    value finished is nil.std.datetime::monotonic_milliseconds with nothing
    say finished minus started
    give 0
end paragraph
""",
}


class NativeClock(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def invoke(self, *command, refuse=False):
        result = subprocess.run(command, cwd=self.root, capture_output=True,
                                env=dict(os.environ, NIL_STDLIB_PATH=str(TOOLS.stdlib)),
                                text=True, timeout=30)
        if refuse:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("no supported versioned native ABI", result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_elapsed(self):
        for lang, source in SOURCES.items():
            with self.subTest(language=lang):
                path = self.root / ("probe." + lang)
                path.write_text(source, encoding="utf-8")
                module = self.root / (lang + ".nil")
                obj = self.root / (lang + ".o")
                binary = self.root / (lang + ".exe")
                self.invoke(TOOLS.compiler, "--quiet", "--no-bundle", "-o", module, path)
                self.invoke(TOOLS.assembler, "-o", obj, module)
                self.invoke(TOOLS.linker, "--runtime", TOOLS.runtime, "-o", binary, obj)
                routes = {
                    "vm": [TOOLS.interpreter, "--strict-bounds", module],
                    "jit": [TOOLS.compiler, "--quiet", "--native", "--jit",
                            "-o", self.root / (lang + ".jit"), path],
                    "linked": [binary],
                }
                for route, command in routes.items():
                    with self.subTest(route=route):
                        started = time.monotonic_ns()
                        elapsed = int(self.invoke(*command).strip())
                        total_ms = (time.monotonic_ns() - started) // 1_000_000
                        # Leave room for coarse timers without imposing a scheduling limit.
                        self.assertGreaterEqual(elapsed, 1)
                        self.assertLessEqual(elapsed, total_ms + 20)

    def test_exact_signature(self):
        for call, operand in (
            ("other monotonic_milliseconds 0 i64", ""),
            ("std_time other 0 i64", ""),
            ("std_time monotonic_milliseconds 0 i32", ""),
            ("std_time monotonic_milliseconds 1 i64 i64", "PUSH_CONST 1\nCAST i64"),
        ):
            with self.subTest(call=call):
                module = self.root / "reject.nil"
                module.write_text(f"""module probe
function main -> i32:
    {operand}
    INTEROP_CALL {call}
    CAST i32
    RET
end function
""", encoding="utf-8")
                obj = self.root / "reject.o"
                self.invoke(TOOLS.assembler, "-o", obj, module, refuse=True)
                self.assertFalse(obj.exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("compiler", "interpreter", "assembler", "linker", "runtime", "stdlib"):
        parser.add_argument("--" + name, type=lambda p: Path(p).resolve(strict=True), required=True)
    TOOLS = parser.parse_args()
    unittest.main(argv=[__file__])
