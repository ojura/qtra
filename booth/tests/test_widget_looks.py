"""Every write of a widget's style sheet, text or tooltip in the stage and
its desk goes through showLook (booth/stage/stage.cpp), which writes each
only when it differs from what the widget holds, and widgets laid out
together are raised through raiseInOrder, which raises them only when their
stacking order is wrong. Qt's setStyleSheet restyles
a widget on every call, an equal sheet included, and the widget's repaint and
the layouts that run again after it repaint the window outside the frame
that asked. This test reads the source and needs no host."""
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


class WidgetLooksTest(unittest.TestCase):
    def test_a_style_sheet_text_or_tooltip_is_written_only_through_show_look(self):
        source = STAGE.read_text(encoding="utf-8")
        body = function_body(source, "void showLook(const Shown& shown, const Look& look)")
        line = lambda at: source.count("\n", 0, at) + 1
        writes = []
        for m in re.finditer(r"\bset(StyleSheet|Text|ToolTip)\(", source):
            if body[0] <= m.start() < body[1]:
                continue
            text = source[source.rfind("\n", 0, m.start()) + 1:source.find("\n", m.start())]
            if "clipboard()" in text:   # the clipboard is not a widget
                continue
            writes.append((line(m.start()), text.strip()))
        self.assertEqual(writes, [], "a widget's style sheet, text or tooltip is written outside showLook")
        compared = re.findall(r"->(?:styleSheet|text|toolTip)\(\) != \*look\.(?:sheet|text|tip)\)", source[body[0]:body[1]])
        self.assertEqual(len(compared), 3, "showLook compares each of the three with what the widget holds")

    def test_controls_laid_out_together_are_raised_only_when_out_of_order(self):
        """Raising a row of widgets one by one moves each of them every time
        and repaints what lies under them; the stage's controls and the
        desk's popup and notice go through raiseInOrder, which compares their
        stacking order first."""
        source = STAGE.read_text(encoding="utf-8")
        helper = function_body(source, "void raiseInOrder(const QList<QWidget*>& widgets)")
        self.assertIn("if (standing(i.key(), i.value())) continue;", source[helper[0]:helper[1]])
        for signature in ("void updatePlaybackControl()", "void updateSuggestionOverlay()"):
            body = function_body(source, signature)
            text = source[body[0]:body[1]]
            self.assertNotIn("->raise()", text, f"{signature} raises a widget outside raiseInOrder")
            self.assertIn("raiseInOrder(", text, signature)


if __name__ == "__main__":
    unittest.main()
