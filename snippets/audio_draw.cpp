#include "audio_draw.h"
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
