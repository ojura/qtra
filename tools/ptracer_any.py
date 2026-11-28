#!/usr/bin/env python3
"""Run a program that any process of the same user may trace.

    python3 tools/ptracer_any.py /path/to/program [arguments...]

Under Yama's ptrace_scope 1, an unprivileged gdb can attach only to its own
descendants and to processes that allowed it. This tool calls
prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY) and then executes the program in the
same process, so the setting applies to the program, and gdb (for example
through tools/gdb_sample.py) can attach to it from any process of the same
user. The program keeps the PID of this process and gets the arguments given
here and the inherited environment; the ptracer setting is the only change.

A host that is already running without this setting can be traced by a
process with CAP_SYS_PTRACE, such as one run by root. Code running inside the
host, such as a snippet loaded through its agent, can also make the same
prctl call for the host process.
"""
from __future__ import annotations

import ctypes
import os
import sys

PR_SET_PTRACER = 0x59616D61
PR_SET_PTRACER_ANY = ctypes.c_ulong(-1)


def main(argv: list[str]) -> int:
    if not argv:
        sys.exit('usage: ptracer_any.py PROGRAM [ARGUMENTS...]')
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0) != 0:
        sys.exit(f'prctl failed: {os.strerror(ctypes.get_errno())}')
    os.execv(argv[0], argv)
    return 0  # not reached


if __name__ == '__main__':
    raise SystemExit(main(sys.argv[1:]))
