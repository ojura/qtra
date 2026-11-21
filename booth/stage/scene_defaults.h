#pragma once

// What the party does when nobody has said otherwise: the scene's energy
// before the service has set one, and how long a caption shows. Both come
// from booth/plugins/scene-defaults.json, which the build embeds in every
// module that includes this header and the party service reads, so the stage,
// the dance and the service apply the same numbers.

#include "scene_defaults_json.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <algorithm>

namespace booth {

// A caption shows long enough to read it at charactersPerSecond, plus
// leadSeconds, and between shortestSeconds and longestSeconds. A sender that
// asks for longer gets what it asked for.
struct CaptionReading {
    double charactersPerSecond = 0, leadSeconds = 0, shortestSeconds = 0, longestSeconds = 0;
};

struct SceneDefaults {
    double energy = 0;
    CaptionReading caption;
};

inline const SceneDefaults& sceneDefaults()
{
    static const SceneDefaults defaults = [] {
        const QJsonObject file = QJsonDocument::fromJson(QByteArray(sceneDefaultsJson)).object();
        const QJsonObject caption = file.value(QStringLiteral("caption")).toObject();
        SceneDefaults read;
        read.energy = file.value(QStringLiteral("energy")).toDouble();
        read.caption = {caption.value(QStringLiteral("charactersPerSecond")).toDouble(), caption.value(QStringLiteral("leadSeconds")).toDouble(),
                        caption.value(QStringLiteral("shortestSeconds")).toDouble(), caption.value(QStringLiteral("longestSeconds")).toDouble()};
        return read;
    }();
    return defaults;
}

// How long a caption of these words shows when its sender asked for
// `askedSeconds` (0 when it did not ask).
inline double captionSeconds(const QString& words, double askedSeconds = 0)
{
    const CaptionReading& r = sceneDefaults().caption;
    const double reading = std::clamp(words.size() / r.charactersPerSecond + r.leadSeconds, r.shortestSeconds, r.longestSeconds);
    return std::max(reading, askedSeconds);
}

} // namespace booth
