"""This module locates the manifest of the booth's stage host and reads the
host's hello name from it.

booth/stage/modules.json contains the name of the host binary, the name
reported in the host's hello, and the stage's modules. The launcher hands the
manifest to agentctl up. The desk and the window toggle helper read the hello
name from it to recognise the stage's host on a socket.
"""
from __future__ import annotations

import json
from pathlib import Path

MANIFEST = Path(__file__).resolve().parents[1] / 'stage' / 'modules.json'


def host_name() -> str:
    """Return the name reported in the stage host's hello."""
    return json.loads(MANIFEST.read_text(encoding='utf-8'))['name']
