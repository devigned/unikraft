#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Verify the merged, line-ordered stdout/stderr of one native stepdriver run."""
import re
import sys


def check(lines):
    events = iter(lines)

    def expect(pattern):
        for line in events:
            m = re.fullmatch(pattern, line)
            if m:
                return m
            if line.startswith(("stepearly:", "smptest:", "smpdriver:")):
                raise ValueError(f"unexpected {line!r} while seeking {pattern}")
        raise ValueError(f"missing {pattern}")

    armed = expect(r"stepearly: armed ap=([1-9]\d*) witness=\1 deadline=(\d+)")
    ap, deadline = map(int, armed.groups())
    last_end = last_step = 0
    for i in range(1, 5):
        begin = int(expect(rf"stepearly: begin {i} ns=(\d+)")[1])
        # The first short sleep may yield from boot, not from a Step.
        if i > 1:
            step = int(expect(r"step (\d+): .+, \d+ bytes")[1])
            if step <= last_step:
                raise ValueError("Step numbers did not increase")
            last_step = step
        end = int(expect(rf"stepearly: end {i} ns=(\d+)")[1])
        if not (last_end <= begin and begin + 20_000_000 <= end < deadline):
            raise ValueError(f"invalid BSP sleep {i}")
        last_end = end
    woke = int(expect(rf"stepearly: wake cpu={ap} ns=(\d+) rc=0")[1])
    late = woke - deadline
    if not 0 <= late <= 100_000_000:
        raise ValueError(f"AP deadline error: {late} ns")
    expect(rf"stepearly: joined ap={ap} late_ns={late}")
    expect(r"smptest: PASS")
    summary = expect(r"boot .+, (\d+) vCPUs, (\d+) steps, yields \[.*\], total .+")
    if ap >= int(summary[1]) or last_step >= int(summary[2]):
        raise ValueError("invalid CPU or final Step count")
    expect(r"smpdriver: exited Some\(0\)")
    expect(r"smpdriver: PASS")


if __name__ == "__main__":
    with open(sys.argv[1]) as log:
        check(line.rstrip() for line in log)
