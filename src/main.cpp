#include "cube_patches.h"
#include "agent/runtime_agent.h"
#include "cube_protocol.h"
#include "main_window.h"

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QProcessEnvironment>
#include <QSurfaceFormat>

#include <memory>

int main(int argc, char** argv)
{
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(3, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    format.setDepthBufferSize(24);
    format.setStencilBufferSize(8);
    format.setSamples(4);
    format.setOption(QSurfaceFormat::DebugContext);
    QSurfaceFormat::setDefaultFormat(format);

    QApplication application(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("qt-runtime-cube"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    QCoreApplication::setOrganizationName(QStringLiteral("OpenAI reference demos"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral(
        "Qt 6/OpenGL runtime-control, native snippet, and hotpatch reference app"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption socketOption(
        QStringList{QStringLiteral("s"), QStringLiteral("agent-socket")},
        QStringLiteral("Unix-domain socket path for the in-process runtime agent."),
        QStringLiteral("path"),
        RuntimeAgent::defaultSocketName());
    QCommandLineOption noAgentOption(
        QStringLiteral("no-agent"),
        QStringLiteral("Run the visual demo without the runtime-control endpoint."));
    QCommandLineOption unsafeOption(
        QStringLiteral("unsafe-agent"),
        QStringLiteral("Enable raw self-memory read/write and deliberate crash commands."));
    parser.addOption(socketOption);
    parser.addOption(noAgentOption);
    parser.addOption(unsafeOption);
    parser.process(application);

    if (parser.isSet(unsafeOption)) {
        qputenv("QT_RUNTIME_AGENT_UNSAFE", "1");
    }

    MainWindow window;

    // The patches are declared before the agent, so they are destroyed after
    // it. Their destructor rolls the active patch back, and the cube emits
    // activePatchChanged and stateChanged when its label changes. The
    // connections registered below have the agent as their receiver, so by
    // then Qt has dropped them, and the signals do not reach the destroyed
    // agent.
    CubePatches modules(window.cubeWidget());

    std::unique_ptr<RuntimeAgent> agent;
    if (!parser.isSet(noAgentOption)) {
        agent = std::make_unique<RuntimeAgent>(
            &window, parser.value(socketOption), &application);
        // This file assembles the application, and this call is the one place
        // that connects the agent to the cube. The agent's code does not
        // mention the cube: the cube and patch commands, the events, the
        // render executor and the hello fields are all registered from here.
        // MainWindow does not register them, because the window would then
        // depend on the protocol just to be shown.
        if (!registerCubeProtocol(*agent, window, modules)) {
            qFatal("the cube's commands collided with names already registered by the agent");
        }
        QString error;
        if (!agent->start(error)) {
            qWarning().noquote() << "Runtime agent disabled:" << error;
            agent.reset();
        } else {
            window.setAgentSocket(agent->socketName());
            qInfo().noquote() << "Runtime agent listening on" << agent->socketName();
        }
    }

    window.show();
    return application.exec();
}
