// Mark the actual backing-store layer so a successful module run or GL draw
// on its own does not count as a successful presentation.
#define drawStageFrame originalStageFrame
#include "../stage/stage_draw.cpp"
#undef drawStageFrame

void drawStageFrame(void* data)
{
    originalStageFrame(data);
    auto* widget = static_cast<StageDrawFrame*>(data)->widget;
    QPainter painter(widget);
    for (int x = 60; x < widget->width(); x += 140) {
        for (int y = 65; y < widget->height(); y += 170)
            painter.fillRect(x, y, 21, 14, QColor(0x77, 0xdb, 0x31));
    }
}
