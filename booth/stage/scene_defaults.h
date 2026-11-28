#pragma once

// The party's defaults: the scene's energy until the service sets one, and the
// duration of a caption. Both come from booth/plugins/scene-defaults.json. The
// build embeds that file in every module that includes this header, and the
// party service reads the same file, so the stage, the dance and the service
// apply the same numbers.

#include "scene_defaults_json.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <algorithm>

namespace booth {

// A caption is shown long enough to be read at charactersPerSecond, plus
// leadSeconds, and for at least shortestSeconds and at most longestSeconds. A
// sender that asks for a longer time gets that time.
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

// Returns the duration in seconds of a caption of these words when its sender
// asked for `askedSeconds` (0 when the sender did not ask for a duration).
inline double captionSeconds(const QString& words, double askedSeconds = 0)
{
    const CaptionReading& r = sceneDefaults().caption;
    const double reading = std::clamp(words.size() / r.charactersPerSecond + r.leadSeconds, r.shortestSeconds, r.longestSeconds);
    return std::max(reading, askedSeconds);
}

} // namespace booth
