"""Prepare the checkout used by the delivery tests, and check its contents."""
from __future__ import annotations

from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from typing import Iterator
import unittest


@contextmanager
def delivery_checkout(source: Path, destination: Path) -> Iterator[Path]:
    """Give the test a separate copy of the working files and the same Git history.

    The build oracle compiles the module source beside agentctl using that
    checkout's build directory. The tools, C++ sources and build files must
    therefore be in the same checkout as the unit edited by the test.
    """
    git = ["git", "-C", str(source)]
    subprocess.run([*git, "worktree", "add", "--quiet", "--detach", "--no-checkout", str(destination), "HEAD"],
                   check=True)
    try:
        # Git searches tracked files for type declarations. Keep the source's
        # index entries, but read each file's contents from the working tree.
        index = subprocess.check_output([*git, "ls-files", "--stage", "-z"])
        subprocess.run(["git", "-C", str(destination), "update-index", "-z", "--index-info"], input=index, check=True)
        paths = subprocess.check_output([*git, "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                                         "--deduplicate"])
        for name in os.fsdecode(paths).split("\0"):
            original = source / name
            if name and (original.is_symlink() or original.is_file()):
                copy = destination / name
                copy.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(original, copy, follow_symlinks=False)
        yield destination
    finally:
        subprocess.run([*git, "worktree", "remove", "--force", str(destination)], check=True)


class DeliveryCheckout(unittest.TestCase):
    def test_tools_and_inputs_come_from_working_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "original"
            source.mkdir()
            git = ["git", "-C", str(source)]
            subprocess.run([*git, "init", "-q"], check=True)
            tools = source / "tools"
            tools.mkdir()
            entry = tools / "entry.py"
            entry.write_text('raise AssertionError("ran the committed tool")\n')
            removed = (tools / "removed_from_index.py", tools / "removed_from_disk.py")
            for p in removed:
                p.touch()
            subprocess.run([*git, "add", "."], check=True)
            subprocess.run([*git, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                            "commit", "-qm", "Initial tools"], check=True)

            subprocess.run([*git, "rm", "-q", str(removed[0])], check=True)
            removed[1].unlink()
            package = tools / "new_package"
            package.mkdir()
            staged = package / "staged.py"
            staged.write_text('value = "staged"\n')
            subprocess.run([*git, "add", str(staged)], check=True)
            staged.write_text('value = "working"\n')
            (package / "untracked.py").write_text('value = "untracked"\n')
            (package / "input with spaces.txt").write_text("input")
            entry.write_text('from pathlib import Path\nfrom new_package import staged, untracked\n'
                             'print(staged.value, untracked.value, Path("tools/new_package/input with spaces.txt").read_text())\n')
            destination = Path(tmp) / "copy"
            with delivery_checkout(source, destination) as tree:
                output = subprocess.check_output([sys.executable, "-E", "-B", "tools/entry.py"], cwd=tree, text=True)
                self.assertEqual(output.strip(), "working untracked input")
                self.assertEqual(subprocess.check_output(["git", "-C", str(tree), "ls-files", "--stage", "-z"]),
                                 subprocess.check_output([*git, "ls-files", "--stage", "-z"]))
                for p in removed:
                    self.assertFalse((tree / p.relative_to(source)).exists())
            self.assertFalse(destination.exists())


if __name__ == "__main__":
    unittest.main()
