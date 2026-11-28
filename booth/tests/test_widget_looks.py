"""The stage, its desk and the dance change a widget's look (everything shown
by the widget apart from its own painting) only through showLook, and they
stack widgets only through raiseInOrder (booth/stage/widget_looks.h).
showLook writes a widget's style sheet, text, plain text, HTML and tooltip
only when the new value differs from the widget's current one, and it
compares the HTML with the HTML last written there by showLook. Qt's
setStyleSheet restyles a widget on every call, an equal sheet included, and
the repaint and the layouts that run again after it repaint the window
outside the frame that asked for the change. raiseInOrder raises widgets only
when their stacking order is wrong: QWidget::raise moves a widget past any
later child of its parent, and each move repaints what lies under it. Every
editable text field blinks its caret through FrameCarets. FrameCarets holds
each blink of the field's input control and hands it to the control in its
owner's frame step, so the caret's repaint joins the cube's frame; Qt's own
blink timer repaints the caret's rectangle between two frames, even at a
caret width of 0. This test reads the source and does not need a host;
test_stage.py's test_a_focused_fields_caret_blinks_with_the_frame exercises
the fields on a host."""
import re
import unittest
from pathlib import Path

STAGE_DIR = Path(__file__).resolve().parents[1] / "stage"
HEADER = STAGE_DIR / "widget_looks.h"
MODULES = [STAGE_DIR / "stage.cpp", STAGE_DIR / "dance.cpp"]
# SOURCES lists every source file of the stage's, the desk's and the dance's
# modules.
SOURCES = sorted(STAGE_DIR.glob("*.cpp")) + sorted(p for p in STAGE_DIR.glob("*.h") if p.name != "widget_looks.h")
# CARET_FIELDS are the widgets whose own child is Qt's input control
# (QWidgetLineControl, QWidgetTextControl). That control blinks the caret, and
# FrameCarets::add takes these widgets.
CARET_FIELDS = ("QLineEdit", "QPlainTextEdit", "QTextEdit")
# NESTED_CARET_FIELDS are widgets with a caret one level further down (a spin
# box's or an editable combo box's line edit). FrameCarets::add looks for the
# input control only among the widget's own children, so before a module makes
# such a widget, FrameCarets has to be extended to find the nested control.
NESTED_CARET_FIELDS = ("QAbstractSpinBox", "QSpinBox", "QDoubleSpinBox", "QDateTimeEdit", "QDateEdit", "QTimeEdit",
                       "QKeySequenceEdit", "QComboBox")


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
                         "showLook compares each field with the widget's current value before writing it")
        # toHtml() returns Qt's own rendering of the document and not the HTML
        # that was written, so showLook keeps the written HTML beside the
        # widget and compares the new HTML with it.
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
                # A widget that gets its HTML from showLook is also emptied
                # through showLook, so the HTML kept beside the widget stays
                # equal to the widget's shown HTML.
                html_widgets = set(re.findall(r"showLook\((\w+), \{[^}]*\.html =", source))
                cleared = [(line, text) for name in html_widgets
                           for line, text in statement_lines(source, rf"\b{name}->(clear|setDocument|append|insertHtml|insertPlainText)\(")]
                self.assertEqual(cleared, [], f"{module.name} changes a document whose HTML showLook keeps")
                self.assertNotIn("showLook(const Shown&", source, f"{module.name} keeps a second showLook")
                self.assertNotIn("void raiseInOrder(", source, f"{module.name} keeps a second raiseInOrder")

    def test_every_module_writes_widget_opacity_through_show_opacity(self):
        for source in SOURCES:
            with self.subTest(source=source.name):
                writes = list(statement_lines(source.read_text(encoding="utf-8"),
                                              r"\b(?:QGraphicsOpacityEffect|setGraphicsEffect)\b"))
                self.assertEqual(writes, [], "widget opacity must go through showOpacity")

    def test_every_editable_field_blinks_its_caret_through_frame_carets(self):
        sources = {path: path.read_text(encoding="utf-8") for path in SOURCES}
        # A class of the modules' own that derives from a field is a field too.
        fields = set(CARET_FIELDS)
        for source in sources.values():
            fields |= set(re.findall(r"class\s+(\w+)[^{;]*:\s*public\s+(?:" + "|".join(CARET_FIELDS) + r")\b", source))
        fields -= {"QTextBrowser"}
        made = 0
        for path, source in sources.items():
            with self.subTest(source=path.name):
                carets = set(re.findall(r"FrameCarets\*\s*(\w+)", source))
                # Each field is made inside FrameCarets::add of a FrameCarets
                # declared in the same source.
                for line, text in statement_lines(source, r"\bnew\s+(?:" + "|".join(sorted(fields)) + r")\b"):
                    made += 1
                    wrapped = re.search(r"\b(\w+)->add\(new\s+\w+\b", text)
                    self.assertTrue(wrapped and wrapped.group(1) in carets,
                                    f"{path.name}:{line} makes an editable field outside FrameCarets::add: {text}")
                nested = list(statement_lines(source, r"\bnew\s+(?:" + "|".join(NESTED_CARET_FIELDS) + r")\b"))
                self.assertEqual(nested, [], f"{path.name} makes a field whose caret FrameCarets does not reach yet")
                # A text browser is read-only; one made editable has a caret.
                editable = list(statement_lines(source, r"setReadOnly\(false\)|Qt::TextEditable"))
                self.assertEqual(editable, [], f"{path.name} makes a read-only text widget editable outside FrameCarets")
                # Every FrameCarets is stepped, so each blink held by it is handed over.
                for name in carets:
                    self.assertTrue(re.search(rf"\b{name}->step\(\)", source), f"{path.name} never steps {name}")
                # The cursor flash time is a setting of the whole application.
                self.assertNotIn("setCursorFlashTime", source, f"{path.name} changes the application's flash time")
        self.assertGreater(made, 0, "the modules do not make an editable field, so the test does not have a field to check")


if __name__ == "__main__":
    unittest.main()
