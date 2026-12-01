#pragma once

// The playing song's clock, read from the party state's observations of
// Spotify. The stage's progress line, its lyrics and its playback controls
// and the song orbits all take the song's position from it.
//
// How long an observation of Spotify holds: a playing track's clock runs on
// from it holdsMs, and an older observation is stale. An observation stamped
// up to clockSkewMs in the future still counts, to allow for the service's
// clock. A position at least restartBackMs earlier than before, and within
// restartBackMs of the song's start plus the time since the request, is a
// restart; Ctrl+B restarts a song played longer than previousRestartsMs and
// goes back otherwise.
#include <QDateTime>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <algorithm>
#include <cmath>

namespace booth {

class TrackClock {
public:
    static constexpr double holdsMs = 10000, clockSkewMs = 1000, restartBackMs = 1000, previousRestartsMs = 3000;

    // Takes a new observation: `track` is the state's nowPlaying, and
    // `state` the whole state, for its spotify and playbackState. An
    // observation that is not valid holds the position reached so far, and a
    // new song starts from 0.
    void update(const QJsonObject& track, const QJsonObject& state)
    {
        const QString key = keyOf(track);
        double held = progress();
        if (key != key_) { known_ = false; held = 0; key_ = key; }
        const auto position = track.value(QStringLiteral("progressMs"));
        const auto spotify = state.value(QStringLiteral("spotify")).toObject();
        const auto playback = state.value(QStringLiteral("playbackState")).toObject();
        const auto stampValue = track.contains(QStringLiteral("observedAt")) ? track.value(QStringLiteral("observedAt")) : spotify.value(QStringLiteral("observedAt"));
        const double stamp = stampValue.toDouble();
        const bool running = track.value(QStringLiteral("playing")).toBool() && !track.value(QStringLiteral("paused")).toBool()
            && !track.value(QStringLiteral("buffering")).toBool() && !playback.value(QStringLiteral("paused")).toBool()
            && !playback.value(QStringLiteral("buffering")).toBool();
        const bool valid = !key.isEmpty() && position.isDouble() && std::isfinite(position.toDouble()) && position.toDouble() >= 0
            && (!track.contains(QStringLiteral("clockValid")) || track.value(QStringLiteral("clockValid")).toBool())
            && (!playback.contains(QStringLiteral("clockValid")) || playback.value(QStringLiteral("clockValid")).toBool())
            && (!spotify.contains(QStringLiteral("connected")) || spotify.value(QStringLiteral("connected")).toBool())
            && (!running || (stampValue.isDouble() && std::isfinite(stamp) && stamp > 0 && stamp <= QDateTime::currentMSecsSinceEpoch()));
        trusted_ = valid;
        if (valid) {
            const double duration = track.value(QStringLiteral("durationMs")).toDouble(0);
            known_ = true; position_ = position.toDouble(); stamp_ = stamp;
            duration_ = std::isfinite(duration) ? std::max(0.0, duration) : 0.0; playing_ = running;
        } else { position_ = held; playing_ = false; }
    }
    // The song's identity: its occurrence's uid, else its uri, id or title.
    static QString keyOf(const QJsonObject& track)
    {
        for (const char* field : {"uid", "uri", "id", "title"})
            if (const QString value = track.value(QLatin1String(field)).toString(); !value.isEmpty()) return value;
        return {};
    }
    // Whether a song's position is known.
    bool known() const { return known_; }
    // Whether the clock is known, trusted and, while playing, observed
    // recently enough to run on.
    bool valid() const { return known_ && trusted_ && (!playing_ || QDateTime::currentMSecsSinceEpoch() <= stamp_ + holdsMs); }
    // Whether the last valid observation found the song playing.
    bool playing() const { return playing_; }
    // The song's position now, in milliseconds: the observed position plus
    // the time since the observation while playing, for at most holdsMs, and
    // within the song's length.
    double progress() const
    {
        if (!known_) return 0;
        const double elapsed = playing_ ? std::clamp(double(QDateTime::currentMSecsSinceEpoch()) - stamp_, 0.0, holdsMs) : 0;
        return std::clamp(position_ + elapsed, 0.0, std::max(0.0, duration_));
    }
    double duration() const { return duration_; }
private:
    QString key_;
    double position_ = 0, stamp_ = 0, duration_ = 0;
    bool known_ = false, playing_ = false, trusted_ = false;
};

} // namespace booth
