#pragma once

// The waterfall's background and cells, drawn by one quad whose fragment
// shader reads the cells from a texture (audio_acts.h, WaterfallLayout).
//
// Drawn as geometry, the waterfall is 4,608 blended rectangles over a
// background rectangle, built and uploaded again for every frame. The quad
// covers the same area, and its shader evaluates the background and the cells
// at each of the framebuffer's sample positions, so the result matches the
// rectangles drawn with multisampling: a sample inside a cell receives that
// cell's colour, and a sample in a gap between cells receives only the
// background. The shader adds the samples' contributions and divides by the
// number of samples inside the quad, and the quad is drawn with additive
// blending (GL_ONE, GL_ONE), so each sample the quad covers receives the
// pixel's average, and the resolve gives the same value as the rectangles'
// samples did. Where all of a pixel's samples lie in the same cell, or in the
// same gap, the shader evaluates the pixel's centre once for all of them.
//
// The texture has one row per age and one texel per column. A texel holds
// what the cell's rectangle added to a sample under GL_SRC_ALPHA and GL_ONE:
// its colour times its alpha, and its alpha squared, with the alpha already
// faded by age. The ages move by one row with each new sample, so the texture
// is rewritten then, from cell values cached per history slot.

#include "audio_acts.h"

#include <QByteArray>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>

#include <array>
#include <vector>

namespace audio_waterfall {

// The most sample positions the shader evaluates per pixel.
constexpr int maxSamples = 16;

// One vertex of the quad: its view-space position and its position in the
// canvas's normalized coordinates.
struct QuadVertex {
    float x, y, z;
    float canvasX, canvasY;
};

inline QByteArray vertexShader()
{
    return QByteArrayLiteral(R"glsl(#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inCanvas;
uniform mat4 projection;
out vec2 canvas;

void main()
{
    canvas = inCanvas;
    gl_Position = projection * vec4(inPosition, 1.0);
}
)glsl");
}

inline QByteArray fragmentShader()
{
    QByteArray source = QByteArrayLiteral("#version 330 core\n");
    source += "#define MAX_SAMPLES " + QByteArray::number(maxSamples) + "\n";
    source += QByteArrayLiteral(R"glsl(
in vec2 canvas;
out vec4 fragmentColor;

// One row per age, one texel per column: the colour times the alpha, and the
// alpha squared, of the cell's rectangle.
uniform sampler2D cells;
uniform int count;
// How far the rows have moved down since the newest sample, in rows.
uniform float drift;
// The framebuffer's sample positions within a pixel.
uniform vec2 samplePositions[MAX_SAMPLES];
uniform int sampleCount;

uniform float top;
uniform float bottom;
uniform float rowHeight;
uniform float cellLeft;
uniform float cellPitch;
uniform float cellFill;
uniform int columns;
uniform float backgroundLeft;
uniform float backgroundRight;
uniform vec3 backgroundColour;
uniform vec2 backgroundAlpha;

// What the background and the cell at point p add to a sample.
vec4 contribution(vec2 p, vec4 background)
{
    vec4 sum = p.y >= bottom ? background : vec4(0.0);
    float row = (top - p.y) / rowHeight - drift;
    float column = (p.x - cellLeft) / cellPitch;
    int age = int(floor(row));
    int col = int(floor(column));
    if (row >= 0.0 && age < count && row - float(age) <= cellFill
        && col >= 0 && col < columns && column - float(col) <= cellFill)
        sum += texelFetch(cells, ivec2(col, age), 0);
    return sum;
}

bool inQuad(vec2 p)
{
    return p.x >= backgroundLeft && p.x <= backgroundRight && p.y >= bottom - rowHeight && p.y <= top;
}

// Whether every position within reach of x, in units of a cell's pitch, lies
// on the same side of the cell's edges at 0 and fill.
bool sameSide(float x, float reach, float fill)
{
    float inCell = x - floor(x);
    return floor(x - reach) == floor(x + reach)
        && (inCell + reach <= fill || inCell - reach > fill);
}

void main()
{
    vec2 acrossX = dFdx(canvas);
    vec2 acrossY = dFdy(canvas);
    // The background's alpha is a vertex attribute of the rectangle drawn
    // before, so it is evaluated at the pixel's centre for every sample.
    float backgroundA = mix(backgroundAlpha.x, backgroundAlpha.y, (canvas.y - bottom) / (top - bottom));
    vec4 background = vec4(backgroundColour * backgroundA, backgroundA * backgroundA);
    // A sample lies within half a pixel of the centre on each axis.
    vec2 reach = 0.5 * (abs(acrossX) + abs(acrossY));
    float row = (top - canvas.y) / rowHeight - drift;
    float column = (canvas.x - cellLeft) / cellPitch;
    if (inQuad(canvas - reach) && inQuad(canvas + reach)
        && (canvas.y - reach.y >= bottom || canvas.y + reach.y < bottom)
        && sameSide(row, reach.y / rowHeight, cellFill) && sameSide(column, reach.x / cellPitch, cellFill)) {
        fragmentColor = contribution(canvas, background);
        return;
    }
    vec4 sum = vec4(0.0);
    int inside = 0;
    for (int s = 0; s < sampleCount; ++s) {
        vec2 p = canvas + acrossX * (samplePositions[s].x - 0.5) + acrossY * (samplePositions[s].y - 0.5);
        // The quad reaches one row below the background, where the oldest
        // row's cells end while the rows drift.
        if (!inQuad(p)) continue;
        ++inside;
        sum += contribution(p, background);
    }
    if (inside == 0) discard;
    fragmentColor = sum / float(inside);
}
)glsl");
    return source;
}

// Sets the uniforms that do not change between frames. The program must be
// bound.
inline void setLayout(QOpenGLShaderProgram& program)
{
    using L = audio_acts::WaterfallLayout;
    program.setUniformValue("cells", 0);
    program.setUniformValue("top", L::top);
    program.setUniformValue("bottom", L::bottom);
    program.setUniformValue("rowHeight", L::rowHeight);
    program.setUniformValue("cellLeft", L::cellLeft);
    program.setUniformValue("cellPitch", L::cellSpan / L::columns);
    program.setUniformValue("cellFill", L::cellFill);
    program.setUniformValue("columns", L::columns);
    program.setUniformValue("backgroundLeft", L::backgroundLeft);
    program.setUniformValue("backgroundRight", L::backgroundRight);
    program.setUniformValue("backgroundColour", L::backgroundColour[0], L::backgroundColour[1], L::backgroundColour[2]);
    program.setUniformValue("backgroundAlpha", L::backgroundAlpha[0], L::backgroundAlpha[1]);
}

// The quad's six vertices for this aspect ratio.
inline std::array<QuadVertex, 6> quad(const float aspect)
{
    using L = audio_acts::WaterfallLayout;
    const auto at = [aspect](const float x, const float y) {
        const QVector3D view = audio_acts::canvasToView(QVector2D(x, y), aspect);
        return QuadVertex{view.x(), view.y(), view.z(), x, y};
    };
    const float low = L::bottom - L::rowHeight;
    const QuadVertex a = at(L::backgroundLeft, low), b = at(L::backgroundRight, low);
    const QuadVertex c = at(L::backgroundRight, L::top), d = at(L::backgroundLeft, L::top);
    return {a, b, c, a, c, d};
}

// The cells of each history slot before the fade with age, in the order of
// audio_acts::waterCell. A slot's cells are computed once, when its row is
// sampled.
struct Cells {
    std::array<std::array<std::array<float, 4>, audio_acts::WaterfallLayout::columns>, audio_acts::History::capacity> bySlot{};

