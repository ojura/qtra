#pragma once

// GpuTimeline measures where the GPU's time goes in each frame drawn in one
// GL context. The frame's code places a mark at each boundary between its
// phases (beginFrame, mark, endFrame), and each mark issues a timestamp query
// (glQueryCounter with GL_TIMESTAMP). The time between a mark and the one
// before it is attributed to the mark's label; a label marked twice in a
// frame gets the sum of both intervals. The results are read a few frames
// later, when the GPU has written them, so reading them never waits for the
// GPU; while every one of the framesInFlight frames still waits for its
// results, a frame is drawn without marks. Each phase keeps a recent average
// in milliseconds.
//
// Only one frame in measureEvery is marked. A timestamp makes the GPU finish
// the work before it, which may cost a little time in the frame it is in, and
// the averages do not need every frame.
//
// A timestamp is written when the GPU reaches it, so an interval is the time
// that passed on the GPU between two points of the frame: the GPU's work
// between them, plus any time the GPU waited for the CPU to submit that work.
// The timeline therefore also reads, once a second, how much of the time the
// GPU spent rendering for this process (the drm-engine-render counters in
// /proc/self/fdinfo) and divides it by the frames drawn. That busy time
// includes work outside the marked frame, such as Qt composing the window,
// and work in other contexts of the process.
#include <QByteArray>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QJsonObject>
#include <QOpenGLFunctions_3_3_Core>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <array>
#include <vector>

class GpuTimeline {
public:
    static constexpr int framesInFlight = 4;
    static constexpr int measureEvery = 4;
    static constexpr int mostMarks = 48;
    static constexpr double weight = 1.0 / 30;      // a measured frame's weight in the recent averages
    static constexpr qint64 processSampleNs = 1'000'000'000;

