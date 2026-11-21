"""Where the booth's installed dependencies are.

All three folders are in the build directory of the clone's main checkout, and
worktrees of the clone use them too, so the service, its helpers and the
booth's tests find them from any worktree.

- build/party-deps holds the Python packages the service and its helpers
  import, listed in requirements.txt beside this file:

      python3 -m pip install --target build/party-deps -r booth/service/requirements.txt

  BOOTH_PYTHON_DEPS names another folder for them.
- build/party-voice-deps holds edge_tts and its packages, listed in
  voice-requirements.txt. Only the edge_tts process the neural voice runs has
  this folder on its import path, so its packages never take the place of the
  system's or the service's own:

      python3 -m pip install --target build/party-voice-deps -r booth/service/voice-requirements.txt

  BOOTH_VOICE_DEPS names another folder for them.
- build/party-audio-deps holds the eSpeak NG command dedications fall back to
  when the neural voice fails, where the system has none.

Run this file to print the Python folder; the booth's ctest entries read it
that way.
"""
from __future__ import annotations

import os
from pathlib import Path
import sys

REPO = Path(__file__).resolve().parents[2]


def main_checkout(repo: Path | None = None) -> Path:
    """The clone's main checkout, read from git's files without running git
    (gitrepository-layout(5)): a worktree's .git file names its git directory,
    whose commondir file leads to the clone's common git directory, which sits
    in the main checkout. A checkout whose .git is a directory is the main one,
    and so is any checkout these files do not describe."""
    repo = REPO if repo is None else repo
    marker = repo / '.git'
    try:
        if not marker.is_file():
            return repo
        gitdir = Path(marker.read_text(encoding='utf-8').removeprefix('gitdir:').strip())
        gitdir = gitdir if gitdir.is_absolute() else repo / gitdir
        common = Path((gitdir / 'commondir').read_text(encoding='utf-8').strip())
        common = (common if common.is_absolute() else gitdir / common).resolve()
    except (OSError, ValueError):
        return repo
    return common.parent if common.name == '.git' else repo


def python_folder() -> Path:
    named = os.environ.get('BOOTH_PYTHON_DEPS')
    return Path(named) if named else main_checkout() / 'build' / 'party-deps'


def voice_folder() -> Path:
    named = os.environ.get('BOOTH_VOICE_DEPS')
    return Path(named) if named else main_checkout() / 'build' / 'party-voice-deps'


def voice_environment(base: dict | None = None) -> dict:
    """A copy of `base` (this process's environment by default) whose
    PYTHONPATH is the voice folder alone, for the edge_tts process."""
    env = dict(os.environ if base is None else base)
    env['PYTHONPATH'] = str(voice_folder())
    return env


def audio_tool(name: str) -> Path:
    return main_checkout() / 'build' / 'party-audio-deps' / 'usr' / 'bin' / name


def has_package(name: str, folder: Path | None = None) -> bool:
    """Whether `folder` (the Python folder by default) holds the package
    `name`, without importing it."""
    return ((python_folder() if folder is None else folder) / name / '__init__.py').is_file()


def use() -> None:
    """Put the Python folder first on this process's import path."""
    folder = str(python_folder())
    if folder not in sys.path:
        sys.path.insert(0, folder)


def environment(base: dict | None = None) -> dict:
    """A copy of `base` (this process's environment by default) whose
    PYTHONPATH starts with the Python folder, for a child process."""
    env = dict(os.environ if base is None else base)
    folder = str(python_folder())
    parts = [part for part in env.get('PYTHONPATH', '').split(os.pathsep) if part and part != folder]
    env['PYTHONPATH'] = os.pathsep.join([folder, *parts])
    return env


if __name__ == '__main__':
    print(python_folder())
