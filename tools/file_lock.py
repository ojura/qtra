"""Hold an exclusive lock on a file. This module is the single mechanism for
every step or process that must not run twice at once: agentctl's start of a
host on a socket, every cmake and ninja step on a build tree (the build oracle
in compile_snippet.py, and the tests that run ninja in a build tree), and the
launchers and single-instance processes of the applications built on these
tools.

The lock is flock(2) on the file at the given path, and the file is created
with mode 0600 if it does not exist. The lock is released when the block
ends, or when the last process that holds the open file exits. A process that
hands the lock to its next generation passes the descriptor on (attempt's
`inherited`).

exclusive() waits for the lock and yields to the block the number of
milliseconds it waited, 0 when the lock was free. attempt() tries once and
yields a Lock whose `acquired` is True when it got the lock. A holder may
leave a note in the file, such as its PID, so that a process that finds the
lock taken can read it.

exclusive() refuses a lock already held by this process, so that it does not
wait for itself: an flock lock belongs to an open file description, so a
second open of the same file in the same process would wait forever.
attempt() does not need that check because it does not wait: it reports such
a lock as taken."""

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
        """Return the note written into the file by the holder (leave_note),
        with surrounding whitespace stripped."""
        os.lseek(self.descriptor, 0, os.SEEK_SET)
        chunks = []
        while chunk := os.read(self.descriptor, 4096):
            chunks.append(chunk)
        return b"".join(chunks).decode("utf-8", "replace").strip()

    def leave_note(self, text: str) -> None:
        """Replace the file's contents with `text`, so that a process that
        finds the lock taken can read it. Only the holder writes a note; for
        any other caller this raises RuntimeError."""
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
    """Hold an exclusive lock on `path` for the block, and yield the
    milliseconds spent waiting for it (0.0 when the lock was free)."""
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
    """Try the exclusive lock on `path` once, without waiting, and yield a Lock
    for the block. Its `acquired` is True when this process now holds the
    lock. `inherited` is a descriptor of the lock file, passed on by a previous
    generation of this process that held the lock through it. The lock is
    already held through that descriptor, so attempt() takes it over as it is,
    without calling flock again. The descriptor is closed when the block
    ends."""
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