    void compute(const audio_acts::History& history, const int slot)
    {
        for (int col = 0; col < audio_acts::WaterfallLayout::columns; ++col)
            bySlot[slot][col] = audio_acts::waterCell(history.rows[slot], col);
    }
};

// The texels for the history's ages: what each cell's rectangle added to a
// sample, as described at the top of this file.
inline std::vector<GLfloat> texels(const Cells& cells, const audio_acts::History& history)
{
    constexpr int columns = audio_acts::WaterfallLayout::columns;
    std::vector<GLfloat> out(audio_acts::History::capacity * columns * 4, 0.0F);
    for (int age = 0; age < history.count; ++age) {
        const int slot = (history.head - age + audio_acts::History::capacity) % audio_acts::History::capacity;
        const float fade = audio_acts::waterFade(age);
        for (int col = 0; col < columns; ++col) {
            const std::array<float, 4>& cell = cells.bySlot[slot][col];
            const float alpha = cell[3] * fade;
            GLfloat* texel = out.data() + (age * columns + col) * 4;
            texel[0] = cell[0] * alpha;
            texel[1] = cell[1] * alpha;
            texel[2] = cell[2] * alpha;
            texel[3] = alpha * alpha;
        }
    }
    return out;
}

// Creates the cells texture. The caller keeps the texture binding of unit 0.
inline GLuint createTexture(QOpenGLFunctions& gl)
{
    GLuint texture = 0;
    gl.glGenTextures(1, &texture);
    gl.glBindTexture(GL_TEXTURE_2D, texture);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, audio_acts::WaterfallLayout::columns,
                    audio_acts::History::capacity, 0, GL_RGBA, GL_FLOAT, nullptr);
    return texture;
}

// Writes the texels for the history's ages. The texture must be bound to
// GL_TEXTURE_2D, and the unpack state must be the default.
inline void upload(QOpenGLFunctions& gl, const Cells& cells, const audio_acts::History& history)
{
    const std::vector<GLfloat> data = texels(cells, history);
    gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, audio_acts::WaterfallLayout::columns, audio_acts::History::capacity,
                       GL_RGBA, GL_FLOAT, data.data());
}

// The framebuffer's sample positions, or the pixel's centre when the current
// target is not multisampled.
inline int samplePositions(std::array<QVector2D, maxSamples>& positions)
{
    QOpenGLContext* context = QOpenGLContext::currentContext();
    QOpenGLExtraFunctions* gl = context->extraFunctions();
    GLint samples = 0;
    gl->glGetIntegerv(GL_SAMPLES, &samples);
    if (samples <= 1 || !gl->glIsEnabled(GL_MULTISAMPLE)) {
        positions[0] = QVector2D(.5F, .5F);
        return 1;
    }
    const int used = std::min(samples, maxSamples);
    for (int i = 0; i < used; ++i) {
        GLfloat position[2] = {.5F, .5F};
        gl->glGetMultisamplefv(GL_SAMPLE_POSITION, static_cast<GLuint>(i), position);
        positions[i] = QVector2D(position[0], position[1]);
    }
    return used;
}

} // namespace audio_waterfall
