# Copyright (C) MMVIII - MMXXVII Execute Software. All rights reserved.
# The bundle serves as both the parent and its own child.
module vm_capture

import nil.std.core
import nil.std.io
import nil.std.system
import nil.std.system.process
import nil.std.datetime
import nil.std.text

fn block(seed: text) -> text
    let mut data = seed
    let mut n = 0
    while n < 17 do
        data = data + data
        n = n + 1
    end while
    return data
end fn

fn child(mode: text) -> i32
    if mode == "quiet" then
        sleep(3000)
        return 0
    end if
    if mode == "late" then
        write("early")
        sleep(120)
        write_error("late")
        return 23
    end if
    let err = block("e")
    let out = block("o")
    let mut i = 0
    while i < 129 do
        # The first 128 KiB write must make progress before any stdout.
        write_error(err)
        write(out)
        i = i + 1
    end while
    return 17
end fn

fn main() -> i32
    if arg_count() != 0 then return child(arg(0)) end if
    let cmd = "./vm-capture.exe"
    let started = monotonic_milliseconds()
    let slow = nil.std.system.process::run(cmd, ["quiet"], 150)
    if not slow.is_error() then return 1 end if
    if not contains(slow.unwrap_error(), "150ms timeout") then return 2 end if
    if monotonic_milliseconds() - started > 2500 then return 3 end if
    let late = nil.std.system.process::run_wait(cmd, ["late"]).unwrap()
    if late.exit_code != 23 or late.stdout != "early" or late.stderr != "late" then return 4 end if
    let flood = nil.std.system.process::run(cmd, ["flood"], 30000).unwrap()
    if flood.exit_code != 17 then return 5 end if
    if flood.stdout.len() != 16777216 or flood.stderr.len() != 16777216 then return 6 end if
    if not nil.std.text::starts_with(flood.stdout, "oooo") or not nil.std.text::ends_with(flood.stderr, "eeee") then return 7 end if
    writeln("captured both streams and enforced the deadline")
    return 0
end fn
