// Compares the audio waterfall drawn by its shader (snippets/audio_waterfall.h,
// drawn by drawAudioFrame in snippets/audio_draw.cpp) with the same history
// drawn as blended rectangles, the way the module drew it before. Both
// drawings go into multisampled framebuffers of the cube's size, with the
// cube's projection, sample count and clear colour. The module answers with
// the comparison of the two resolved images; tests/test_audio_waterfall.py
// checks it on a private host.
//
// Requests, run under render:
//
//   {"drift": D, "rows": N}   draws a synthetic history of N rows (96 by
//     default) that has drifted by D rows (0.37 by default). The answer gives
//     the number of pixels compared and the number that differ; the largest
//     difference in any channel; the number of pixels that differ by more
//     than 2 in some channel, in all and away from the pixel columns and rows
//     that have a sample within 1/64 pixel of a cell's edge, with up to 20 of
//     the latter as [x, y, difference]; the numbers of such columns and rows;
//     the number of pixels changed by the rectangles; and the sample count.
//   {"shaderDrift": D}   draws the shader's waterfall with drift D while the
//     rectangles keep the request's drift, so the test can check that the
//     comparison reports a waterfall drawn in the wrong place.
//   {"saveTo": folder}   also writes both images' stored bytes to
//     rectangles.raw and shader.raw there, 4 bytes per pixel from the bottom
//     row up.

#include "agent/agent_abi.h"
#include "agent/module_handover.h"
#include "audio_acts.h"
#include "audio_draw.h"
#include "audio_waterfall.h"
#include "cube_widget.h"
#include "demo/scene.h"

#include <QApplication>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <vector>

namespace {

constexpr const char* name = "waterfall probe";

// The program that drew the waterfall's rectangles: the position and the
// colour of each vertex, as in the module's glow program.
constexpr auto colourVertex = R"glsl(#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec4 inColor;
uniform mat4 projection;
out vec4 vertexColor;
void main() { vertexColor = inColor; gl_Position = projection * vec4(inPosition, 1.0); }
)glsl";
constexpr auto colourFragment = R"glsl(#version 330 core
in vec4 vertexColor;
out vec4 fragmentColor;
void main() { fragmentColor = vertexColor; }
)glsl";

CubeWidget* findCube()
{
    for (auto* widget : QApplication::allWidgets())
        if (auto* cube = qobject_cast<CubeWidget*>(widget)) return cube;
    return nullptr;
}

// A history of `rows` samples whose bands rise and fall across the columns and
// over time, with silent stretches, so cells range from dark to full.
audio_acts::History synthetic(const int rows, audio_analysis::Frame& last)
{
    audio_acts::History history;
    for (int i = 0; i < rows; ++i) {
        audio_analysis::Frame frame;
        for (int band = 0; band < audio_analysis::bandCount; ++band) {
            const float wave = .5F + .5F * std::sin(band * .37F + i * .21F) * std::cos(i * .05F + band * .11F);
            frame.bands[band] = (i % 17 < 3) ? 0.0F : std::clamp(wave, 0.0F, 1.0F);
        }
        frame.captureSeconds = i * audio_acts::History::interval * 1.0001;
        history.sample(frame);
        last = frame;
    }
    return history;
}

// The waterfall's background and cells as the module drew them before the
// shader: a background rectangle and one rectangle per cell.
std::vector<audio_acts::Vertex> rectangles(const audio_acts::History& history, const float drift,
                                           const float aspect, const float height)
{
    using L = audio_acts::WaterfallLayout;
    std::vector<audio_acts::Vertex> out;
    audio_acts::Canvas c(out, aspect, height);
    c.fadeRect(L::backgroundLeft, L::bottom, L::backgroundRight, L::top,
               QVector3D(L::backgroundColour[0], L::backgroundColour[1], L::backgroundColour[2]),
               L::backgroundAlpha[0], L::backgroundAlpha[1]);
    for (int age = history.count - 1; age >= 0; --age) {
        const audio_acts::History::Row& row = history.ago(age);
        const float y = L::top - (age + drift) * L::rowHeight;
        const float fade = audio_acts::waterFade(age);
        for (int col = 0; col < L::columns; ++col) {
            const auto cell = audio_acts::waterCell(row, col);
            const float x = L::cellLeft + col * (L::cellSpan / L::columns);
            c.rect(x, y - L::rowHeight * L::cellFill, x + (L::cellSpan / L::columns) * L::cellFill, y,
                   QVector3D(cell[0], cell[1], cell[2]), cell[3] * fade);
        }
    }
    return out;
}

