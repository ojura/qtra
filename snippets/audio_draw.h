#pragma once
class QMatrix4x4;
class QOpenGLFunctions;
class QOpenGLShaderProgram;
class QOpenGLVertexArrayObject;
namespace scene { struct DepthSlice; }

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
};
void drawAudioFrame(void* frame);
