#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Run each scalar kernel, compare its builder's wire bytes and execute those bytes."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


NY = """module terrain
import nil.std.hive

@kernel(build_cost)
fn cost(x: i32, y: i32) -> i32
    let delta = x - y
    let scaled = delta * -3
    return scaled / 2 + scaled % 5
end fn
"""

MATRIX = """book terrain
read everything from nil.std.hive

note kernel with build-cost
cost receives x as override integer, y as override integer returns override integer begin paragraph
    value delta is x minus y
    value scaled is delta times negative 3
    give (scaled over 2) plus (scaled remainder 5)
end paragraph
"""

# An eager division before the conditional is safe to reuse in either arm.
# A literal on the left of a compound expression is materialized after it.
WIDE = """module terrain
import nil.std.hive

@kernel(build_cost)
pub fn cost(x: i64, y: i64) -> i64
    let delta = (x - y) / 2
    let magnitude = if delta < 0 then -delta else delta end if
    return 5000000000 + magnitude * 2
end fn
"""

DRIVER = """module terrain
import nil.std.core
import nil.std.io
import nil.std.hive

fn main() -> i32
    println(cost(10, 3))
    println(cost(1, 9))
    let result = build_cost("replay")
    println(result.id)
    if write_bytes_atomic("replay.hvb", hive_bytes(result), false).is_error() then return 1 end if
    return 0
end fn
"""

CONSUMER = """module consumer
import replay

fn main() -> i32
    println(cost(10, 3))
    println(cost(1, 9))
    return 0
end fn
"""