QJsonObject compare(const QJsonObject& request, QByteArray& error)
{
    CubeWidget* cube = findCube();
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (!cube || !context) { error = "the cube widget's context is not current"; return {}; }
    auto* core = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(context);
    if (!core || !core->initializeOpenGLFunctions()) { error = "OpenGL 3.3 core functions are missing"; return {}; }
    // Restores the framebuffers, the viewport, the program, the buffers, the
    // texture of unit 0 and the blend and depth state of the cube's paint.
    const scene::Scene::TargetState saved(core);
    QOpenGLFunctions* gl = context->functions();

    const int rows = request.value(QStringLiteral("rows")).toInt(audio_acts::History::capacity);
    const float drift = static_cast<float>(request.value(QStringLiteral("drift")).toDouble(.37));
    const float shaderDrift = static_cast<float>(request.value(QStringLiteral("shaderDrift")).toDouble(drift));
    audio_analysis::Frame last;
    const audio_acts::History history = synthetic(rows, last);

    const QSize size = cube->size() * cube->devicePixelRatioF();
    const QMatrix4x4 projection = cube->m_projection;
    const float aspect = projection(0, 0) > 1.0e-5F ? projection(1, 1) / projection(0, 0) : 1.0F;
    // The cube's clear colour, set by its paint before the render executor
    // runs, so the waterfall is drawn over what it covers in the cube.
    std::array<GLfloat, 4> under{};
    gl->glGetFloatv(GL_COLOR_CLEAR_VALUE, under.data());
    GLint samples = 0;
    gl->glGetIntegerv(GL_SAMPLES, &samples);
    QOpenGLFramebufferObjectFormat format;
    format.setSamples(std::max(samples, 0));
    format.setInternalTextureFormat(GL_RGBA8);
    QOpenGLFramebufferObject before(size, format), after(size, format);
    if (!before.isValid() || !after.isValid()) { error = "the probe's framebuffers are incomplete"; return {}; }
    const auto clear = [gl, size, &under](QOpenGLFramebufferObject& target) {
        target.bind();
        gl->glViewport(0, 0, size.width(), size.height());
        gl->glDisable(GL_SCISSOR_TEST);
        gl->glClearColor(under[0], under[1], under[2], under[3]);
        gl->glClear(GL_COLOR_BUFFER_BIT);
        gl->glDisable(GL_DEPTH_TEST);
        gl->glDepthMask(GL_FALSE);
        gl->glEnable(GL_BLEND);
        gl->glBlendEquation(GL_FUNC_ADD);
    };

    // The rectangles, drawn as the glow triangles are: GL_SRC_ALPHA, GL_ONE.
    QOpenGLShaderProgram colour;
    if (!colour.addShaderFromSourceCode(QOpenGLShader::Vertex, colourVertex)
        || !colour.addShaderFromSourceCode(QOpenGLShader::Fragment, colourFragment) || !colour.link()) {
        error = colour.log().toUtf8(); return {};
    }
    const std::vector<audio_acts::Vertex> triangles = rectangles(history, drift, aspect, size.height());
    QOpenGLVertexArrayObject triangleArray; triangleArray.create(); triangleArray.bind();
    QOpenGLBuffer triangleBuffer(QOpenGLBuffer::VertexBuffer); triangleBuffer.create(); triangleBuffer.bind();
    triangleBuffer.allocate(triangles.data(), static_cast<int>(triangles.size() * sizeof(audio_acts::Vertex)));
    colour.bind();
    colour.enableAttributeArray(0); colour.setAttributeBuffer(0, GL_FLOAT, 0, 3, sizeof(audio_acts::Vertex));
    colour.enableAttributeArray(1); colour.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 4, sizeof(audio_acts::Vertex));
    clear(before);
    gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    colour.setUniformValue("projection", projection);
    gl->glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(triangles.size()));
    colour.release(); triangleArray.release(); triangleBuffer.release();

    // The shader's waterfall, through the module's own drawing function.
    QOpenGLShaderProgram water, unusedGlow, unusedPoints;
    if (!water.addShaderFromSourceCode(QOpenGLShader::Vertex, audio_waterfall::vertexShader())
        || !water.addShaderFromSourceCode(QOpenGLShader::Fragment, audio_waterfall::fragmentShader()) || !water.link()) {
        error = water.log().toUtf8(); return {};
    }
    water.bind(); audio_waterfall::setLayout(water); water.release();
    gl->glActiveTexture(GL_TEXTURE0);
    const GLuint texture = audio_waterfall::createTexture(*gl);
    gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    audio_waterfall::Cells cells;
    for (int slot = 0; slot < audio_acts::History::capacity; ++slot) cells.compute(history, slot);
    audio_waterfall::upload(*gl, cells, history);
    const auto corners = audio_waterfall::quad(aspect);
    QOpenGLVertexArrayObject quadArray, unusedArray; quadArray.create(); quadArray.bind();
    QOpenGLBuffer quadBuffer(QOpenGLBuffer::VertexBuffer); quadBuffer.create(); quadBuffer.bind();
    quadBuffer.allocate(corners.data(), static_cast<int>(sizeof(corners)));
    water.bind();
    water.enableAttributeArray(0); water.setAttributeBuffer(0, GL_FLOAT, 0, 3, sizeof(audio_waterfall::QuadVertex));
    water.enableAttributeArray(1); water.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 2, sizeof(audio_waterfall::QuadVertex));
    water.release(); quadArray.release(); quadBuffer.release();
    clear(after);
    std::array<QVector2D, audio_waterfall::maxSamples> positions;
    const int sampleCount = audio_waterfall::samplePositions(positions);
    const AudioWaterfall waterfall{water, quadArray, texture, history.count, shaderDrift};
    AudioDrawFrame frame{gl, nullptr, projection, unusedGlow, unusedArray, 0, unusedPoints, unusedArray, 0, &waterfall};
    drawAudioFrame(&frame);
    gl->glDeleteTextures(1, &texture);

    // Converting between the premultiplied formats only reorders the bytes,
    // so each channel keeps the value stored in the framebuffer.
    const QImage reference = before.toImage(false).convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const QImage drawn = after.toImage(false).convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const QRgb background = qRgba(qRound(under[0] * 255), qRound(under[1] * 255), qRound(under[2] * 255), qRound(under[3] * 255));
    // The pixel columns and rows that have a sample within edgeTolerance of a
    // cell's edge, or of the background's lower edge. There the rasterizer,
    // which snaps the rectangles' corners to its subpixel grid, and the
    // shader, which computes the edge in floating point, can put the edge on
    // different sides of the sample.
    constexpr double edgeTolerance = 1.0 / 64;
    using L = audio_acts::WaterfallLayout;
    const auto window = [&](const float x, const float y) {
        const QVector3D view = audio_acts::canvasToView(QVector2D(x, y), aspect);
        const QVector3D ndc = projection.map(view);
        return QPointF((ndc.x() * .5 + .5) * size.width(), (ndc.y() * .5 + .5) * size.height());
    };
    std::vector<bool> edgeColumn(size.width(), false), edgeRow(size.height(), false);
    const auto mark = [&](std::vector<bool>& lines, const double at, const bool vertical) {
        for (int i = 0; i < sampleCount; ++i) {
            const double offset = vertical ? positions[i].x() : positions[i].y();
            const double pixel = std::round(at - offset);
            if (std::abs(at - offset - pixel) < edgeTolerance && pixel >= 0 && pixel < double(lines.size()))
                lines[static_cast<size_t>(pixel)] = true;
        }
    };
    for (int col = 0; col < L::columns; ++col) {
        const float x = L::cellLeft + col * (L::cellSpan / L::columns);
        mark(edgeColumn, window(x, 0).x(), true);
        mark(edgeColumn, window(x + (L::cellSpan / L::columns) * L::cellFill, 0).x(), true);
    }
    for (int age = 0; age < history.count; ++age) {
        const float y = L::top - (age + drift) * L::rowHeight;
        mark(edgeRow, window(0, y).y(), false);
        mark(edgeRow, window(0, y - L::rowHeight * L::cellFill).y(), false);
    }
    mark(edgeRow, window(0, L::bottom).y(), false);

    // A difference of up to 2 in a channel comes from rounding, which the
    // comparison accepts anywhere (tests/test_audio_waterfall.py).
    qint64 differing = 0, beyondTwo = 0, beyondTwoAwayFromEdges = 0, changed = 0;
    int largest = 0;
    QJsonArray unexplained;
    for (int y = 0; y < reference.height(); ++y) {
        const auto* a = reinterpret_cast<const QRgb*>(reference.constScanLine(y));
        const auto* b = reinterpret_cast<const QRgb*>(drawn.constScanLine(y));
        for (int x = 0; x < reference.width(); ++x) {
            const int channels[4] = {std::abs(qRed(a[x]) - qRed(b[x])), std::abs(qGreen(a[x]) - qGreen(b[x])),
                                     std::abs(qBlue(a[x]) - qBlue(b[x])), std::abs(qAlpha(a[x]) - qAlpha(b[x]))};
            const int most = *std::max_element(std::begin(channels), std::end(channels));
            if (most > 0) ++differing;
            if (most > 2) ++beyondTwo;
            if (most > 2 && !edgeColumn[x] && !edgeRow[y]) {
                ++beyondTwoAwayFromEdges;
                if (unexplained.size() < 20) unexplained.append(QJsonArray{x, y, most});
            }
            largest = std::max(largest, most);
            if (std::abs(qRed(a[x]) - qRed(background)) + std::abs(qGreen(a[x]) - qGreen(background))
                + std::abs(qBlue(a[x]) - qBlue(background)) > 3) ++changed;
        }
    }
    const QString folder = request.value(QStringLiteral("saveTo")).toString();
    if (!folder.isEmpty()) {
        // The stored bytes, without the unpremultiplication of an image file.
        for (const auto& [file, image] : {std::pair{QStringLiteral("/rectangles.raw"), &reference},
                                          std::pair{QStringLiteral("/shader.raw"), &drawn}}) {
            QFile out(folder + file);
            if (out.open(QIODevice::WriteOnly))
                out.write(reinterpret_cast<const char*>(image->constBits()), image->sizeInBytes());
        }
    }
    return {{QStringLiteral("pixels"), qint64(reference.width()) * reference.height()},
            {QStringLiteral("width"), reference.width()}, {QStringLiteral("height"), reference.height()},
            {QStringLiteral("differing"), differing}, {QStringLiteral("beyondTwo"), beyondTwo},
            {QStringLiteral("beyondTwoAwayFromEdges"), beyondTwoAwayFromEdges},
            {QStringLiteral("unexplained"), unexplained},
            {QStringLiteral("edgeColumns"), qint64(std::count(edgeColumn.begin(), edgeColumn.end(), true))},
            {QStringLiteral("edgeRows"), qint64(std::count(edgeRow.begin(), edgeRow.end(), true))},
            {QStringLiteral("largest"), largest}, {QStringLiteral("changed"), changed},
            {QStringLiteral("samples"), samples}, {QStringLiteral("rows"), history.count}};
}

void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    QByteArray error;
    const QJsonObject answer = compare(module_handover::request(host), error);
    if (!error.isEmpty()) { host->fail(host->invocation_context, error.constData()); return; }
    module_handover::complete(host, answer);
}

void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    host->complete_json(host->invocation_context, "{\"released\":true}");
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    name,
    &run,
    &release,
    "render",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
