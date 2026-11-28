#pragma once

// Helpers for the snippets that displace part of the widget's vertex buffer.
//
// Each of these snippets zeroes a region of the buffer, so the triangles built
// from that region have zero area and are not rasterized. Each snippet has to
// know whether another module already displaces the same region: otherwise it
// saves that module's zeros as the originals, and the face is lost when either
// of them restores.
//
// This header answers two different questions, in two different ways.
//
// The records further down tell which module owns a region. Reading
// ownership out of the vertex values would be in-band signalling: zeros are a
// legal vertex value, so such a check would have to decide which legal values
// are meant as a message. It would also work only on a whole face at a time,
// and the guard of a thirty-six-vertex displacement would not see a
// six-vertex one. A claim records the owner directly, and the overlap of two
// claims is a comparison of their offsets and lengths, so displacements of the
// two sizes are compared directly, and neither has to guess the other's
// granularity.
//
// The first two functions tell whether a displacement is still in effect, by
// looking at the values. That question is asked of the buffer itself, because
// it is about the buffer's current contents, and a record does not answer it
// reliably: a module's record of its own changes can be wrong. A restore runs
// this check before it writes the saved bytes back, so the restore leaves a
// region alone when another module has changed it since.

#include "agent/agent_abi.h"
#include "cube_widget.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace cube_mesh {

// Returns whether the floats of one face, starting at `start`, are all zero.
//
// A single zero float does not show a displacement, because the widget's own
// face colours contain zeros; only a whole face of zeros does.
inline bool faceCollapsedAt(const std::vector<float>& vertices, const int start)
{
    if (start < 0 || start + cubeFloatsPerFace > static_cast<int>(vertices.size())) {
        return false;
    }
    const auto begin = vertices.begin() + start;
    return std::all_of(begin, begin + cubeFloatsPerFace,
                       [](const float value) { return value == 0.0F; });
}

// Returns whether any face in the given span is collapsed. A test for a
// buffer that is entirely zero would catch only a replacement that took every
// face. It would miss a replacement that took a single face, and a restore
// loses a face in exactly that case.
inline bool anyFaceCollapsed(const std::vector<float>& vertices)
{
    const auto total = static_cast<int>(vertices.size());
    for (int start = 0; start + cubeFloatsPerFace <= total; start += cubeFloatsPerFace) {
        if (faceCollapsedAt(vertices, start)) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Displacement records
//
// The value checks above work per face and not per float, because zeros are
// a legal vertex value, and a module that displaced less than a face would
// defeat them. Ownership is therefore recorded out of band, in the host's
// stash, under two keys. The two facts have different lifetimes, and one key
// holding both would make one of them wrong:
//
//   cube.vertexBuffer/<offset>+<length>          the displaced originals
//   cube.vertexBuffer/<offset>+<length>/claimed   a displacement is in effect
//
// The bytes stay after the release, because whether a restore worked has to
// be checked from outside the module that did it, and a restore that corrupts
// the buffer must not delete the only good copy. The claim is dropped on
// release, because it only states that a displacement is in effect now. If
// the bytes had both meanings, the first install would block every later one
// for the life of the process.
//
// A claim outlives its module only when the module did not release
// successfully. A release drops its claim when it reads the buffer back and
// finds either its own zeros, which it then restores, or other values, which
// mean that something else has ended the displacement since. A release that
// could not read the buffer back, or found its zeros but could not recover the
// originals, keeps its claim on purpose, and a module whose release is not
// called at all keeps its claim as well. A crash does not leave a claim: the
// stash is in the host process's memory, so a crash ends the claims, the bytes
// and the displaced buffer together, and the next process starts clean; the
// unsafe.crash command can be used to check that.
//
// Such a claim blocks its region until someone drops it, and that is the safer
// way to fail. A client can drop it with stash.drop. For a region that still
// holds the zeros, a repair module should restore the bytes first, because
// dropping the claim alone leaves the region collapsed and unclaimed, and the
// next install would record the zeros as its originals.

inline QByteArray regionKey(const int offsetFloats, const int lengthFloats)
{
    return QStringLiteral("cube.vertexBuffer/%1+%2")
        .arg(offsetFloats).arg(lengthFloats).toUtf8();
}

inline QByteArray claimKey(const int offsetFloats, const int lengthFloats)
{
    return regionKey(offsetFloats, lengthFloats) + "/claimed";
}

struct Claim {
    int offsetFloats = 0;
    int lengthFloats = 0;
    QString owner;
};

// Returns every claim in the host's stash, read from the stash records and not
// from the buffer's values.
inline std::vector<Claim> currentClaims(const RuntimeAgentHost* host)
{
    std::vector<Claim> claims;
    if (host->stash_list == nullptr) {
        return claims;
    }
    std::int64_t size = host->stash_list(host->agent_context, nullptr, 0);
    if (size <= 0) {
        return claims;
    }
    QByteArray json(static_cast<int>(size), '\0');
    // Another thread can write the stash between the size query and the fill.
    // A short read would parse as an empty array and turn the overlap check off
    // for this install without an error, so the read is retried.
    for (int attempt = 0; attempt < 3; ++attempt) {
        const std::int64_t written = host->stash_list(host->agent_context, json.data(), size);
        if (written == size) {
            break;
        }
        if (written <= 0) {
            return claims;
        }
        json.resize(static_cast<int>(written));
        size = written;
    }

    static const QRegularExpression pattern(
        QStringLiteral("^cube\\.vertexBuffer/(\\d+)\\+(\\d+)/claimed$"));
    for (const QJsonValue& value : QJsonDocument::fromJson(json).array()) {
        const QJsonObject entry = value.toObject();
        const auto match = pattern.match(entry.value(QStringLiteral("key")).toString());
        if (!match.hasMatch()) {
            continue;
        }
        claims.push_back(Claim{match.captured(1).toInt(),
                               match.captured(2).toInt(),
                               entry.value(QStringLiteral("moduleName")).toString()});
    }
    return claims;
}

// Finds a claim that overlaps this region and returns whether there is one.
// The overlap is computed from the records' offsets and lengths, so a
// six-vertex displacement and a thirty-six-vertex one are compared directly,
// and the guard of each one sees the other.
inline bool overlappingClaim(const RuntimeAgentHost* host,
                             const int offsetFloats,
                             const int lengthFloats,
                             Claim& found)
{
    for (const Claim& claim : currentClaims(host)) {
        if (offsetFloats < claim.offsetFloats + claim.lengthFloats
            && claim.offsetFloats < offsetFloats + lengthFloats) {
            found = claim;
            return true;
        }
    }
    return false;
}

} // namespace cube_mesh