def tree():
    from hive import hvb

    x, y, scaled = hvb.refs("x", "y", "scaled")
    cost = hvb.fn("cost", ["x", "y"], "i32",
                  hvb.let("delta", x - y), hvb.let("scaled", hvb.ref("delta") * -3),
                  hvb.ret(scaled // 2 + scaled % 5))
    return (hvb.module("terrain") + hvb.link("nil.std.hive") +
            hvb.decorate(cost, hvb.annotation("kernel", "build_cost")))


def graph():
    from hive import annotation, fn, link, module, unit

    @fn(annotations=[annotation("kernel", "build_cost")])
    def cost(x, y):
        scaled = (x - y) * -3
        return scaled / 2 + scaled % 5

    return unit(module("terrain"), link("nil.std.hive"), cost)


def reference(wide):
    # Compare every record, including parameter order, shared operands, literal
    # placement and return ID. Recomputing a local would change the byte stream.
    from hive import Graph, module

    kind = "i64" if wide else "i32"
    g = Graph("cost", [("x", kind), ("y", kind)], result=kind, public=True)
    x, y = g.args
    if wide:
        delta = (x - y) / 2
        magnitude = (delta < 0).select(-delta, delta)
        answer = 5000000000 + magnitude * 2
    else:
        scaled = (x - y) * -3
        answer = scaled / 2 + scaled % 5
    g.ret(answer)
    return answer.id, module("replay") + bytes(g)


def main():
    parser = argparse.ArgumentParser()
    for name in ("compiler", "interpreter", "hive-root", "nilstd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--llvm", choices=("ON", "OFF"), required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.hive_root.resolve().parent))
    compiler = [args.compiler.resolve(), "--quiet", "--no-stdlib", "--sdk-path", args.nilstd.resolve()]
    interpreter = [args.interpreter.resolve(), "--strict-bounds"]
    modes = [["--no-bundle"], ["--no-bundle", "--emit-binary-nil"]]
    if args.llvm == "ON":
        modes.append(["--native"])

    with tempfile.TemporaryDirectory(prefix="NIL kernels ") as directory:
        root = Path(directory)

        def run(work, *cmd, status=0):
            result = subprocess.run(cmd, cwd=work, text=True, capture_output=True, timeout=90)
            if result.returncode != status:
                raise AssertionError((work.name, cmd, result.returncode, result.stdout, result.stderr))
            return result

        def execute(work, mode, *sources):
            native = "--native" in mode
            image = work / ("program.exe" if native else "program.nil")
            run(work, *compiler, "-I", work, *mode, *sources, "-o", image)
            return run(work, *([] if native else interpreter), image).stdout

        def check(name, extension, source, *, wide=False):
            work = root / name
            work.mkdir()
            provider = work / ("terrain." + extension)
            provider.write_bytes(source.encode() if isinstance(source, str) else source)
            driver = work / "driver.ny"
            # Exercise private builders from a second page of the same module,
            # and import the public i64 builder by its generated name.
            header = "module runner\nimport terrain::{cost, build_cost}"
            driver.write_text(DRIVER.replace("module terrain", header) if wide else DRIVER,
                              encoding="utf-8")
            consumer = work / "consumer.ny"
            consumer.write_text(CONSUMER, encoding="utf-8")
            expected = "5000000006\n5000000008\n" if wide else "-11\n16\n"
            node_id, expected_bytes = reference(wide)
            snapshot = work / "replay.hvb"
            for mode in modes:
                scalar = execute(work, mode, provider, driver)
                if scalar != expected + f"{node_id}\n":
                    raise AssertionError((name, mode, "scalar and node ID", scalar, expected, node_id))
                actual_bytes = snapshot.read_bytes()
                if actual_bytes != expected_bytes:
                    raise AssertionError((name, mode, actual_bytes.hex(), expected_bytes.hex()))
                replay = execute(work, mode, snapshot, consumer)
                if replay != expected:
                    raise AssertionError((name, mode, "replay", replay, expected))
                snapshot.unlink()

        check("ny", "ny", NY)
        check("matrix", "matrix", MATRIX)
        check("tree", "hvb", tree())
        check("graph", "hvb", graph())
        check("wide", "ny", WIDE, wide=True)

        def reject(name, source, message, caller=None):
            work = root / name
            work.mkdir()
            provider = work / "terrain.ny"
            provider.write_text(source, encoding="utf-8")
            sources = [provider]
            if caller:
                path = work / "caller.ny"
                path.write_text(caller, encoding="utf-8")
                sources.append(path)
            image = work / "rejected.nil"
            for flags in ([], ["--no-typecheck"]):
                result = run(work, *compiler, "-I", work, "--no-bundle", *flags, *sources,
                             "-o", image, status=1)
                if image.exists() or message not in result.stderr:
                    raise AssertionError((name, flags, message, result.stderr))

        base = NY + "fn main() -> i32\n    return 0\nend fn\n"
        reject("parameter-width", base.replace("y: i32", "y: i64"), "result width")
        reject("result-width", base.replace("y: i32) -> i32", "y: i32) -> i64"), "result width")
        reject("external", base.replace("@kernel", "@intrinsic(test)\n@kernel"), "NIL implementation")
        reject("reserved", base.replace("cost(x:", "cost(__hvb_x:"), "ASCII graph names")
        reject("widened", base.replace("let delta = x - y", "let delta: i64 = 2147483647"),
               "change the width")
        reject("hook", base.replace("@kernel", "@decorate(hook)\n@kernel"), "@decorate hook")
        reject("mutable", base.replace("let scaled", "let mut scaled"), "immutable")
        reject("call", base.replace("x - y", "helper(x) - y") +
               "fn helper(n: i32) -> i32\n    return n\nend fn\n", "without calls")
        reject("effect", base.replace("let delta", "println(x)\n    let delta"), "straight-line")
        reject("branch", base.replace("let delta", "if x < y then return 0 end if\n    let delta"),
               "straight-line")
        reject("global", base.replace("@kernel", "let offset: i32 = 1\n@kernel")
               .replace("x - y", "x - offset"), "cannot capture 'offset'")
        reject("no-import", base.replace("import nil.std.hive", ""), "explicit import of nil.std.hive")
        reject("annotation", base.replace("@kernel(build_cost)", "@kernel(build_cost, another)"),
               "Expected @kernel")
        reject("collision", base.replace("@kernel", "@signature(build_cost)\n@kernel"), "conflicts")
        for operator in ("/", "%"):
            guarded = f"if y == 0 then 0 else x {operator} y end if"
            reject("guarded-" + ("div" if operator == "/" else "mod"),
                   base.replace("x - y", guarded), "conditional arm")
        reject("visibility", NY, "private to module", """module outside
import terrain::{build_cost}
import nil.std.hive
fn main() -> i32
    println(build_cost("replay").id)
    return 0
end fn
""")


if __name__ == "__main__":
    main()
