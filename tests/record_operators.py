#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Check typed record arithmetic, ordinary-call lowering and import visibility."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from hive import annotation, fn, module, record, show, struct, unit


NY = """module cart
struct Amount
    units: i32
end struct

fn marked(n: i32) -> Amount
    println(n)
    return Amount { units: n }
end fn

fn main() -> i32
    let sum = (marked(6) + marked(3)) * 4 - marked(1)
    println(sum.units)
    let boxed: anything = sum / 2
    println(boxed as i32)
    println(sum % 4)
    println(plus_amount(sum, sum).units)
    return 0
end fn

@operator("+")
fn plus_amount(a: Amount, b: Amount) -> Amount
    return Amount { units: a.units + b.units }
end fn

@operator("-")
fn minus_amount(a: Amount, b: Amount) -> Amount
    return Amount { units: a.units - b.units }
end fn

@operator("*")
fn scale_amount(a: Amount, count: i32) -> Amount
    return Amount { units: a.units * count }
end fn

@operator("/")
fn split_amount(a: Amount, count: i32) -> i32
    return a.units / count
end fn

@operator("%")
fn rest_amount(a: Amount, count: i32) -> i32
    return a.units % count
end fn
"""

MATRIX = """book cart
Point begin record
    field n as override integer
end record

note operator with "+"
combine receives a as Point, b as Point returns Point begin paragraph
    give build Point with n being (a.n plus b.n)
end paragraph

main returns override integer begin paragraph
    value item is build Point with n being 3
    value answer is item plus (item plus item)
    say answer.n
    give 0
end paragraph
"""

PROVIDER = """module fixture
pub struct Score
    pub points: i32
end struct
@operator("+")
pub fn merge(a: Score, b: Score) -> Score
    return Score { points: a.points + b.points }
end fn
"""

CALLER = """module downstream
import fixture
fn main() -> i32
    let a = Score { points: 4 }
    let answer = a + a
    println(answer.points)
    return 0
end fn
"""

SDK = """module drawing
import nil.std.hive
fn main() -> i32
    let g = hive_graph("operators", "measure", ["x", "y"])
    let a = hive_param(g, 0)
    let b = hive_param(g, 1)
    let answer = (a + b) * (a - b)
    println(answer.id)
    return 0
end fn
"""


def graph_source(op="+"):
    @fn(annotations=[annotation("operator", op)])
    def combine(a: "Point", b: "Point") -> "Point":
        return struct("Point", n=a.field("n") + b.field("n"))

    @fn
    def main():
        point = struct("Point", n=3)
        show((point + (point + point)).field("n"))
        return 0

    return unit(module("cart"), record("Point", n="i32"), combine, main)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("compiler", "interpreter", "nilstd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--native", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="record-operators-") as directory:
        root = Path(directory)
        command = [args.compiler.resolve(), "--quiet", "--no-stdlib",
                   "--sdk-path", args.nilstd.resolve()]

        def write(name, content):
            path = root / name
            path.write_bytes(content.encode() if isinstance(content, str) else content)
            return path

        def run(*cmd, error=None):
            result = subprocess.run(cmd, cwd=root, text=True, capture_output=True, timeout=60)
            if error is None:
                assert result.returncode == 0, result
            else:
                assert result.returncode == 1 and error in result.stdout + result.stderr, result
            return result.stdout

        def execute(name, content, expected, target, count):
            source = write(name, content)
            for binary in (False, True):
                output = root / "program.nil"
                run(*command, "--no-bundle", *(["--emit-binary-nil"] if binary else []),
                    source, "-o", output)
                if not binary:
                    instructions = [line.split(";")[0].split() for line in output.read_text().splitlines()]
                    assert instructions.count(["CALL", target, "2"]) == count, (name, target)
                actual = run(args.interpreter.resolve(), "--no-ai", "--memory-mode=safe", output)
                assert actual == expected, (name, actual)
            if args.native:
                app = root / "program.exe"
                run(*command, "--native", source, "-o", app)
                assert run(app) == expected, name

        def reject(source, message):
            path = write("reject.ny" if isinstance(source, str) else "reject.hvb", source)
            for flags in ([], ["--no-typecheck"]):
                output = root / "rejected.nil"
                run(*command, "--no-bundle", *flags, path, "-o", output, error=message)
                assert not output.exists()

        # The print order and direct calls catch duplicated/reordered operands.
        execute("cart.ny", NY, "6\n3\n1\n35\n17\n3\n70\n", "cart__plus_amount", 2)
        execute("cart.matrix", MATRIX, "9\n", "cart__combine", 2)
        execute("cart.hvb", graph_source(), "9\n", "cart__combine", 2)
        execute("drawing.ny", SDK, "5\n", "nil__std__hive__hive_mul", 1)
        write("fixture.ny", PROVIDER)
        execute("downstream.ny", CALLER, "8\n", "fixture__merge", 1)
        execute("both.ny", CALLER.replace("import fixture", "import fixture::{Score, merge}"),
                "8\n", "fixture__merge", 1)
        write("portal.ny", "module portal\npub import fixture\n")
        execute("through.ny", CALLER.replace("import fixture", "import portal"),
                "8\n", "fixture__merge", 1)
        reject(CALLER.replace("import fixture", "import fixture::{Score}"), "No visible @operator")
        reject(CALLER.replace("a + a", "1 + a"), "No visible @operator")
        reject(CALLER + """
@operator("-")
fn steal(a: Score, b: Score) -> Score
    return a
end fn
""", "left record declared in the same module")
        write("fixture.ny", PROVIDER.replace("pub fn merge", "fn merge"))
        reject(CALLER, "No visible @operator")
        reject(NY.replace("marked(3)", "3"), "No visible @operator")
        reject(NY.replace('operator("-")', 'operator("+")'), "Duplicate @operator")
        reject(NY.replace('operator("+")', 'operator("==")'), "one text argument")
        reject(NY.replace('operator("+")', 'operator(1)'), "one text argument")
        reject(NY.replace("a: Amount, b: Amount", "a: i32, b: i32"), "left record")
        reject(NY.replace("a: Amount, b: Amount", "a: Amount"), "two required")
        reject(NY.replace("struct Amount", '@operator("+")\nstruct Amount'), "free function declaration")
        reject(NY.replace("fn plus_amount", "@effects(none)\nfn plus_amount"), "Effect limit")
        reject(graph_source("=="), "one text argument")


if __name__ == "__main__":
    main()
