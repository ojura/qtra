// A host for tests/test_inline_patch.py, with the agent, the functions of
// tests/inline_fixture.cpp and one command that calls each of them.
//
// fixture.call {x} returns the results of alpha, beta, gamma, delta, oneByte,
// threadLocal and callWordOnly for x, and the results of the two host_twin
// functions, called through twinPointer and callOtherTwin. It also returns the
// fixture's state, read by the fixture's own code (inline_fixture::state), and
// the vtable pointer of the Square built by beta.

#include "agent/address_text.h"
#include "agent/runtime_agent.h"
#include "inline_fixture.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QJsonObject>

namespace {

// One of the two local functions with the name host_twin; the other is in
// tests/host_twin.cpp. tests/test_patch_any_function.py (MainProgramLocalNames)
// and MixedDeliveryRelease in tests/test_inline_patch.py tell the two apart.
__attribute__((used, noinline)) int host_twin(int x)
{
    return x * 5 + 1;
}

int (*volatile twinPointer)(int) = host_twin;

} // namespace

int callOtherTwin(int x);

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
            agent.sendSuccess(client, requestId, QJsonObject{
                {QStringLiteral("alpha"), alpha},
                {QStringLiteral("beta"), beta},
                {QStringLiteral("gamma"), gamma},
                {QStringLiteral("delta"), delta},
                {QStringLiteral("wordOnly"), inline_fixture::callWordOnly(x)},
                {QStringLiteral("twin"), twinPointer(x)},
                {QStringLiteral("otherTwin"), callOtherTwin(x)},
                {QStringLiteral("oneByte"), oneByte},
                {QStringLiteral("threadLocal"), threadLocal},
                {QStringLiteral("calls"), state.calls},
                {QStringLiteral("fileCalls"), state.fileCalls},
                {QStringLiteral("otherCalls"), state.otherCalls},
                {QStringLiteral("betaVtable"), runtime_agent::addressText(vtable)},
                {QStringLiteral("squareVtable"), runtime_agent::addressText(state.squareVtable)},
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
