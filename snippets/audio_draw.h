#pragma once
class QMatrix4x4;
class QOpenGLFunctions;
class QOpenGLShaderProgram;
class QOpenGLVertexArrayObject;
namespace scene { struct DepthSlice; }

// The waterfall's quad and the values its shader reads for this frame
// (audio_waterfall.h).
struct AudioWaterfall {
    QOpenGLShaderProgram& program;
    QOpenGLVertexArrayObject& array;
    unsigned texture;
    int count;
    float drift;
};

struct AudioDrawFrame {
    QOpenGLFunctions* gl;
    const scene::DepthSlice* slice;
    const QMatrix4x4& preparedProjection;
    QOpenGLShaderProgram& glowProgram;
    QOpenGLVertexArrayObject& glowArray;
    int triangleCount;
    QOpenGLShaderProgram& pointProgram;
    QOpenGLVertexArrayObject& pointArray;
    int pointCount;
    // Set when the waterfall is drawn.
    const AudioWaterfall* waterfall;
};
void drawAudioFrame(void* frame);
