#pragma once

// The scene's effects. The party state's scene.effect holds one bit for each
// effect: the effect at index i of booth/plugins/scene-effects.json has the
// bit 1 << i. The build embeds that file in every module that includes this
// header, and the party service reads the same file, so the stage's /efekt
// command, the song orbits and the service use the same bits.
//
// Each effect has its word in /efekt, the aliases that the command also
// accepts, and the object name of the Cube menu entry added by the effect's
// module. An effect with cubeEffect changes the cube or is drawn around it.
// The city and waterfall audio styles keep the cube clear, so the service
// switches the cube's effects off under those styles, and /efekt switches to
// the ring style when it turns one of them on. The stage switches each
// effect's module through its menu entry, except for an effect with
// readsState, whose module reads its bit from the party state itself.

#include "scene_effects_json.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <vector>

namespace booth {

struct SceneEffect {
    QString word, action;
    QStringList aliases;
    int bit = 0;
    bool cubeEffect = false, readsState = false;
};

inline const std::vector<SceneEffect>& sceneEffects()
{
    static const std::vector<SceneEffect> effects = [] {
        const QJsonArray list = QJsonDocument::fromJson(QByteArray(sceneEffectsJson)).object().value(QStringLiteral("effects")).toArray();
        std::vector<SceneEffect> read;
        for (qsizetype index = 0; index < list.size(); ++index) {
            const QJsonObject effect = list.at(index).toObject();
            QStringList aliases;
            for (const QJsonValue& alias : effect.value(QStringLiteral("aliases")).toArray()) aliases << alias.toString();
            read.push_back({effect.value(QStringLiteral("word")).toString(), effect.value(QStringLiteral("action")).toString(),
                            aliases, 1 << index, effect.value(QStringLiteral("cubeEffect")).toBool(),
                            effect.value(QStringLiteral("readsState")).toBool()});
        }
        return read;
    }();
    return effects;
}

// The bits of every effect.
inline int allSceneEffects()
{
    int bits = 0;
    for (const SceneEffect& effect : sceneEffects()) bits |= effect.bit;
    return bits;
}

// The bits of the cube's effects.
inline int cubeEffects()
{
    int bits = 0;
    for (const SceneEffect& effect : sceneEffects()) if (effect.cubeEffect) bits |= effect.bit;
    return bits;
}

// Returns the effect whose module adds the menu entry `action`, or nullptr.
inline const SceneEffect* sceneEffectOf(const QString& action)
{
    for (const SceneEffect& effect : sceneEffects()) if (effect.action == action) return &effect;
    return nullptr;
}

// Returns the effects that are on in the party state's scene: its "effect",
// within the bits of the known effects.
inline int sceneEffectsIn(const QJsonObject& scene)
{
    return std::clamp(scene.value(QStringLiteral("effect")).toInt(0), 0, allSceneEffects());
}

} // namespace booth
