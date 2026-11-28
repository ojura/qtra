#include "stage_draw.h"
#include "agent/drawing_generation.h"
#include <QPainter>
#include <QWidget>
#include <cmath>

QTRA_DRAWING_UNIT;

void drawStageFrame(void* data)
{
    auto& f = *static_cast<StageDrawFrame*>(data);
    // The parts of the UI that change with the state are drawn into a cached
    // layer once per change. A paint copies the dirty part of that layer and
    // then draws the parts that change with time.
    const qreal ratio = f.widget->devicePixelRatioF();
    const QSize pixels(int(std::ceil(f.widget->width() * ratio)), int(std::ceil(f.widget->height() * ratio)));
    if (f.dirty || f.layer.size() != pixels) {
        f.layer = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
        f.layer.setDevicePixelRatio(ratio); f.layer.fill(Qt::transparent);
        QPainter layer(&f.layer); f.paintLayer(f.widget, layer);
        f.dirty = false; ++f.layerPaints;
    }
    QPainter p(f.widget);
    const QRect dirty = f.region;
    p.drawImage(QRectF(dirty), f.layer, QRectF(QPointF(dirty.topLeft()) * ratio, QSizeF(dirty.size()) * ratio));
    f.paintAnimated(f.widget, p, dirty);
}
