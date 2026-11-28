#pragma once

// This header reads the song props from booth/plugins/song-themes.json, the
// single source of truth for them: the build embeds the file in every module
// that includes this header, and the party service reads the same file.

#include "song_themes_json.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <vector>

namespace booth {

struct SongTheme {
    QString id, name, description;
    bool worn = false, rotation = false;
    QList<QStringList> titleWords;   // a title that contains every word of one group selects this theme
};

inline const std::vector<SongTheme>& songThemes()
{
    static const std::vector<SongTheme> themes = [] {
        std::vector<SongTheme> list;
        const QJsonArray entries = QJsonDocument::fromJson(QByteArray(songThemesJson)).object().value(QStringLiteral("themes")).toArray();
        for (const auto& value : entries) {
            const QJsonObject entry = value.toObject();
            SongTheme theme;
            theme.id = entry.value(QStringLiteral("id")).toString();
            theme.name = entry.value(QStringLiteral("name")).toString();
            theme.description = entry.value(QStringLiteral("description")).toString();
            theme.worn = entry.value(QStringLiteral("carry")).toString() == QStringLiteral("worn");
            theme.rotation = entry.value(QStringLiteral("rotation")).toBool();
            for (const auto& group : entry.value(QStringLiteral("titleWords")).toArray()) {
                QStringList words;
                for (const auto& word : group.toArray()) words << word.toString().toCaseFolded();
                theme.titleWords << words;
            }
            list.push_back(theme);
        }
        return list;
    }();
    return themes;
}

inline const SongTheme* songTheme(const QString& id)
{
    for (const auto& theme : songThemes()) if (theme.id == id) return &theme;
    return nullptr;
}

// Returns the id of the first theme with a group of title words that all occur
// in the title, or an empty string when the title does not match any theme.
inline QString titleTheme(const QString& title)
{
    const QString words = title.toCaseFolded();
    for (const auto& theme : songThemes())
        for (const auto& group : theme.titleWords) {
            bool all = !group.isEmpty();
            for (const auto& word : group) all = all && words.contains(word);
            if (all) return theme.id;
        }
    return {};
}

// Returns the ids of the rotation themes; a song whose title does not match a
// theme gets one of them in turn.
inline QStringList rotationThemes()
{
    QStringList ids;
    for (const auto& theme : songThemes()) if (theme.rotation) ids << theme.id;
    return ids;
}

}  // namespace booth
