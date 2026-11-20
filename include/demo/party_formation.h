#pragma once

// Acts publish marks: places on their set where visiting performers walk or
// fly. A visiting cast, such as the stage's robot fleet, reads the marks for the
// current frame and keeps its own drawing. The act does not know which
// performers visit, and the cast does not know which act is playing.
//
// Coordinates are the host cube's logical pixels, shared by every full-size
// layer above it. Like the scene compositor, the registry is a named child of
// the cube, so separately loaded modules of one registry layout find the same
// object (party_registry.h). A cast reads only the marks published in the
// object of its own layout.
//
// The registry stays when its provider leaves, and the next act of its layout
// publishes into the same object. A cast reads the marks through the pointer it
// acquired once; the stage acquires it when it is built. An empty registry of
// an older layout therefore stays under the cube after the last module of that
// layout has left. Deleting it when its provider leaves needs every reader to
// acquire again when its pointer is null; the takeover of an older layout, in
// which the marks get an engine that is never deleted, would remove it too.
#include "demo/party_registry.h"

#include <QObject>
#include <QPointF>
#include <QPointer>

#include <functional>
#include <vector>

namespace party_scene {

struct Mark {
    QPointF ground;          // where a walker touches the floor, or the floor point below a flyer
    double altitude = 0;     // screen pixels between that floor point and a flyer's body
    double facing = 0;       // -1 looks left, 1 looks right
    bool carrying = false;   // the performer shows its prop at this mark
};

struct Formation {
    std::vector<Mark> walkers, flyers;   // performers take marks in order
    double laneY = -1;                   // floor line for performers crossing the set; negative keeps the cast's own path
    double laneAltitude = 0;             // height above laneY for crossing flyers
};

class Formations final : public QObject {
public:
    // The layout number (party_registry.h).
    enum : int { abi = 1 + PARTY_REGISTRY_ABI_SHIFT };
    using Provider = std::function<Formation()>;
    // The host's registry of this module's layout, created when there is none.
    static Formations* acquire(QObject* host)
    {
        if (auto* existing = findRegistry<Formations>(host, QStringLiteral("partyFormations"), "partyFormationAbi", abi))
            return existing;
        return new Formations(host);
    }
    // One act provides marks at a time; a newer provider replaces the older one.
    void setProvider(QObject* owner, Provider provider)
    {
        disconnect(destroyed_);
        owner_ = owner; provider_ = std::move(provider);
        destroyed_ = connect(owner, &QObject::destroyed, this, [this, owner] { clear(owner); });
    }
    // Removes `owner`'s marks unless a newer provider has replaced it; the
    // registry stays for the next provider and its readers.
    // QPointer is already null while its object emits destroyed().
    void clear(QObject* owner)
    {
        if (owner_ && owner_ != owner) return;
        disconnect(destroyed_); owner_.clear(); provider_ = {};
    }
    Formation current() const { return owner_ && provider_ ? provider_() : Formation{}; }
    bool active() const { return owner_ && provider_; }
private:
    explicit Formations(QObject* host) : QObject(host)
    {
        setObjectName(QStringLiteral("partyFormations")); setProperty("partyFormationAbi", int(abi));
    }
    QPointer<QObject> owner_;
    Provider provider_;
    QMetaObject::Connection destroyed_;
};

} // namespace party_scene
