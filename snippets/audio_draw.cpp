#include "audio_draw.h"
#include "audio_waterfall.h"
#include "agent/drawing_generation.h"
#include "demo/scene.h"
#include <QOpenGLFunctions>
#include <QOpenGLVertexArrayObject>

QTRA_DRAWING_UNIT;

void drawAudioFrame(void* data)
{
    const auto& frame = *static_cast<AudioDrawFrame*>(data);
    auto* gl = frame.gl;
    const auto* slice = frame.slice;
    // The scene saves and restores the GL state around each callback,
    // including the program, the vertex array object, the buffers, the blend
    // factors and equations, the depth state and PROGRAM_POINT_SIZE. The ring
    // glows are depth-tested against the opaque texels of the cube and the
    // actors and do not write depth. The linear acts are drawn without depth
    // testing, as one composition in the background.
    if (slice != nullptr) {
        gl->glEnable(GL_DEPTH_TEST);
        gl->glDepthFunc(GL_LESS);
    } else {
        gl->glDisable(GL_DEPTH_TEST);
    }
    gl->glEnable(GL_BLEND);
    gl->glBlendEquation(GL_FUNC_ADD);
    gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    gl->glDepthMask(GL_FALSE);
    gl->glDisable(GL_CULL_FACE);

    const auto bindSlice = [slice](QOpenGLShaderProgram& program) {
        if (slice != nullptr) {
            slice->apply(program);
        } else {
            scene::DepthSlice::disable(program);
        }
    };
    if (frame.waterfall != nullptr) {
        // The quad's shader adds each sample's colour already multiplied by
        // its alpha, and its alpha squared, as GL_SRC_ALPHA and GL_ONE add
        // them for the triangles.
        const AudioWaterfall& water = *frame.waterfall;
        std::array<QVector2D, audio_waterfall::maxSamples> positions;
        const int samples = audio_waterfall::samplePositions(positions);
        gl->glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
        water.program.bind();
        water.program.setUniformValue("projection", frame.preparedProjection);
        water.program.setUniformValue("count", water.count);
        water.program.setUniformValue("drift", water.drift);
        water.program.setUniformValueArray("samplePositions", positions.data(), samples);
        water.program.setUniformValue("sampleCount", samples);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, water.texture);
        water.array.bind();
        gl->glDrawArrays(GL_TRIANGLES, 0, 6);
        water.array.release();
        water.program.release();
        gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    }
    if (frame.triangleCount != 0) {
        frame.glowProgram.bind();
        frame.glowProgram.setUniformValue("projection", frame.preparedProjection);
        bindSlice(frame.glowProgram);
        frame.glowArray.bind();
        gl->glDrawArrays(GL_TRIANGLES, 0, frame.triangleCount);
        frame.glowArray.release();
        frame.glowProgram.release();
    }

    if (frame.pointCount != 0) {
        gl->glEnable(GL_PROGRAM_POINT_SIZE);
        frame.pointProgram.bind();
        frame.pointProgram.setUniformValue("projection", frame.preparedProjection);
        bindSlice(frame.pointProgram);
        frame.pointArray.bind();
        gl->glDrawArrays(GL_POINTS, 0, frame.pointCount);
        frame.pointArray.release();
        frame.pointProgram.release();
    }
}
