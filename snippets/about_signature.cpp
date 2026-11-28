// Adds a line to the application's About box in a process that is already
// running, without editing or rebuilding the application.
//
// Replacing the About action's handler would be the obvious way, but the
// handler's text is a string literal compiled into a lambda in
// main_window.cpp, and a snippet would have to find that literal in the
// binary's read-only data to reuse it. A replacement handler would therefore
// have to repeat the application's text, and the copy would be out of date as
// soon as the application changed it.
//
// An event filter leaves the application to build its dialog as it always
// does and edits the result before it is shown. An application-wide event
// filter receives QEvent::Show for every widget, including the QMessageBox
// constructed by QMessageBox::about() on each call, so the filter appends the
// line to the text of that box.
//
// {"line": "..."} sets the line, by default "claude was here".
// {"restore": true} or {"remove": true} removes the filter again.

#include "agent/agent_abi.h"

#include <QApplication>
#include <QEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QObject>
#include <QString>

#include <utility>

namespace {

// The class does not use Q_OBJECT: eventFilter is an ordinary virtual
// function, and the class does not declare signals, slots or properties, so
// the module does not need moc output.
class AboutFilter final : public QObject {
public:
    explicit AboutFilter(QString line) : m_line(std::move(line)) {}

    [[nodiscard]] const QString& line() const { return m_line; }
    void setLine(QString line) { m_line = std::move(line); }
    [[nodiscard]] int applied() const { return m_applied; }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() == QEvent::Show) {
            if (auto* box = qobject_cast<QMessageBox*>(watched)) {
                const QString text = box->text();
                if (!m_line.isEmpty() && !text.contains(m_line)) {
                    box->setText(text + QStringLiteral("\n\n") + m_line);
                    ++m_applied;
                }
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    QString m_line;
    int m_applied = 0;
};

AboutFilter* filter = nullptr;

// Removes the filter. Unlike the scene snippets, this module does not declare
// an executor: the application-wide event filter is installed and removed on
// the thread of the application object, and in this host each of the three
// executors (gui, object and render) runs the module on that thread.
void release(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    auto* application = qobject_cast<QApplication*>(QCoreApplication::instance());
    if (application == nullptr) {
        host->fail(host->invocation_context, "this process does not have a QApplication");
        return;
    }
    if (filter == nullptr) {
        host->complete_json(host->invocation_context,
                            "{\"removed\":false,\"note\":\"the module was not installed\"}");
        return;
    }

    application->removeEventFilter(filter);
    const int applied = filter->applied();
    delete filter;
    filter = nullptr;

    const QJsonObject result{
        {QStringLiteral("removed"), true},
        {QStringLiteral("timesApplied"), applied},
        {QStringLiteral("note"), QStringLiteral("the About box shows its original text again")},
    };
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    auto* application = qobject_cast<QApplication*>(QCoreApplication::instance());
    if (application == nullptr) {
        host->fail(host->invocation_context, "this process does not have a QApplication");
        return;
    }

    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();

    const auto complete = [host](QJsonObject result) {
        host->complete_json(host->invocation_context,
                            QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    };

    if (request.value(QStringLiteral("restore")).toBool()
        || request.value(QStringLiteral("remove")).toBool()) {
        if (filter == nullptr) {
            complete(QJsonObject{
                {QStringLiteral("removed"), false},
                {QStringLiteral("note"), QStringLiteral("the filter was not installed")},
            });
            return;
        }
        application->removeEventFilter(filter);
        const int applied = filter->applied();
        delete filter;
        filter = nullptr;
        complete(QJsonObject{
            {QStringLiteral("removed"), true},
            {QStringLiteral("timesApplied"), applied},
            {QStringLiteral("note"), QStringLiteral("the About box shows its original text again")},
        });
        return;
    }

    const QString line = request.contains(QStringLiteral("line"))
        ? request.value(QStringLiteral("line")).toString()
        : QStringLiteral("claude was here");

    if (filter != nullptr) {
        filter->setLine(line);
        complete(QJsonObject{
            {QStringLiteral("installed"), true},
            {QStringLiteral("line"), filter->line()},
            {QStringLiteral("timesApplied"), filter->applied()},
            {QStringLiteral("note"), QStringLiteral("the filter was already installed; line updated")},
        });
        return;
    }

    filter = new AboutFilter(line);
    application->installEventFilter(filter);
    complete(QJsonObject{
        {QStringLiteral("installed"), true},
        {QStringLiteral("line"), filter->line()},
        {QStringLiteral("appliesTo"), QStringLiteral("every QMessageBox shown from now on")},
    });
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "sign the About box without rebuilding the application",
    &run,
    &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
