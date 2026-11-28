#!/usr/bin/env python3
"""Run a Python file inside a running Python process, in its main thread.

The target does not need an agent of its own, so this tool can put code into
a Python process that was started before the tooling meant to change it
existed. gdb attaches for a moment, maps one page into the process, writes a
short bootstrap there, asks the interpreter through Py_AddPendingCall to run
the bootstrap in the main thread at its next safe point, and detaches. While
the target is stopped, the tool does not call the target's malloc. The
bootstrap catches every exception and prints a failure to the target's
stderr, so an exception raised by the file does not reach the target's own
code. The file runs with __name__ '__pyattach__' and a dict `attach_args`
parsed from --args. It runs when the main thread next executes Python
bytecode, so a main thread blocked in one long C call delays it.

Attaching needs ptrace permission. Under kernel.yama.ptrace_scope 1, the
tracer is the gdb started by this tool, and that gdb is not an ancestor of the
target. It may therefore trace a process that allowed it with PR_SET_PTRACER,
and any other process only with CAP_SYS_PTRACE. --via
runs gdb through a command that has CAP_SYS_PTRACE, such as a root channel
approved by the user. The value of --via is a shell command, and {command} in
it is replaced by the quoted gdb command line.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

# When this file runs as a script, it registers itself as the module pyattach,
# so a module that imports pyattach gets this module, not a second copy.
if __name__ == '__main__':
    sys.modules.setdefault('pyattach', sys.modules[__name__])

PAGE = 4096

GDB_SCRIPT = '''
import gdb
page = int(gdb.parse_and_eval('(long) mmap(0, {page}, 3, 0x22, -1, 0)'))
if page in (0, -1):
    raise gdb.GdbError('mmap failed in the target')
gdb.selected_inferior().write_memory(page, bytes.fromhex('{boot}') + b'\\0')
result = int(gdb.parse_and_eval('(int) Py_AddPendingCall((int (*)(void *)) PyRun_SimpleString, (void *) %d)' % page))
print('pyattach scheduled', result)
'''


def bootstrap(path: Path, arguments: dict) -> bytes:
    """Return the Python source to be run by PyRun_SimpleString in the target.
    The source catches every exception, so the pending call always returns
    0."""
    text = (
        'try:\n'
        f' exec(compile(open({str(path)!r}).read(), {str(path)!r}, "exec"),'
        f' {{"__name__": "__pyattach__", "__file__": {str(path)!r},'
        f' "attach_args": __import__("json").loads({json.dumps(arguments)!r})}})\n'
        'except BaseException as error:\n'
        ' try:\n'
        '  import sys, traceback\n'
        f'  print("[pyattach] " + {str(path)!r} + " failed:\\n" + "".join(traceback.format_exception(error)),'
        ' file=sys.stderr, flush=True)\n'
        ' except BaseException:\n'
        '  pass\n')
    data = text.encode()
    if len(data) >= PAGE:
        raise ValueError(f'The bootstrap needs {len(data)} bytes; pass less data through --args.')
    return data


def ptrace_block(pid: int) -> str | None:
    """Return what keeps this user from attaching to `pid` without --via, or
    None when an attach may work. Under ptrace_scope 1, an attach works only
    when the target allowed it with PR_SET_PTRACER, and /proc does not show
    that setting, so the function returns None for every process of this
    user."""
    if os.geteuid() == 0:
        return None
    try:
        scope = int(Path('/proc/sys/kernel/yama/ptrace_scope').read_text())
    except (OSError, ValueError):
        scope = 0
    try:
        owner = Path(f'/proc/{pid}').stat().st_uid
    except OSError:
        return f'There is no process {pid}.'
    if owner != os.getuid():
        return f'Process {pid} belongs to another user; attaching needs CAP_SYS_PTRACE (--via).'
    if scope >= 2:
        return f'kernel.yama.ptrace_scope is {scope}; attaching needs CAP_SYS_PTRACE (--via).'
    return None


def refusal(pid: int) -> str:
    try:
        scope = int(Path('/proc/sys/kernel/yama/ptrace_scope').read_text())
    except (OSError, ValueError):
        scope = 0
    if scope == 1 and os.geteuid() != 0:
        return (f'kernel.yama.ptrace_scope is 1, so gdb may attach to process {pid} only if the process allowed '
                'it with PR_SET_PTRACER, or through --via with CAP_SYS_PTRACE.')
    return ptrace_block(pid) or ''


def attach(pid: int, path: Path, arguments: dict | None = None, *, via: str | None = None, timeout: float = 60) -> dict:
    path = Path(path).resolve()
    if not path.is_file():
        raise ValueError(f'There is no file {path}.')
    boot = bootstrap(path, arguments or {})
    with tempfile.TemporaryDirectory(prefix='pyattach-') as folder:
        script = Path(folder) / 'attach.py'
        script.write_text(GDB_SCRIPT.replace('{page}', str(PAGE)).replace('{boot}', boot.hex()))
        os.chmod(folder, 0o755)
        script.chmod(0o644)
        command = ['gdb', '-p', str(pid), '-batch', '-nx', '-x', str(script)]
        if via:
            run = subprocess.run(['sh', '-c', via.replace('{command}', shlex.quote(shlex.join(command)))],
                                 capture_output=True, text=True, timeout=timeout)
        else:
            run = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
    output = run.stdout + run.stderr
    scheduled = next((line for line in output.splitlines() if line.startswith('pyattach scheduled')), None)
    if run.returncode or scheduled is None or scheduled.split()[-1] != '0':
        detail = '\n'.join(line for line in output.splitlines() if line.strip())[-1500:]
        block = None if via else refusal(pid)
        raise RuntimeError((block + '\n' if block else '') + f'gdb could not schedule the file in {pid}:\n{detail}')
    return {'pid': pid, 'file': str(path), 'scheduled': True, 'via': via}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('pid', type=int)
    parser.add_argument('file', type=Path, help='the Python file to run in the target')
    parser.add_argument('--args', default='{}', help='a JSON object the file reads as attach_args')
    parser.add_argument('--via', help='shell command that runs {command} with CAP_SYS_PTRACE')
    parser.add_argument('--timeout', type=float, default=60)
    options = parser.parse_args()
    arguments = json.loads(options.args)
    if not isinstance(arguments, dict):
        parser.error('--args must be a JSON object')
    if not options.via:
        block = ptrace_block(options.pid)
        if block:
            print(block, file=sys.stderr)
            return 2
    try:
        print(json.dumps(attach(options.pid, options.file, arguments, via=options.via, timeout=options.timeout)))
    except (RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
