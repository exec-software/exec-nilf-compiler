#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Keep the exact variant and array layout across Matrix conditional arms."""

import argparse
from pathlib import Path
import subprocess
import tempfile

SOURCE = """book checks.joins
read everything from nil.std.core

reply returns Result of text, text begin paragraph
    give Result.Ok holding "ready"
end paragraph

answer returns Option of number begin paragraph
    give Option.Some holding 7
end paragraph

choose receives enabled as boolean returns Result of text, text begin paragraph
    give when enabled give (Result.Ok holding "ok")
        otherwise give (Result.Error holding "bad") end when
end paragraph

dispatch receives operation as text returns Result of text, text begin paragraph
    give consider operation
        when "one" give (Result.Ok holding "done")
        when "two" give (reply with nothing)
        otherwise give Result.Error holding "unknown"
    end consider
end paragraph

main returns number begin paragraph
    value checkpoint is when yes give (Result.Error holding "bad") otherwise give (reply with nothing) end when
    value maybe is when no give Option.None otherwise give (answer with nothing) end when
    value reverse is when no give (answer with nothing) otherwise give Option.None end when
    value fields is consider "a"
        when "a" give []
        otherwise give ["name"]
    end consider
    when checkpoint.is-ok with nothing then give 1 end when
    when maybe.is-none with nothing then give 2 end when
    when reverse.is-some with nothing then give 3 end when
    when (the length of fields) does not equal 0 then give 4 end when
    when (choose with no).is-ok with nothing then give 5 end when
    when (dispatch with "one").is-error with nothing then give 6 end when
    when (dispatch with "two").is-error with nothing then give 7 end when
    when (dispatch with "three").is-ok with nothing then give 8 end when
    give 0
end paragraph
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("compiler", "interpreter", "nilstd"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "joins.matrix"
        output = root / "joins.nil"
        source.write_text(SOURCE, encoding="utf-8")
        for binary in (False, True):
            subprocess.run([args.compiler.resolve(), "--quiet", "--no-stdlib", "--no-bundle",
                            "--sdk-path", args.nilstd.resolve(), "-o", output,
                            *(["--emit-binary-nil"] if binary else []), source],
                           cwd=root, check=True, timeout=45)
            if not binary:
                # Execution alone can miss erased metadata in an untaken arm.
                lines = [line.split(";")[0].split() for line in output.read_text().splitlines()]
                variants = [line for line in lines if line[:1] == ["NEW_VARIANT"]]
                for name, arity, identity, payload, minimum in (
                    ("Option::None", "0", "Option<i64>", "void", 2),
                    ("Result::Error", "1", "Result<text,text>", "text", 3),
                ):
                    exact = ["NEW_VARIANT", name, arity, "nil::std::core::" + identity, payload]
                    assert variants.count(exact) >= minimum, exact
                assert ["NEW_ARRAY_LITERAL", "0", "text"] in lines
            subprocess.run([args.interpreter.resolve(), "--no-ai", "--memory-mode=safe", output],
                           cwd=root, check=True, timeout=45)


if __name__ == "__main__":
    main()
