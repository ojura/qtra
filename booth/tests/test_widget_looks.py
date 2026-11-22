"""The stage, its desk and the dance change what a widget shows besides what
it paints only through showLook, and stack widgets only through raiseInOrder
(booth/stage/widget_looks.h). showLook writes a widget's style sheet, text,
plain text, HTML and tooltip only when each differs from what the widget
holds, the HTML compared with the HTML it last wrote there:
Qt's setStyleSheet restyles a widget on every call, an equal sheet included,
and the repaint and the layouts that run again after it repaint the window
outside the frame that asked. raiseInOrder raises widgets only when their
stacking order is wrong: QWidget::raise moves a widget past any later child
of its parent, and each move repaints what lies under it. This test reads the
source and needs no host."""
import re
import unittest
from pathlib import Path

STAGE_DIR = Path(__file__).resolve().parents[1] / "stage"
HEADER = STAGE_DIR / "widget_looks.h"
MODULES = [STAGE_DIR / "stage.cpp", STAGE_DIR / "dance.cpp"]


def function_body(source, signature):
    start = source.index(signature)
    open_brace = source.index("{", start)
    depth, i = 0, open_brace
    while True:
        depth += {"{": 1, "}": -1}.get(source[i], 0)
        i += 1
        if depth == 0:
            return source[start:i]


def statement_lines(source, pattern):
    for m in re.finditer(pattern, source):
        yield source.count("\n", 0, m.start()) + 1, source[source.rfind("\n", 0, m.start()) + 1:source.find("\n", m.start())].strip()


class WidgetLooksTest(unittest.TestCase):
    def test_the_shared_functions_compare_before_they_write(self):
        header = HEADER.read_text(encoding="utf-8")
        look = function_body(header, "bool showLook(const Shown& shown, const Look& look)")
        compared = re.findall(r"->(styleSheet|text|toPlainText|toolTip)\(\) != \*look\.(sheet|text|plainText|tip)\)", look)
        self.assertEqual(sorted(compared), [("styleSheet", "sheet"), ("text", "text"), ("toPlainText", "plainText"), ("toolTip", "tip")],
                         "showLook compares each field with what the widget holds before writing it")
        # toHtml() is Qt's rendering, not what was written: the HTML is kept
        # beside the widget when it is written, and compared with that.
        self.assertIn("shown->property(lookHtmlProperty).toString() != *look.html", look)
        self.assertIn("shown->setHtml(*look.html); shown->setProperty(lookHtmlProperty, *look.html);", look)
        raise_ = function_body(header, "inline void raiseInOrder(const QList<QWidget*>& widgets)")
        self.assertIn("if (standing(i.key(), i.value())) continue;", raise_)

    def test_every_module_writes_a_look_and_raises_a_widget_only_through_them(self):
        for module in MODULES:
            with self.subTest(module=module.name):
                source = module.read_text(encoding="utf-8")
                self.assertIn('#include "widget_looks.h"', source)
                writes = [(line, text) for line, text in statement_lines(source, r"\bset(StyleSheet|Text|PlainText|Html|ToolTip)\(")
                          if "clipboard()" not in text]   # the clipboard is not a widget
                self.assertEqual(writes, [], f"{module.name} writes a widget's look outside showLook")
                # A window is raised by the window system, not among siblings.
                raises = [(line, text) for line, text in statement_lines(source, r"(?<![\w.>])raise\(\)|->raise\(\)")
                          if not re.search(r"\bwindow->raise\(\)", text)]
                self.assertEqual(raises, [], f"{module.name} raises a widget outside raiseInOrder")
                # A widget whose HTML showLook writes is emptied through it
                # too, so the HTML kept beside it stays what it shows.
                html_widgets = set(re.findall(r"showLook\((\w+), \{[^}]*\.html =", source))
                cleared = [(line, text) for name in html_widgets
                           for line, text in statement_lines(source, rf"\b{name}->(clear|setDocument|append|insertHtml|insertPlainText)\(")]
                self.assertEqual(cleared, [], f"{module.name} changes a document whose HTML showLook keeps")
                self.assertNotIn("showLook(const Shown&", source, f"{module.name} keeps a second showLook")
                self.assertNotIn("void raiseInOrder(", source, f"{module.name} keeps a second raiseInOrder")


if __name__ == "__main__":
    unittest.main()
