#pragma once

// snippet.run and snippet.release keep to the executor declared in a module's
// descriptor (RuntimeAgentSnippet's executor_utf8). This header decides when a
// request specifies another executor and is refused, and it gives the
// refusal's code and message. The host uses it in runtime_agent.cpp.
//
// The header is inline and depends only on Qt Core.

#include <QJsonObject>
#include <QJsonValue>
#include <QString>

namespace runtime_agent::declared_executor {

enum class Verb { Run, Release };

inline constexpr const char* refusalCode = "wrong_executor";

inline const char* verbName(const Verb verb)
{
    return verb == Verb::Run ? "snippet.run" : "snippet.release";
}

// Whether a request specifies an executor other than `declared` (a non-empty
// declaration). A run whose executor is empty counts as a run without an
// executor and runs on the declared executor. A release that specifies any
// executor other than the declared one, the empty executor included, is
// refused, because a release with an empty executor would run on the executor
// of the module's last run.
inline bool namesAnother(const QJsonObject& parameters, const QString& declared, const Verb verb)
{
    const QJsonValue asked = parameters.value(QStringLiteral("executor"));
    if (verb == Verb::Run) {
        const QString executor = asked.toString();
        return !executor.isEmpty() && executor != declared;
    }
    return parameters.contains(QStringLiteral("executor")) && asked.toString() != declared;
}

inline QString refusal(const QString& declared, const Verb verb)
{
    return verb == Verb::Run
        ? QStringLiteral("this module declares the %1 executor in its descriptor, so it runs only "
                         "there; run it with executor %1, or leave the executor out")
              .arg(declared)
        : QStringLiteral("this module declares the %1 executor in its descriptor, so it releases "
                         "only there; leave the executor out")
              .arg(declared);
}

} // namespace runtime_agent::declared_executor
