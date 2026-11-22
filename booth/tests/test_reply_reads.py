"""Every read of a network reply in the stage and its desk goes through
replyBody (or readBounded, which uses it), and every reply an owner lets go
goes through dropReply (booth/stage/stage.cpp). A reply that was aborted is
closed, and reading it is a fault Qt reports on the host's output
("QIODevice::read: device not open"); a handler that ran for a reply its owner
let go read one. This test reads the source and needs no host."""
import re
import unittest
from pathlib import Path

STAGE = Path(__file__).resolve().parents[1] / "stage" / "stage.cpp"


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
        source = STAGE.read_text(encoding="utf-8")
        body = function_body(source, "QByteArray replyBody(QNetworkReply* reply")
        drop = function_body(source, "void dropReply(QNetworkReply* reply, QObject* owner)")
        line = lambda at: source.count("\n", 0, at) + 1
        reads = [line(m.start()) for m in re.finditer(r"->readAll\(\)|reply->read\(|->read\(", source)
                 if not body[0] <= m.start() < body[1]]
        self.assertEqual(reads, [], "a reply is read outside replyBody")
        # An abort outside dropReply is a reply's own handler stopping an
        # overflowing body; its finished handler then runs and reads nothing.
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
