"""The booth's stage host, as its manifest describes it.

booth/stage/modules.json names the host binary, the name the host's hello
reports and the stage's modules. The launcher hands it to agentctl up; the desk
and the window toggle helper read the hello name from it to recognise the
stage's host on a socket.
"""
from __future__ import annotations

import json
from pathlib import Path

MANIFEST = Path(__file__).resolve().parents[1] / 'stage' / 'modules.json'


def host_name() -> str:
    """The name the stage host's hello reports."""
    return json.loads(MANIFEST.read_text(encoding='utf-8'))['name']
