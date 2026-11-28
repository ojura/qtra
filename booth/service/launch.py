#!/usr/bin/env python3
"""Start, inspect, reload or stop the local party service and its native qtra stage."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request

import deps
from state_dir import DEFAULT_DATA, admin_token_file
from stage_host import MANIFEST

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parents[1]
sys.path.insert(0, str(REPO / 'tools'))
import file_lock
from agentctl import default_build_dir


def health(port):
    try:
        with urllib.request.urlopen(f'http://127.0.0.1:{port}/health', timeout=1) as response:
            return json.load(response)
    except (OSError, ValueError):
        return None


def owned_server(data, expected_port=None):
    try:
        pid = int((data / 'server.pid').read_text())
        process = Path('/proc') / str(pid)
        if process.stat().st_uid != os.getuid():
            raise RuntimeError(f'PID {pid} belongs to another user; it will not be signalled.')
        command = (process / 'cmdline').read_bytes().split(b'\0')
        # The process's command line may give the script's path relative to
        # its working directory or through a link; either way the path has to
        # resolve to this folder's server.py.
        cwd = (process / 'cwd').resolve()
        script = (ROOT / 'server.py').resolve()
        if not any(part and (cwd / os.fsdecode(part)).resolve() == script for part in command):
            raise RuntimeError(f'PID {pid} belongs to another command; it will not be signalled.')
        arguments = [part.decode() for part in command if part]
        def option(name, default):
            if name in arguments:
                return arguments[arguments.index(name) + 1]
            return next((arg.split('=', 1)[1] for arg in arguments if arg.startswith(name + '=')), default)
        actual_data = Path(option('--data', str(DEFAULT_DATA))).expanduser()
        if not actual_data.is_absolute():
            actual_data = (process / 'cwd').resolve() / actual_data
        if actual_data.resolve() != data:
            raise RuntimeError(f'PID {pid} uses a different state directory; it will not be signalled.')
        actual_port = int(option('--port', '8787'))
        if expected_port is not None and actual_port != expected_port:
            raise RuntimeError(f'The recorded service uses port {actual_port}. Use start --restart to change it, or choose a separate --data directory.')
        return pid
    except (FileNotFoundError, ProcessLookupError):
        return None


def stop_server(data, port):
    pid = owned_server(data)
    if pid is None:
        return {'stopped': False, 'reason': 'The recorded service is not running.'}
    os.kill(pid, signal.SIGINT)
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        process = Path('/proc') / str(pid)
        try:
            finished = (process / 'stat').read_text().rsplit(')', 1)[1].split()[0] == 'Z'
        except FileNotFoundError:
            finished = True
        if finished:
            (data / 'server.pid').unlink(missing_ok=True)
            return {'stopped': True, 'pid': pid}
        time.sleep(.15)
    raise RuntimeError('The service is still shutting down. Inspect server.log before retrying.')


def reload_server(data, port):
    """Hand the running service over to the code in this checkout. The service
    keeps its process and its listening socket, and its in-memory state is
    handed over to the new code."""
    pid = owned_server(data, port)
    if pid is None:
        raise RuntimeError('The recorded service is not running.')
    request = urllib.request.Request(f'http://127.0.0.1:{port}/api/admin/reload', data=json.dumps({}).encode(),
        headers={'Content-Type': 'application/json',
                 'Authorization': 'Bearer ' + admin_token_file(data).read_text().strip()})
    try:
        with urllib.request.urlopen(request, timeout=150) as response:
            accepted = json.load(response)
    except urllib.error.HTTPError as error:
        try:
            detail = json.load(error).get('error')
        except ValueError:
            detail = None
        raise RuntimeError(detail or f'The service refused the reload with HTTP {error.code}.') from None
    deadline = time.monotonic() + 120
    while time.monotonic() < deadline:
        service = (health(port) or {}).get('service') or {}
        if service.get('generation', 0) > accepted['generation']:
            return {'pid': service['pid'], 'generation': service['generation'],
                    'previousGeneration': accepted['generation'], 'handover': service.get('handover')}
        failure = service.get('reloadError') or {}
        if service.get('generation') == accepted['generation'] and failure.get('attempt') == accepted['attempt']:
            raise RuntimeError('The service kept running its current code: ' + failure.get('error', ''))
        time.sleep(.2)
    raise RuntimeError(f'The service did not report the reload within 120 s. Read {data / "server.log"}.')


# RELOAD_WAIT is how long start waits, in seconds, for the recorded service to
# answer. A reload of the service's code (reload_server, tools/pyhandover.py)
# keeps its PID and listening socket, and connections wait in the socket's
# queue until the next generation accepts them, so a service in the middle of
# a reload answers late.
RELOAD_WAIT = 30


def answering(port, pid):
    """Return the service's health, waiting up to RELOAD_WAIT seconds for an
    answer while the recorded process is still running."""
    deadline = time.monotonic() + RELOAD_WAIT
    while True:
        answer = health(port)
        if answer is not None or time.monotonic() >= deadline or not (Path('/proc') / str(pid)).exists():
            return answer
        time.sleep(.2)


def stage_build_dir(data, explicit=None):
    """Return the build directory chosen by the operator, or else the one
    recorded by the last successful start of the stage, or else the default
    build directory."""
    if explicit is not None:
        return explicit.expanduser().resolve()
    try:
        record = json.loads((data / 'qtra-host.json').read_text(encoding='utf-8'))
    except FileNotFoundError:
        return default_build_dir().resolve()
    if 'buildDir' not in record:
        return default_build_dir().resolve()
    build = Path(record['buildDir'])
    if not build.is_absolute():
        raise ValueError('The recorded native stage build directory must be absolute.')
    return build


def publish_stage(data, stage, build):
    """After agentctl up has succeeded, write the host's PID and socket and the
    build directory that recovers the host into one record."""
    path = data / 'qtra-host.json'
    temporary = path.with_suffix('.json.tmp')
    temporary.write_text(json.dumps({'pid': stage['pid'], 'socket': stage['socket'], 'buildDir': str(build)}) + '\n',
                         encoding='utf-8')
    os.replace(temporary, path)


def start_stage(data, args):
    """Bring the party's modules up in the host on the party's socket through
    agentctl up, and agentctl starts a host on that socket first when one is
    not running there. A module without a predecessor starts from the
    manifest's defaults and request. Every other module comes up with the
    state handed over by its predecessor, plus the defaults missing from that
    state.

    agentctl up replaces a set of changed modules that includes the stage or
    the audio module without releasing them only when the whole change is
    confined to their draw routines. For any other such set it keeps the
    running modules and reports them as coordinated-refused. With
    args.release_first set, it releases the changed modules first and then
    installs their new generations (booth/docs/stage.md, "Replacing modules
    in a running host")."""
    runtime = Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}'))
    socket = (runtime if runtime.is_dir() else data) / 'larics-dj-qtra.sock'
    variables = {'stateFile': str(data / 'state.json'), 'baseUrl': f'http://127.0.0.1:{args.port}',
                 'commandsFile': str(REPO / 'booth/plugins/magic-commands.json'), 'python': sys.executable,
                 'windowToggleScript': str(ROOT / 'window_toggle.py'), 'dataDir': str(data)}
    if args.fullscreen:
        variables['fullscreen'] = True
    if args.panel:
        variables['panel'] = True
    command = [sys.executable, str(REPO / 'tools/agentctl.py'), '--socket', str(socket), '--timeout', '30', '--compact',
               'up', str(MANIFEST), '--log', str(data / 'qtra.log'),
               '--pid-file', str(data / 'qtra.pid'), '--stash-file', str(data / 'qtra-stash.json')]
    if args.release_first:
        command.append('--release-first')
    build = stage_build_dir(data, args.build_dir)
    command += ['--build-dir', str(build)]
    for name, value in variables.items():
        command += ['--var', f'{name}={json.dumps(value) if isinstance(value, bool) else value}']
    process = subprocess.run(command, cwd=REPO, capture_output=True, text=True)
    if not process.stdout.strip():
        raise RuntimeError('The request service is running, but the native stage needs attention: ' + process.stderr.strip())
    stage = json.loads(process.stdout)
    if process.returncode:
        failed_checks = [c for c in (stage.get('checks') or {}).get('results', []) if c.get('outcome') == 'failed']
        modules = [{key: row[key] for key in ('path', 'action', 'id', 'installed', 'mode', 'error', 'note') if key in row}
                   for row in stage.get('modules', [])]
        report = {'exitCode': process.returncode, 'modules': modules, 'failedChecks': failed_checks}
        for key in ('error', 'note'):
            if key in stage:
                report[key] = stage[key]
        if any(row.get('mode') == 'coordinated-refused' for row in modules):
            report['retry'] = ('The running modules were kept. To replace them by releasing them first, '
                               'run launch.py start --release-first.')
        raise RuntimeError('The request service is running, but the native stage needs attention: '
                           + json.dumps(report, ensure_ascii=False))
    # Only this launcher knows which host runs the party's stage, so it records
    # the host here (qtra-host.json). The desk reads the record and asks the
    # host for everything else.
    publish_stage(data, stage, build)
    toggle = subprocess.run([sys.executable, str(ROOT / 'window_toggle.py'), 'start', '--data', str(data),
                             '--socket', str(socket)], capture_output=True, text=True, timeout=8)
    stage['windowToggle'] = json.loads(toggle.stdout) if toggle.returncode == 0 else {'ok': False, 'error': toggle.stderr.strip()}
    return stage


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', nargs='?', choices=['start', 'status', 'stop', 'reload'], default='start')
    parser.add_argument('--data', type=Path, default=DEFAULT_DATA)
    parser.add_argument('--port', type=int, default=8787)
    parser.add_argument('--request-url', help='Guest-facing URL when a specific address is required.')
    parser.add_argument('--restart', action='store_true')
    parser.add_argument('--service-only', action='store_true')
    parser.add_argument('--build-dir', type=Path, help='Build tree for the native stage host and its manifest modules')
    parser.add_argument('--fullscreen', action='store_true')
    parser.add_argument('--panel', action='store_true')
    parser.add_argument('--release-first', action='store_true',
                        help='Release the changed stage modules before their new generations are installed '
                             '(agentctl up --release-first). A change to the stage or the audio module beyond '
                             'their draw routines needs this option.')
    args = parser.parse_args()
    data = args.data.expanduser().resolve()
    data.mkdir(parents=True, exist_ok=True)
    with file_lock.exclusive(data / 'launch.lock'):
        pid = owned_server(data, None if args.restart or args.action == 'stop' else args.port)
        if args.action == 'status':
            print(json.dumps({'pid': pid, 'service': health(args.port), 'stateFile': str(data / 'state.json')}, indent=2))
            return
        if args.action == 'stop':
            print(json.dumps(stop_server(data, args.port), indent=2))
            return
        if args.action == 'reload':
            result = reload_server(data, args.port)
            # The window switcher reloads its code the same way (window_toggle.py reload).
            toggle = subprocess.run([sys.executable, str(ROOT / 'window_toggle.py'), 'reload', '--data', str(data)],
                                    capture_output=True, text=True, timeout=60)
            result['windowToggle'] = json.loads(toggle.stdout) if toggle.returncode == 0 else {'ok': False, 'error': toggle.stderr.strip()}
            print(json.dumps(result, indent=2))
            return
        if args.restart and pid:
            stop_server(data, args.port)
            pid = None
        reused = pid is not None
        if reused and answering(args.port, pid) is None:
            raise RuntimeError(f'The recorded service, PID {pid}, did not answer within {RELOAD_WAIT} s. Read '
                               f'{data / "server.log"}; when it is hung rather than reloading, start --restart replaces it.')
        if pid is None:
            if health(args.port) is not None:
                raise RuntimeError(f'Port {args.port} already has a service without this PID record. Check it before starting another.')
            env = deps.environment()
            with (data / 'server.log').open('a') as log:
                child = subprocess.Popen([sys.executable, '-u', str(ROOT / 'server.py'),
                    '--data', str(data), '--port', str(args.port)], cwd=REPO,
                    stdout=log, stderr=subprocess.STDOUT, env=env, start_new_session=True)
            pid = child.pid
            (data / 'server.pid').write_text(str(pid))
            try:
                deadline = time.monotonic() + 10
                while health(args.port) is None:
                    if child.poll() is not None or time.monotonic() > deadline:
                        raise RuntimeError(f'The request service did not start. Read {data / "server.log"}.')
                    time.sleep(.15)
                if child.poll() is not None:
                    raise RuntimeError(f'The new service exited. Read {data / "server.log"}.')
            except BaseException:
                if child.poll() is None:
                    child.send_signal(signal.SIGINT)
                    try:
                        child.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        child.terminate()
                        try:
                            child.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            child.kill()
                            child.wait()
                if (data / 'server.pid').read_text().strip() == str(child.pid):
                    (data / 'server.pid').unlink()
                raise
        if args.request_url:
            request = urllib.request.Request(f'http://127.0.0.1:{args.port}/api/admin/configure',
                data=json.dumps({'requestUrl': args.request_url}).encode(),
                headers={'Content-Type': 'application/json', 'Authorization': 'Bearer ' + admin_token_file(data).read_text().strip()})
            with urllib.request.urlopen(request, timeout=10) as response:
                json.load(response)
        result = {'pid': pid, 'reused': reused, 'service': health(args.port), 'stateFile': str(data / 'state.json')}
        if not args.service_only:
            result['stage'] = start_stage(data, args)
        state = json.loads((data / 'state.json').read_text())
        result['requestUrl'] = state['requestUrl']
        print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1)
