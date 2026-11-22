#pragma once
#include <QImage>
#include <QRect>
class QPainter;
class QWidget;

struct StageDrawFrame {
    QWidget* widget;
    QRect region;
    QImage& layer;
    bool& dirty;
    quint64& layerPaints;
    void (*paintLayer)(QWidget*, QPainter&);
    void (*paintAnimated)(QWidget*, QPainter&, const QRect&);
};
void drawStageFrame(void* frame);
