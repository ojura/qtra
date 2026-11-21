// A host for tests/test_inline_patch.py: the agent and the functions of
// tests/inline_fixture.cpp, with one command that calls each of them.
//
// fixture.call {x} answers what alpha, beta, gamma, delta, oneByte and
// threadLocal return for x, the fixture's state as its own code reads it, and
// the vtable pointer of a square beta built.

#include "agent/runtime_agent.h"
#include "inline_fixture.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QJsonObject>

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("inline-fixture-host"));

    QCommandLineParser parser;
    QCommandLineOption socketOption(QStringList{QStringLiteral("agent-socket")},
                                    QStringLiteral("socket path"), QStringLiteral("path"));
    parser.addOption(socketOption);
    parser.process(application);

    QObject root;
    root.setObjectName(QStringLiteral("inline-fixture"));
    RuntimeAgent agent(&root, parser.value(socketOption), &application);

    const bool registered = agent.registerCommand(
        QStringLiteral("fixture.call"), {QStringLiteral("x")},
        [&agent](RuntimeAgent::Client client, const QJsonValue& requestId,
                 const QJsonObject& parameters) {
            const int x = parameters.value(QStringLiteral("x")).toInt(1);
            const void* vtable = nullptr;
            const int alpha = inline_fixture::alpha(x);
            const int beta = inline_fixture::beta(x, &vtable);
            const int gamma = inline_fixture::gamma(x);
            const int delta = inline_fixture::delta(x);
            const int oneByte = inline_fixture::oneByte(x);
            const int threadLocal = inline_fixture::threadLocal(x);
            const inline_fixture::State state = inline_fixture::state();
            const auto address = [](const void* pointer) {
                return QStringLiteral("0x%1").arg(reinterpret_cast<quintptr>(pointer), 0, 16);
            };
            agent.sendSuccess(client, requestId, QJsonObject{
                {QStringLiteral("alpha"), alpha},
                {QStringLiteral("beta"), beta},
                {QStringLiteral("gamma"), gamma},
                {QStringLiteral("delta"), delta},
                {QStringLiteral("oneByte"), oneByte},
                {QStringLiteral("threadLocal"), threadLocal},
                {QStringLiteral("calls"), state.calls},
                {QStringLiteral("fileCalls"), state.fileCalls},
                {QStringLiteral("otherCalls"), state.otherCalls},
                {QStringLiteral("betaVtable"), address(vtable)},
                {QStringLiteral("squareVtable"), address(state.squareVtable)},
            });
        });
    if (!registered) {
        qFatal("fixture.call collided with a core command");
    }
    QString error;
    if (!agent.start(error)) {
        qFatal("the agent did not start: %s", qPrintable(error));
    }
    return application.exec();
}
