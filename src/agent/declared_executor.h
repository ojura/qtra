#pragma once

// The executor a module declares in its descriptor (RuntimeAgentSnippet's
// executor_utf8), kept to by snippet.run and snippet.release: when a request
// names another, which request is refused, and the refusal's code and words.
// The host uses it (runtime_agent.cpp), and so does the module that keeps a
// host built before the field to the declaration (modules/executor_check.cpp),
// so both refuse alike.
//
// Qt Core only and inline, so a module for an older host includes it.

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

// Whether a request names an executor other than `declared`, a non-empty
// declaration. A run that names an empty executor names none and runs where
// the module declares; a release that names any executor other than the
// declared one, the empty one included, is refused, because without one it
// would run where the module was last run instead.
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
