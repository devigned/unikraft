# SPDX-License-Identifier: BSD-3-Clause
"""Run on x86-64 Linux with GCC and a prepared CONFIG_HYPERLIGHT_PTBOOT build.

From a writable working directory (the checkout may be read-only):
  python3 /w/unikraft/plat/hyperlight/tests/ptpool-check.py /w/app/build
The profile build's compiler and original absolute include paths must exist.
The test supplies data frames, admission predicates and simulated SMP
acknowledgments. IRQ instructions, logging and ISR memset are stubbed.
The root is never installed and the test does not use KVM.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys


def main(build):
    repo = Path(__file__).resolve().parents[3]
    flags = shlex.split((build / "libukpaging/paging.isr.o.cmd").read_text())
    if "CONFIG_HYPERLIGHT_PTBOOT=y" not in (build / "config").read_text().splitlines():
        raise SystemExit("a configured PTBOOT build is required")
    work = Path.cwd() / "ptpool-check-work"
    work.mkdir()  # Never overwrite or delete another run's work.
    env = dict(os.environ, TMPDIR=str(work))

    def run(args):
        subprocess.run(args, cwd=work, env=env, check=True)

    try:
        (work / "irq.h").write_text(
            "#include <uk/plat/pal/except.h>\n#include <uk/pal/except.h>\n"
            "#define uk_pal_save_irqf() 0UL\n"
            "#define uk_pal_restore_irqf(f) ((void)(f))\n"
        )
        (work / "stubs.c").write_text(
            "#include <string.h>\n"
            "void *memset_isr(void *p,int c,unsigned long n){return memset(p,c,n);}\n"
            "int _uk_libid_self_libukpaging;\n"
            "void _uk_printk(void){__builtin_trap();}\n"
            "void _uk_crash_explicit(void){__builtin_trap();}\n"
        )
        cc = flags[:flags.index("-c")] + [
            "-Werror", "-ffunction-sections", "-fdata-sections", "-include", "irq.h"
        ]
        sources = [
            "lib/ukpaging/paging.c", "plat/hyperlight/x86/ptpool.c",
            "plat/native/arch/x86_64/pt.c", "plat/hyperlight/tests/ptpool.c"
        ]
        objects = []
        for i, source in enumerate(sources):
            obj = f"{i}.o"
            run(cc + ["-c", str(repo / source), "-o", obj])
            objects.append(obj)
        run(["gcc", "-no-pie", "-Wl,--gc-sections", "-o", "check", *objects, "stubs.c"])
        run(["./check"])
        print("PASS: sparse attr, rollback, held sibling, deferred reuse, mixed drains")
    finally:
        shutil.rmtree(work)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
