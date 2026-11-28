"""The booth's wait texts have one table (WaitWords in booth/stage/stage.cpp),
and every wait text in the stage's source is an entry of that table and is
written only there. A wait text is shown only through a wait (ShownWait or the
lyrics card's scene::Fade::Wait), and booth/tests/test_stage.py checks that at
run time. This test reads the source and does not need a host."""
import re
import unittest
from pathlib import Path

STAGE = Path(__file__).resolve().parents[1] / "stage" / "stage.cpp"
LITERAL = re.compile(r'QStringLiteral\("((?:[^"\\]|\\.)*)"\)')
# A wait text begins with one of these verbs, and the verb says what is being
# done while the screen waits.
WAIT_VERBS = ("Čekam", "Čekamo", "Učitavam", "Provjeravam", "Šaljem", "Tražim", "Vraćam")


def wait_table(source):
    start = source.index("namespace WaitWords {")
    end = source.index("} // namespace WaitWords")
    return start, end, LITERAL.findall(source[start:end])


class WaitWordsTest(unittest.TestCase):
    def test_every_wait_text_is_in_the_table_and_written_only_there(self):
        source = STAGE.read_text(encoding="utf-8")
        start, end, table = wait_table(source)
        self.assertTrue(table, "the stage has no table of wait texts")
        self.assertEqual(len(table), len(set(table)), "a wait text is in the table twice")
        strays = []
        for match in LITERAL.finditer(source):
            if start <= match.start() < end:
                continue
            text = match.group(1)
            if text in table or text.startswith(WAIT_VERBS):
                strays.append((source.count("\n", 0, match.start()) + 1, text))
        self.assertEqual(strays, [], "wait texts written outside WaitWords, which then bypass its wait")


if __name__ == "__main__":
    unittest.main()
