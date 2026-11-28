"""The digest stated in discrete_events.h matches the controller engine's code.

acquire() installs a module's engine only when its DesMachine::version is
higher than the installed one. A module whose engine code changed while its
version stayed the same therefore runs against the installed engine in a live
host, and the port only records the mismatch in Des::engineMismatches. The
header contains a digest of its engine code next to the version
(DesMachine::codeDigest), and this test computes the digest again. When the
code has changed and the stated digest has not, the test fails with a message
that says to raise the version and write the new digest. The digest is
computed without comments and with whitespace collapsed (declarations_digest
in tools/module_interface.py), so a comment edit in the engine does not ask
for a new version.
"""

import pathlib
import re
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
HEADER = ROOT / "include" / "agent" / "discrete_events.h"
DIGEST_LINE = re.compile(r'^\s*static const char\* codeDigest\(\) \{ return "([0-9a-f]*)"; \}\s*$')

sys.path.insert(0, str(ROOT / "tools"))
from module_interface import declarations_digest  # noqa: E402


def engine_code(text: str) -> tuple[str, str]:
    """Return the engine's code, from the top of the header to the end of
    DesMachine without the digest line, and the digest stated on that line."""
    lines = text.splitlines(keepends=True)
    start = next(i for i, line in enumerate(lines) if line.startswith("class DesMachine "))
    end = next(i for i in range(start, len(lines)) if lines[i].startswith("};"))
    stated = ""
    kept = []
    for line in lines[:end + 1]:
        match = DIGEST_LINE.match(line)
        if match:
            stated = match.group(1)
            continue
        kept.append(line)
    return "".join(kept), stated


def digest(code: str) -> str:
    return declarations_digest(code)


class EngineIdentity(unittest.TestCase):
    def test_the_stated_digest_is_the_engines_code(self):
        code, stated = engine_code(HEADER.read_text())
        self.assertTrue(stated, "DesMachine::codeDigest() does not state a digest")
        version = re.search(r"enum : int \{ version = (\d+) \};", code).group(1)
        self.assertEqual(
            stated, digest(code),
            f"the engine's code in {HEADER.name} changed since engine {version}: raise "
            f"DesMachine::version and set codeDigest() to {digest(code)}")

    def test_a_comment_edit_leaves_the_digest_as_it_is(self):
        code, _ = engine_code(HEADER.read_text())
        edited = code.replace("class DesMachine ", "// A comment added by the test.\n/* And a block\n   comment. */\nclass DesMachine ", 1)
        self.assertNotEqual(edited, code)
        self.assertEqual(digest(edited), digest(code))

    def test_a_code_edit_changes_the_digest(self):
        code, _ = engine_code(HEADER.read_text())
        edited = re.sub(r"enum : int \{ version = (\d+) \};",
                        lambda m: f"enum : int {{ version = {int(m.group(1)) + 1} }};", code, count=1)
        self.assertNotEqual(edited, code)
        self.assertNotEqual(digest(edited), digest(code))


if __name__ == "__main__":
    unittest.main()
