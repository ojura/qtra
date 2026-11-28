#!/usr/bin/env python3
"""Measure the live stage: frame rate, process and GUI-thread CPU, and the
scene's own timings, act by act.

    python3 booth/stage/measure.py act:kolo kolo act:tram tram act:auto

Each argument is a step:
- act:NAME switches the dance to that act (act:auto returns the dance to its
  rotation of acts);
- hide:OBJECT and show:OBJECT hide or show a widget by object name, for
  example hide:partyDance to measure the stage's cost without the dance;
- any other word takes a sample over the --seconds interval and prints it on
  one line, labelled with that word.

A sample reads the stage's status before and after the interval: the number
of frames drawn by the shared scene (fps), the overlay's repaints, the scene's
raster and per-phase timings, and, from /proc, the CPU time used by the host
process and by its GUI thread. It also prints the load average, because
AGENTS.md asks for every frame rate to be reported with the load average:
other agents' software-rendered test hosts load the machine heavily.

The host is the one recorded by the launcher in qtra-host.json. The stage and
the dance are the generations reported as installed by the host, found by the
file names given in booth/stage/modules.json.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

BOOTH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BOOTH.parent / 'tools'))
sys.path.insert(0, str(BOOTH / 'service'))

from agentctl import AgentClient, current_generation, loaded_snippet_modules, recorded_executor, run_snippet  # noqa: E402
from state_dir import DEFAULT_DATA  # noqa: E402

MANIFEST = BOOTH / 'stage' / 'modules.json'
TICK = os.sysconf('SC_CLK_TCK')


def module_name(client: AgentClient, stem: str) -> str:
    """Return the descriptor name of the loaded modules whose file name starts
    with `stem`. A reload loads a module under <stem>-<digest>.so, so every
    generation of the module matches, and all of them must have one descriptor
    name."""
    names = {m.get('name') for m in loaded_snippet_modules(client)
             if Path(str(m.get('path', ''))).name.startswith(stem)}
    names.discard(None)
    if len(names) != 1:
        raise SystemExit(f'expected one module name for {stem}, found {sorted(names)}')
    return names.pop()


def manifest_stem(part: str) -> str:
    """Return the stem of the first module file in the manifest whose stem ends
    with `part`."""
    for module in json.loads(MANIFEST.read_text(encoding='utf-8'))['modules']:
        stem = Path(module['path']).stem
        if stem.endswith(part):
            return stem
    raise SystemExit(f'{MANIFEST} does not list a module ending in {part}')


class Stage:
    def __init__(self, client: AgentClient):
        self.client = client
        self.stage = module_name(client, manifest_stem('party_stage'))
        self.dance = module_name(client, manifest_stem('party_dance'))

    def run(self, name: str, request: dict) -> dict:
        module, found = current_generation(self.client, name)
        if module is None:
            raise SystemExit(f'{name}: {found}')
        ran = run_snippet(self.client, str(module['id']), recorded_executor(module), request, None, 25)
        data = (ran.get('finished') or {}).get('data') or {}
        return data.get('result') or {}


def cpu_seconds(stat: Path) -> float:
    fields = stat.read_text().rsplit(')', 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / TICK


def sample(stage: Stage, pid: int, seconds: float) -> dict:
    st0 = stage.run(stage.stage, {}); s0 = st0.get('sceneDepth', {})
    p0, g0, t0 = cpu_seconds(Path(f'/proc/{pid}/stat')), cpu_seconds(Path(f'/proc/{pid}/task/{pid}/stat')), time.monotonic()
    time.sleep(seconds)
    st1 = stage.run(stage.stage, {}); s1 = st1.get('sceneDepth', {})
    p1, g1, t1 = cpu_seconds(Path(f'/proc/{pid}/stat')), cpu_seconds(Path(f'/proc/{pid}/task/{pid}/stat')), time.monotonic()
    dt = t1 - t0
    return {
        'fps': round((s1.get('frames', 0) - s0.get('frames', 0)) / dt, 1),
        'overlay/s': round((int(st1.get('paintCount', 0)) - int(st0.get('paintCount', 0))) / dt, 1),
        'cpu%': round((p1 - p0) / dt * 100), 'gui%': round((g1 - g0) / dt * 100),
        'raster/s': round((s1.get('rasterFrames', 0) - s0.get('rasterFrames', 0)) / dt, 1),
        'rasterMs': round(s1.get('rasterMs', 0), 1), 'rasterPx': s1.get('rasterPixels'),
        'actors': len(s1.get('actors', [])),
        'ms': {k: round(v, 2) for k, v in s1.get('timingMs', {}).items()},
        'overlayMs': round(st1.get('overlayPaintMs', 0), 2), 'layers': st1.get('overlayLayerPaints'),
        'load': [round(x, 2) for x in os.getloadavg()],
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('steps', nargs='*', default=['now'])
    parser.add_argument('--data', type=Path, default=DEFAULT_DATA, help='the launcher state folder holding qtra-host.json')
    parser.add_argument('--socket', help='the host socket, instead of the one qtra-host.json records')
    parser.add_argument('--seconds', type=float, default=6.0)
    args = parser.parse_args(argv)
    socket = args.socket or json.loads((args.data / 'qtra-host.json').read_text(encoding='utf-8'))['socket']
    with AgentClient(socket, timeout=30) as client:
        pid = int(client.request('hello', {})['pid'])
        stage = Stage(client)
        for step in args.steps:
            if step.startswith(('hide:', 'show:')):
                verb, name = step.split(':', 1)
                client.request('object.invoke', {'objectName': name, 'method': verb})
                time.sleep(1.5)
            elif step.startswith('act:'):
                stage.run(stage.dance, {'act': step[4:]})
                time.sleep(2)
            else:
                print(step, json.dumps(sample(stage, pid, args.seconds)), flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
