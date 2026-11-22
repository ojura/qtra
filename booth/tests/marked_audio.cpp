// Draw with the real module and put an identifying colour in this generation's GL image.
#define drawAudioFrame originalAudioFrame
#include "../../snippets/audio_draw.cpp"
#undef drawAudioFrame

void drawAudioFrame(void* data)
{
    originalAudioFrame(data);
    auto& frame = *static_cast<AudioDrawFrame*>(data);
    if (frame.slice) return;
    auto* gl = frame.gl;
    GLint viewport[4], box[4];
    GLfloat clear[4];
    gl->glGetIntegerv(GL_VIEWPORT, viewport);
    gl->glGetIntegerv(GL_SCISSOR_BOX, box);
    gl->glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    const bool scissor = gl->glIsEnabled(GL_SCISSOR_TEST);
    gl->glEnable(GL_SCISSOR_TEST);
    gl->glClearColor(0x23 / 255.f, 0x59 / 255.f, 0xd5 / 255.f, 1);
    for (int x = 20; x < viewport[2]; x += 140) {
        for (int y = 30; y < viewport[3]; y += 170) {
            gl->glScissor(x, y, 19, 13);
            gl->glClear(GL_COLOR_BUFFER_BIT);
        }
    }
    gl->glClearColor(clear[0], clear[1], clear[2], clear[3]);
    gl->glScissor(box[0], box[1], box[2], box[3]);
    if (!scissor) gl->glDisable(GL_SCISSOR_TEST);
}
