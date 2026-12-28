#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Check assertion locations in packaged libraries and ordinary binary NIL."""

import argparse
from pathlib import Path
import subprocess
import tempfile
import unittest


LITERAL = "/user/notes/page.ny"
SOURCES = {
    "ny": f"""module checks
pub fn verify(value: bool) -> text
    assert.true(value)
    return "{LITERAL}"
end fn
""",
    "matrix": f"""book checks
public verify receives condition as boolean returns text begin paragraph
    expect condition
    give "{LITERAL}"
end paragraph
""",
}


def nil_string(text):
    # Match a whole NIL string, not the tail of an absolute file name.
    data = text.encode("utf-8")
    return len(data).to_bytes(4, "little") + data


def compile_fixture(root, source, library):
    output = root / ("library.nil" if library else "ordinary.nil")
    command = [COMPILER, "--quiet", "--no-stdlib", "--no-bundle", "--emit-binary-nil",
               "--sdk-path", root, "--output", output]
    if library:
        command.append("--emit-library")
    subprocess.run([*command, source], cwd=root, check=True, timeout=30)
    return output.read_bytes()


class AssertionPaths(unittest.TestCase):
    def test_locations(self):
        suffix = ":3: assertion failed: assert.true; actual="
        for extension, body in SOURCES.items():
            with self.subTest(extension=extension), tempfile.TemporaryDirectory() as tmp:
                logical = f"checks/package.{extension}"
                libraries = []
                for stage in ("first", "a longer second stage"):
                    root = Path(tmp).resolve() / stage
                    source = root / logical
                    source.parent.mkdir(parents=True)
                    source.write_text(body, encoding="utf-8")
                    ordinary = compile_fixture(root, source, False)
                    # Windows may render the full path with either separator.
                    paths = {str(source), source.as_posix()}
                    self.assertTrue(any(nil_string(path + suffix) in ordinary for path in paths),
                                    "ordinary assertions must keep the source path")
                    library = compile_fixture(root, source, True)
                    self.assertTrue(nil_string(logical + suffix) in library,
                                    "expected the embedded source name and line")
                    self.assertTrue(nil_string(LITERAL) in library, "user literal changed")
                    libraries.append(library)
                self.assertTrue(libraries[0] == libraries[1],
                                "the library depends on its staging directory")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    COMPILER = parser.parse_args().compiler.resolve(strict=True)
    unittest.main(argv=[__file__])
