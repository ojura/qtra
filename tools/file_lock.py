"""One exclusive lock on a file, held for a with-block, for the tools' steps
that must not run twice at once: agentctl's start of a host on a socket, and
every cmake and ninja step the build oracle (compile_snippet.py) runs in a
build tree, which regenerates or builds that tree.

The lock is flock(2) on the named file, created with mode 0600 when missing,
and it is released when the block ends or the process exits. The block is
given how many milliseconds the lock was waited for, 0 when it was free.

A process that asks again for a lock it holds is refused instead of waiting
for itself: flock locks belong to an open file, so a second open of the same
file in the same process would block forever."""

from __future__ import annotations

import fcntl
import os
import time
from contextlib import contextmanager
from pathlib import Path
from typing import Iterator

_held: set[str] = set()


@contextmanager
def exclusive(path: Path) -> Iterator[float]:
    """Holds an exclusive lock on `path` for the block, and yields the
    milliseconds spent waiting for it (0.0 when nobody held it)."""
    key = str(Path(path).absolute())
    if key in _held:
        raise RuntimeError(f"this process already holds the lock {key}")
    Path(key).parent.mkdir(parents=True, exist_ok=True)
    descriptor = os.open(key, os.O_CREAT | os.O_RDWR, 0o600)
    try:
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            waited = 0.0
        except BlockingIOError:
            started = time.monotonic()
            fcntl.flock(descriptor, fcntl.LOCK_EX)
            waited = (time.monotonic() - started) * 1000
        _held.add(key)
        try:
            yield waited
        finally:
            _held.discard(key)
    finally:
        os.close(descriptor)
