#pragma once

// Album covers on the party screen: which addresses are read, how much of a
// reply is read, how a cover is decoded, and a reader that keeps the decoded
// covers of the addresses its owner asks for.
//
// The limits are the stage's (booth/stage/stage.cpp, struct Cover): a cover is
// read from an http or https address of at most longestUrl characters without
// user information, its reply is read up to largestBytes, its image is a JPEG,
// PNG or WebP of at most largestSide pixels a side, and a failed read is tried
// again after retryMs. Every read of a reply goes through replyBody or
// readBounded, and every reply let go by its owner goes through dropReply, so
// a handler never reads a closed reply (booth/tests/test_reply_reads.py).
#include <QBuffer>
#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QSet>
#include <QSize>
#include <QString>
#include <QUrl>

#include <algorithm>
#include <memory>

namespace booth {

struct CoverLimits {
    static constexpr int longestUrl = 2048, largestSide = 4096, downloadMs = 8000, retryMs = 30000;
    static constexpr qsizetype largestBytes = 2 * 1024 * 1024;
    static QString tooLarge() { return QStringLiteral("Cover exceeds %1 MiB").arg(largestBytes / (1024 * 1024)); }
};

// replyBody reads what `reply` has, at most `limit` bytes when a limit is
// given, and returns empty data for a closed reply. readBounded appends what
// `reply` has to `bytes`, reading at most one byte past `limit`, and returns
// true once `bytes` holds more than `limit` bytes. dropReply cuts the owner's
// handlers from a reply and aborts it.
inline QByteArray replyBody(QNetworkReply* reply, qsizetype limit = -1)
{
    if (!reply || !reply->isOpen()) return {};
    return limit < 0 ? reply->readAll() : reply->read(std::max<qsizetype>(0, limit));
}
inline bool readBounded(QNetworkReply* reply, QByteArray& bytes, qsizetype limit)
{
    bytes += replyBody(reply, limit + 1 - bytes.size());
    return bytes.size() > limit;
}
inline void dropReply(QNetworkReply* reply, QObject* owner)
{
    if (!reply) return;
    QObject::disconnect(reply, nullptr, owner, nullptr);
    reply->abort(); reply->deleteLater();
}

// Returns the cover address of a track of the party state (`artUrl`, or
// `image` as a string or as an object with `url`), or an empty string when
// the address is not one the screen reads.
inline QString coverUrl(const QJsonObject& track)
{
    QString wanted = track.value(QStringLiteral("artUrl")).toString();
    if (wanted.isEmpty()) wanted = track.value(QStringLiteral("image")).toString();
    if (wanted.isEmpty()) wanted = track.value(QStringLiteral("image")).toObject().value(QStringLiteral("url")).toString();
    const QUrl url(wanted, QUrl::StrictMode);
    return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty() && wanted.size() <= CoverLimits::longestUrl
        && (url.scheme() == QStringLiteral("http") || url.scheme() == QStringLiteral("https")) ? wanted : QString();
}

// Decodes a cover scaled to fit `side` pixels square, or returns a null image
// and sets `error`.
inline QImage decodeCover(QByteArray& bytes, int side, QString& error)
{
    if (bytes.size() > CoverLimits::largestBytes) { error = CoverLimits::tooLarge(); return {}; }
    QBuffer buffer(&bytes); buffer.open(QIODevice::ReadOnly); QImageReader reader(&buffer);
    const QSize size = reader.size(); const QByteArray format = reader.format().toLower();
    if (!size.isValid() || size.width() > CoverLimits::largestSide || size.height() > CoverLimits::largestSide
        || (format != "jpeg" && format != "png" && format != "webp")) {
        error = QStringLiteral("Unsupported cover size or format"); return {};
    }
    reader.setScaledSize(size.scaled(side, side, Qt::KeepAspectRatio)); reader.setAutoTransform(true);
    QImage image = reader.read(); if (image.isNull()) error = reader.errorString();
    return image;
}

// CoverReads keeps the decoded covers of the addresses its owner keeps
// (keep), reads each of them once, and lets go of the others with their reads
// in flight. A read that fails is tried again after retryMs while its address
// is kept. The reads' handlers belong to `owner`, and `owner` lets every read
// go in its destructor (stop), before its members go.
class CoverReads {
public:
    CoverReads(QObject* owner, int side) : owner_(owner), side_(side), network_(owner) {}
    CoverReads(const CoverReads&) = delete;
    CoverReads& operator=(const CoverReads&) = delete;
    // Keeps exactly `urls`: reads the ones not held or read yet, and drops
    // the covers and the reads of the others.
    void keep(const QSet<QString>& urls)
    {
        for (auto i = reads_.begin(); i != reads_.end();) {
            if (urls.contains(i.key())) { ++i; continue; }
            dropReply(i.value(), owner_); i = reads_.erase(i);
        }
        for (auto i = images_.begin(); i != images_.end();) i = urls.contains(i.key()) ? std::next(i) : images_.erase(i);
        for (auto i = errors_.begin(); i != errors_.end();) i = urls.contains(i.key()) ? std::next(i) : errors_.erase(i);
        for (auto i = retryAt_.begin(); i != retryAt_.end();) i = urls.contains(i.key()) ? std::next(i) : retryAt_.erase(i);
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (const QString& url : urls) if (!url.isEmpty() && !images_.contains(url) && !reads_.contains(url) && now >= retryAt_.value(url)) read(url);
    }
    // The decoded cover of `url`, or null while it is not held.
    const QImage* image(const QString& url) const { const auto i = images_.constFind(url); return i == images_.cend() ? nullptr : &i.value(); }
    bool reading(const QString& url) const { return reads_.contains(url); }
    QString error(const QString& url) const { return errors_.value(url); }
    int held() const { return int(images_.size()); }
    int inFlight() const { return int(reads_.size()); }
    int failed() const { return int(errors_.size()); }
    // Lets every read in flight go; the owner calls this first in its
    // destructor.
    void stop()
    {
        for (QNetworkReply* reply : std::as_const(reads_)) dropReply(reply, owner_);
        reads_.clear();
    }
private:
    void read(const QString& url)
    {
        QNetworkRequest request{QUrl(url)}; request.setTransferTimeout(CoverLimits::downloadMs);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        QNetworkReply* reply = network_.get(request); reads_.insert(url, reply);
        const auto bytes = std::make_shared<QByteArray>(); const auto error = std::make_shared<QString>();
        const auto consume = [reply, bytes, error] {
            if (error->isEmpty() && readBounded(reply, *bytes, CoverLimits::largestBytes)) { *error = CoverLimits::tooLarge(); reply->abort(); }
        };
        QObject::connect(reply, &QNetworkReply::readyRead, owner_, consume);
        QObject::connect(reply, &QNetworkReply::finished, owner_, [this, reply, url, bytes, error, consume] {
            consume(); reads_.remove(url);
            QImage cover;
            if (reply->error() == QNetworkReply::NoError && error->isEmpty()) cover = decodeCover(*bytes, side_, *error);
            else if (error->isEmpty()) *error = reply->errorString();
            if (!cover.isNull()) { images_.insert(url, cover); errors_.remove(url); retryAt_.remove(url); }
            else { errors_.insert(url, *error); retryAt_.insert(url, QDateTime::currentMSecsSinceEpoch() + CoverLimits::retryMs); }
            reply->deleteLater();
        });
    }
    QObject* owner_;
    int side_;
    QNetworkAccessManager network_;
    QHash<QString, QNetworkReply*> reads_;
    QHash<QString, QImage> images_;
    QHash<QString, QString> errors_;
    QHash<QString, qint64> retryAt_;
};

} // namespace booth
