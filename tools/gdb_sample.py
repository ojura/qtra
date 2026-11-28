#!/usr/bin/env python3
"""Sample one thread's stack in a running process with gdb, and count where
it spends its time.

    python3 tools/gdb_sample.py PID --count 120

For each sample the tool attaches gdb in batch mode, takes the thread's
backtrace, detaches, and then waits --interval seconds. It prints the
functions seen most often anywhere on the stack (inclusive), the functions
seen most often at the top of the stack (leaf), and the most common stack
prefixes of up to five frames. The tool works where perf is not permitted
(kernel.perf_event_paranoid above 2).

Attaching needs ptrace permission. Under Yama's ptrace_scope 1, a process can
be traced by its ancestors, by a process with CAP_SYS_PTRACE, and by a tracer
allowed by the process through prctl(PR_SET_PTRACER). tools/ptracer_any.py
starts a program that allows any tracer. gdb numbers the main thread 1, and in
a Qt application the main thread is the GUI thread.
"""
from __future__ import annotations

import argparse
import collections
import subprocess
import time


def frames_of(output: str) -> list[str]:
    frames = []
    for line in output.splitlines():
        if not line.startswith('#'):
            continue
        body = line.split(' in ', 1)[1] if ' in ' in line else line.split(None, 1)[1]
        frames.append(body.split(' (')[0].split(' from ')[0].strip())
    return frames


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('pid', type=int)
    parser.add_argument('--thread', type=int, default=1, help="gdb's thread number; 1 is the main thread")
    parser.add_argument('--count', type=int, default=40)
    parser.add_argument('--interval', type=float, default=0.07)
    parser.add_argument('--depth', type=int, default=40)
    args = parser.parse_args(argv)
    inclusive, leaf, stacks = collections.Counter(), collections.Counter(), collections.Counter()
    taken = 0
    for _ in range(args.count):
        result = subprocess.run(['gdb', '-q', '-batch', '-p', str(args.pid), '-ex', f'thread {args.thread}',
                                 '-ex', f'bt {args.depth}'], capture_output=True, text=True, timeout=60)
        frames = frames_of(result.stdout)
        if frames:
            taken += 1
            leaf[frames[0]] += 1
            for name in set(frames):
                inclusive[name] += 1
            stacks[' <- '.join(frames[:5])] += 1
        time.sleep(args.interval)
    print(f'{taken} of {args.count} samples had a stack')
    print('inclusive:')
    for name, n in inclusive.most_common(60):
        print(f'{n:4d} {name[:160]}')
    print('leaf:')
    for name, n in leaf.most_common(25):
        print(f'{n:4d} {name[:160]}')
    print('stacks:')
    for name, n in stacks.most_common(15):
        print(f'{n:4d} {name[:200]}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
