"""One exclusive lock on a file, the one mechanism for a step or a process
that must not run twice at once: agentctl's start of a host on a socket,
every cmake and ninja step on a build tree (the build oracle,
compile_snippet.py, and the tests that run ninja there), and the launchers
and single-instance processes of the applications built on these tools.

The lock is flock(2) on the named file, created with mode 0600 when missing.
It is released when the block ends, or when the last process holding the
open file exits; a process that hands the lock to its next generation passes
the descriptor on (attempt's `inherited`).

exclusive() waits for the lock and gives the block how many milliseconds it
waited, 0 when it was free. attempt() tries once and gives the block a Lock
that says whether it got it. A holder may leave a note in the file, such as
its PID, for those that find the lock taken to read.

exclusive() refuses a lock the same process already holds instead of waiting
for itself: flock locks belong to an open file, so a second open of the same
file in the same process would block forever. attempt() needs no such check,
since it does not wait: it finds such a lock taken."""

from __future__ import annotations

import fcntl
import os
import time
from contextlib import contextmanager
from pathlib import Path
from typing import Iterator

_held: set[str] = set()


class Lock:
    """An open lock file and whether this process holds its lock."""

    def __init__(self, descriptor: int, acquired: bool):
        self.descriptor = descriptor
        self.acquired = acquired

    def note(self) -> str:
        """What the holder wrote in the file (leave_note), stripped."""
        os.lseek(self.descriptor, 0, os.SEEK_SET)
        chunks = []
        while chunk := os.read(self.descriptor, 4096):
            chunks.append(chunk)
        return b"".join(chunks).decode("utf-8", "replace").strip()

    def leave_note(self, text: str) -> None:
        """Replaces the file's contents with `text`, for those that find the
        lock taken; only the holder writes."""
        if not self.acquired:
            raise RuntimeError("only the holder of a lock leaves a note in it")
        os.ftruncate(self.descriptor, 0)
        os.lseek(self.descriptor, 0, os.SEEK_SET)
        os.write(self.descriptor, text.encode("utf-8"))


def _open(path: Path) -> tuple[str, int]:
    key = str(Path(path).absolute())
    Path(key).parent.mkdir(parents=True, exist_ok=True)
    return key, os.open(key, os.O_CREAT | os.O_RDWR, 0o600)


@contextmanager
def exclusive(path: Path) -> Iterator[float]:
    """Holds an exclusive lock on `path` for the block, and yields the
    milliseconds spent waiting for it (0.0 when nobody held it)."""
    if str(Path(path).absolute()) in _held:
        raise RuntimeError(f"this process already holds the lock {Path(path).absolute()}")
    key, descriptor = _open(path)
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


@contextmanager
def attempt(path: Path, inherited: int | None = None) -> Iterator[Lock]:
    """Tries the exclusive lock on `path` once, without waiting, and yields a
    Lock for the block: `acquired` says whether this process holds it now.
    `inherited` is a descriptor of the lock file that a previous generation
    of this process held the lock through and passed on; the lock is already
    held through it, so it is adopted as it is. The descriptor is closed when
    the block ends."""
    key = str(Path(path).absolute())
    if inherited is not None:
        descriptor, acquired = inherited, True
    else:
        key, descriptor = _open(path)
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            acquired = True
        except BlockingIOError:
            acquired = False
    if acquired:
        _held.add(key)
    try:
        yield Lock(descriptor, acquired)
    finally:
        if acquired:
            _held.discard(key)
        os.close(descriptor)