    // Creates the query objects in the current context, which must be the one
    // the frames are drawn in. With `processTime`, the timeline also reports
    // the process's GPU busy time per frame; one timeline per process does.
    void initialize(QOpenGLFunctions_3_3_Core* gl, bool processTime = true)
    {
        gl_ = gl; processTime_ = processTime;
        for (auto& frame : frames_) {
            gl_->glGenQueries(mostMarks, frame.queries.data());
            frame.labels.clear(); frame.pending = false;
        }
        current_ = -1; phases_.clear(); frameMs_ = 0; measured_ = 0;
        processClock_.start(); processNs_ = processTime ? renderNs() : -1; processFrames_ = 0; processMsPerFrame_ = -1;
    }
    // Stops using the context before it is destroyed; its query objects go
    // with it, and initialize() starts again in the next context.
    void release() { gl_ = nullptr; current_ = -1; for (auto& frame : frames_) frame.pending = false; }
    void beginFrame()
    {
        if (!gl_) return;
        collect();
        ++processFrames_;
        sampleProcess();
        current_ = -1;
        if (++frameCount_ % measureEvery) return;
        for (int i = 0; i < framesInFlight; ++i) if (!frames_[std::size_t(i)].pending) { current_ = i; break; }
        if (current_ < 0) return;
        frames_[std::size_t(current_)].labels.clear();
        mark(QString());
    }
    void mark(const QString& label)
    {
        if (!gl_ || current_ < 0) return;
        auto& frame = frames_[std::size_t(current_)];
        if (int(frame.labels.size()) >= mostMarks) return;
        gl_->glQueryCounter(frame.queries[frame.labels.size()], GL_TIMESTAMP);
        frame.labels.push_back(label);
    }
    void endFrame(const QString& label)
    {
        mark(label);
        if (current_ >= 0) frames_[std::size_t(current_)].pending = frames_[std::size_t(current_)].labels.size() > 1;
        current_ = -1;
    }
    // The recent average of each phase and of the whole marked frame, in
    // milliseconds, the frames measured, and the process's GPU busy time per
    // frame (null where the driver does not report it).
    QJsonObject status() const
    {
        QJsonObject phases;
        for (auto it = phases_.cbegin(); it != phases_.cend(); ++it) phases.insert(it.key(), it.value());
        return {{QStringLiteral("phasesMs"), phases}, {QStringLiteral("markedFrameMs"), frameMs_},
                {QStringLiteral("framesMeasured"), measured_},
                {QStringLiteral("processBusyMsPerFrame"), processMsPerFrame_ >= 0 ? QJsonValue(processMsPerFrame_) : QJsonValue()}};
    }
private:
    struct Frame {
        std::array<GLuint, mostMarks> queries{};
        std::vector<QString> labels;
        bool pending = false;
    };
    // Reads every frame whose last timestamp the GPU has written.
    void collect()
    {
        for (auto& frame : frames_) {
            if (!frame.pending) continue;
            const int marks = int(frame.labels.size());
            GLint available = 0;
            gl_->glGetQueryObjectiv(frame.queries[std::size_t(marks - 1)], GL_QUERY_RESULT_AVAILABLE, &available);
            if (!available) continue;
            std::array<GLuint64, mostMarks> stamps{};
            for (int m = 0; m < marks; ++m) gl_->glGetQueryObjectui64v(frame.queries[std::size_t(m)], GL_QUERY_RESULT, &stamps[std::size_t(m)]);
            QHash<QString, double> spent;
            for (int m = 1; m < marks; ++m)
                spent[frame.labels[std::size_t(m)]] += double(stamps[std::size_t(m)] - stamps[std::size_t(m - 1)]) / 1e6;
            const double w = std::max(weight, 1.0 / double(measured_ + 1));
            for (auto it = phases_.begin(); it != phases_.end(); ++it) it.value() *= 1 - w;
            for (auto it = spent.cbegin(); it != spent.cend(); ++it) phases_[it.key()] += w * it.value();
            frameMs_ += w * (double(stamps[std::size_t(marks - 1)] - stamps[0]) / 1e6 - frameMs_);
            ++measured_;
            frame.pending = false;
        }
    }
    void sampleProcess()
    {
        if (!processTime_ || processClock_.nsecsElapsed() < processSampleNs) return;
        const qint64 now = renderNs();
        if (now >= 0 && processNs_ >= 0 && processFrames_ > 0) processMsPerFrame_ = double(now - processNs_) / 1e6 / double(processFrames_);
        processNs_ = now; processFrames_ = 0; processClock_.restart();
    }
    // The render engine time of this process's DRM clients in nanoseconds,
    // or -1 when no file descriptor reports it.
    static qint64 renderNs()
    {
        QHash<QByteArray, qint64> clients;
        const QDir fdinfo(QStringLiteral("/proc/self/fdinfo"));
        for (const QString& name : fdinfo.entryList(QDir::Files)) {
            QFile file(fdinfo.filePath(name));
            if (!file.open(QIODevice::ReadOnly)) continue;
            const QByteArray text = file.readAll();
            if (!text.contains("drm-engine-render:")) continue;
            QByteArray client; qint64 ns = -1;
            for (const QByteArray& line : text.split('\n')) {
                if (line.startsWith("drm-client-id:")) client = line.mid(14).trimmed();
                else if (line.startsWith("drm-engine-render:")) ns = line.mid(18).trimmed().split(' ').value(0).toLongLong();
            }
            if (!client.isEmpty() && ns >= 0) clients.insert(client, ns);
        }
        if (clients.isEmpty()) return -1;
        qint64 total = 0;
        for (const qint64 ns : clients) total += ns;
        return total;
    }

    QOpenGLFunctions_3_3_Core* gl_ = nullptr;
    bool processTime_ = true;
    std::array<Frame, framesInFlight> frames_;
    int current_ = -1;
    quint64 frameCount_ = 0;
    QHash<QString, double> phases_;
    double frameMs_ = 0;
    qint64 measured_ = 0;
    QElapsedTimer processClock_;
    qint64 processNs_ = -1, processFrames_ = 0;
    double processMsPerFrame_ = -1;
};
