#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Check one ordered, merged native stepdriver transcript."""
import re
import sys


def check(log, cpus):
    events = iter(line.rstrip() for line in log)

    def expect(pattern):
        for line in events:
            match = re.fullmatch(pattern, line)
            if match:
                return match
            if line.startswith(("stepfutex:", "smptest:", "smpdriver:")):
                raise ValueError(f"unexpected {line!r} while seeking {pattern}")
        raise ValueError(f"missing {pattern}")

    ap = int(expect(r"stepfutex: queued ap=([1-9]\d*) moved=1")[1])
    if ap >= cpus:
        raise ValueError("AP outside requested topology")
    expect(r"stepfutex: before-step")
    joined = int(expect(r"step ([1-9]\d*): .+, \d+ bytes")[1])
    expect(r"stepfutex: bsp-before-wake")
    expect(rf"stepfutex: joined ap={ap} wait=0 wake=1")
    expect(r"smptest: PASS")
    total = int(expect(rf"boot .+, {cpus} vCPUs, (\d+) steps, yields \[.*\], total .+")[1])
    if joined >= total:
        raise ValueError("missing final Step")
    expect(r"smpdriver: exited Some\(0\)")
    expect(r"smpdriver: PASS")


if __name__ == "__main__":
    with open(sys.argv[1]) as transcript:
        check(transcript, int(sys.argv[2]))
