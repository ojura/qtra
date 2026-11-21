"""The controller engine's identity comes from its code.

acquire() installs a module's engine only when its DesMachine::version is
higher than the installed one, so a changed engine that kept its number would
silently run against the installed engine in a live host. The header carries a
digest of its engine code beside the version (DesMachine::codeDigest), and this
test computes it again: when the code changed and the digest did not, it fails
and says to raise the version and write the new digest.
"""

import hashlib
import pathlib
import re
import unittest

HEADER = pathlib.Path(__file__).resolve().parent.parent / "include" / "agent" / "discrete_events.h"
DIGEST_LINE = re.compile(r'^\s*static const char\* codeDigest\(\) \{ return "([0-9a-f]*)"; \}\s*$')


def engine_code(text: str) -> tuple[str, str]:
    """The engine's code, from the top of the header to the end of DesMachine,
    without the digest line, and the digest that line states."""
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
    return hashlib.sha256(code.encode()).hexdigest()


class EngineIdentity(unittest.TestCase):
    def test_the_stated_digest_is_the_engines_code(self):
        code, stated = engine_code(HEADER.read_text())
        self.assertTrue(stated, "DesMachine::codeDigest() states no digest")
        version = re.search(r"enum : int \{ version = (\d+) \};", code).group(1)
        self.assertEqual(
            stated, digest(code),
            f"the engine's code in {HEADER.name} changed since engine {version}: raise "
            f"DesMachine::version and set codeDigest() to {digest(code)}")


if __name__ == "__main__":
    unittest.main()
