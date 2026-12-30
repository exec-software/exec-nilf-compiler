#!/usr/bin/env python3
# Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
# SPDX-License-Identifier: MIT
"""Exercise shared declaration and cleanup lowering through every frontend."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


NY = """fn done(value: i64) -> void
    println(value)
end fn
fn triple(value: i64) -> i64
    return value * 3
end fn
fn bump(value: i64) -> i64
    return value + 1
end fn
@signature(info)
@decorate(bump, done)
@decorate(triple)
fn cost(x: i64) -> i64
    let a = managed(x + 1, done)
    let b = managed(x + 2, done)
    return a + b
end fn
fn main() -> i32
    println(info())
    println(info_result())
    println(info_arity())
    println(info_names()[0])
    println(info_types()[0])
    println(cost(2))
    return 0
end fn
"""

MATRIX = """book observed
done receives val as number begin paragraph
    say val
end paragraph
triple receives val as number returns number begin paragraph
    give val times 3
end paragraph
add-fee receives val as number returns number begin paragraph
    give val plus 1
end paragraph
note Signature with info
note Decorate with add-fee, done
note decorate with triple
cost receives x as number returns number begin paragraph
    value a is managed with (x plus 1), done
    value b is managed with (x plus 2), done
    give a plus b
end paragraph
main returns number begin paragraph
    say info with nothing
    say info_result with nothing
    say info_arity with nothing
    say cost with 2
    give 0
end paragraph
"""

FAULTS = """struct Problem
    code: i32
end struct
fn release(n: i32) -> void
    println(n)
end fn
fn acquire(n: i32) -> i32
    if n == 0 then raise Problem { code: 70 } end if
    return n
end fn
fn work(n: i32) -> i32
    let first = managed(acquire(10), release)
    let second = managed(acquire(n), release)
    if n == 3 then raise Problem { code: 80 } end if
    return first + second
end fn
fn main() -> i32
    let mut i: i32 = 0
    while i < 4 do
        let token = managed(100 + i, release)
        i = i + 1
        if i == 1 then continue end if
        if i == 4 then break end if
        println(i)
    end while
    attempt
        println(work(0))
    fault Problem as failure
        println(failure.code)
    end attempt
    attempt
        println(work(3))
    fault Problem as failure
        println(failure.code)
    end attempt
    println(work(4))
    return 0
end fn
"""


def graph():
    from hive import fn, managed, ret, show, unit, call, annotation

    @fn
    def done(x: 'i64'):
        show(x)

    @fn
    def triple(x: 'i64') -> 'i64':
        return x * 3

    @fn
    def bump(x: 'i64') -> 'i64':
        return x + 1

    @fn(annotations=[annotation("signature", "info"),
                     annotation("decorate", "bump", "done"),
                     annotation("decorate", "triple")])
    def cost(x: 'i64') -> 'i64':
        with managed(x + 1, done) as a:
            with managed(x + 2, done) as b:
                ret(a + b)

    @fn
    def main():
        show(call('info'))
        show(call('info_result'))
        show(call('info_arity'))
        show(cost(2))
        return 0
    return unit(done, triple, bump, cost, main)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--interpreter", type=Path, required=True)
    parser.add_argument("--llvm", choices=("ON", "OFF"), required=True)
    parser.add_argument("--hive-root", type=Path, required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.hive_root.parent))

    with tempfile.TemporaryDirectory(prefix="authoring tests ") as folder:
        work = Path(folder)

        def run(*cmd, status=0):
            result = subprocess.run(cmd, cwd=work, timeout=45, capture_output=True, text=True)
            if result.returncode != status:
                raise AssertionError((cmd, result.returncode, result.stdout, result.stderr))
            return result

        def check(name, source, expected):
            path = work / name
            path.write_bytes(source.encode() if isinstance(source, str) else source)
            for mode in (["--no-bundle"], ["--no-bundle", "--emit-binary-nil"], ["--native"]):
                if "--native" in mode and args.llvm == "OFF":
                    continue
                image = work / ("program.exe" if "--native" in mode else "program.nil")
                run(args.compiler, "--quiet", "--no-stdlib", *mode, path, "-o", image)
                cmd = [image] if "--native" in mode else [args.interpreter, "--strict-bounds", image]
                actual = run(*cmd).stdout
                if actual != expected:
                    raise AssertionError((name, mode, actual, expected))

        heading = "cost(x: i64) -> i64\ni64\n1\n"
        trace = "2\n4\n3\n22\n"
        check("case.ny", NY, heading + "x\ni64\n" + trace)
        check("case.matrix", MATRIX, heading + trace)
        check("case.hvb", graph(), heading + trace)
        check("faults.ny", FAULTS, "100\n2\n101\n3\n102\n103\n10\n70\n3\n10\n80\n4\n10\n14\n")
        check("empty.ny", """@signature(info)
fn empty() -> void
end fn
fn main() -> i32
    println(info())
    println(info_names().len())
    println(info_types().len())
    return 0
end fn
""", "empty() -> void\n0\n0\n")
        check("ordinary.ny", """fn managed(n: i32) -> i32
    return n + 1
end fn
fn main() -> i32
    let i = managed(13)
    println(i)
    return 0
end fn
""", "14\n")
        invalid = [
            (NY.replace("@decorate(triple)", "@decorate(x)"), "conflicts"),
            (NY.replace("@signature(info)", '@signature("not a name")'), "@signature"),
            (NY.replace("@decorate(triple)", "@decorate()"), "@decorate"),
            (NY.replace("@decorate(triple)", "@decorate(missing)"), "missing"),
            (NY.replace("let a =", "let mut a ="), "immutable local"),
            (NY.replace("managed(x + 1, done)", "managed(x + 1, 42)"), "named cleanup"),
            (NY.replace("return a + b", "return managed(a + b, done)"), "local binding"),
            (NY + 'fn info() -> text\n    return "shadow"\nend fn\n', "conflicts"),
            (NY.replace("fn done", "@decorate(triple)\nfn done"), "value-returning"),
        ]
        for source, message in invalid:
            path = work / "bad.ny"
            path.write_text(source, encoding="utf-8")
            for flags in ([], ["--no-typecheck"]):
                image = work / "bad.nil"
                result = run(args.compiler, "--no-stdlib", "--no-bundle", *flags,
                             path, "-o", image, status=1)
                if image.exists() or message not in result.stderr:
                    raise AssertionError((flags, message, result.stderr))


if __name__ == "__main__":
    main()
