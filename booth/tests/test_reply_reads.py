"""Every read of a network reply in the stage and its desk goes through
replyBody, directly or through readBounded, and every reply released by its
owner goes through dropReply (booth/stage/stage.cpp); the cover reader shared
by the other booth modules (booth/stage/covers.h) and the song orbits that use
it (booth/stage/song_orbits.cpp) follow the same rule. An aborted reply is
closed, and reading it is a fault reported by Qt on the host's output
("QIODevice::read: device not open"). A handler that runs for a reply released
by its owner reads such a closed reply, so dropReply cuts the reply's handlers
before it aborts the reply. This test reads the source and does not need a
host."""
import re
import unittest
from pathlib import Path

STAGE = Path(__file__).resolve().parents[1] / "stage"
# Each file, and the file that defines the replyBody and dropReply it uses.
SOURCES = {"stage.cpp": "stage.cpp", "covers.h": "covers.h", "song_orbits.cpp": "covers.h"}


def function_body(source, signature):
    start = source.index(signature)
    open_brace = source.index("{", start)
    depth, i = 0, open_brace
    while True:
        depth += {"{": 1, "}": -1}.get(source[i], 0)
        i += 1
        if depth == 0:
            return start, i


class ReplyReadsTest(unittest.TestCase):
    def test_a_reply_is_read_and_let_go_only_through_the_shared_functions(self):
        for name, owner in SOURCES.items():
            with self.subTest(source=name):
                self.check(STAGE / name, (STAGE / name) == (STAGE / owner))

    def check(self, path, defines):
        source = path.read_text(encoding="utf-8")
        body = function_body(source, "QByteArray replyBody(QNetworkReply* reply") if defines else (0, 0)
        drop = function_body(source, "void dropReply(QNetworkReply* reply, QObject* owner)") if defines else (0, 0)
        line = lambda at: source.count("\n", 0, at) + 1
        reads = [line(m.start()) for m in re.finditer(r"->readAll\(\)|reply->read\(|->read\(", source)
                 if not body[0] <= m.start() < body[1]]
        self.assertEqual(reads, [], "a reply is read outside replyBody")
        # An abort outside dropReply is a reply's own handler that stops an
        # oversized body. The reply's finished handler then runs, and replyBody
        # returns an empty body for the closed reply.
        aborts = []
        for m in re.finditer(r"->abort\(\)", source):
            if drop[0] <= m.start() < drop[1]:
                continue
            text = source[source.rfind("\n", 0, m.start()):source.find("\n", m.start())]
            if not re.search(r"oversized|tooLarge|Overflow", text):
                aborts.append((line(m.start()), text.strip()))
        self.assertEqual(aborts, [], "a reply is let go outside dropReply")


if __name__ == "__main__":
    unittest.main()
