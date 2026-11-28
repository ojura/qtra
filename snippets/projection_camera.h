#pragma once

// A camera for the cube's widget. The widget does not have a camera of its
// own.
//
// The widget's view is a fixed translation in paintGL(), and every overlay
// builds its own view from the same constant (cubeViewDistance). All of them
// share the widget's projection matrix, so the camera is multiplied into that
// matrix: the projection becomes base x camera view x (the widget's
// translation undone). That places the eye where the camera says, both for
// the widget's own drawing and for every overlay, and the widget and the
// overlays do not need to know about the camera.
//
// resizeGL() rewrites the projection, so before each use the camera compares
// the projection with the last matrix it wrote there. When the two differ,
// the projection is the new base. release() puts the base back if the
// projection still holds the camera's last matrix.
//
// A snippet that uses the camera owns the projection while it is installed,
// so only one such snippet should be installed at a time. The snippets that
// use the camera also replace the widget's mesh, so the vertex buffer claims
// that keep mesh replacements exclusive (cube_mesh.h) keep the camera
// exclusive as well.

#include "cube_widget.h"

#include <QEvent>
#include <QMatrix4x4>
#include <QMouseEvent>
#include <QObject>
#include <QQuaternion>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

namespace projection_camera {

struct Camera {
    // The rotation of the world in the view. It is applied to a vertex before
    // the translation that moves the world back from the eye.
    QQuaternion orbit;
    float distance = cubeViewDistance;

    QMatrix4x4 base;
    QMatrix4x4 written;
    bool haveWritten = false;
    // apply() stores the whole view matrix of the last frame here, with its
    // translation and rotation, for a scene that needs to know where the eye
    // is.
    QMatrix4x4 view;

    bool dragging = false;
    QPointF lastPointer;
};

inline constexpr float nearest = 2.4F;
inline constexpr float furthest = 30.0F;

// Writes the camera into the widget's projection. `follow` turns the world
// further after the orbit, so the camera can keep pace with something that
// moves, for example by riding along with a planet.
inline void apply(Camera& camera, CubeWidget* cube, const QQuaternion& follow = QQuaternion())
{
    if (!camera.haveWritten || cube->m_projection != camera.written) {
        camera.base = cube->m_projection;
    }
    QMatrix4x4 view;
    view.translate(0.0F, 0.0F, -camera.distance);
    view.rotate(camera.orbit * follow);
    camera.view = view;
    QMatrix4x4 undo;
    undo.translate(0.0F, 0.0F, cubeViewDistance);
    cube->m_projection = camera.base * view * undo;
    camera.written = cube->m_projection;
    camera.haveWritten = true;
}

// Restores the widget's own projection if the projection still holds the
// matrix written by this camera.
inline void release(Camera& camera, CubeWidget* cube)
{
    if (camera.haveWritten && cube->m_projection == camera.written) {
        cube->m_projection = camera.base;
    }
    camera.haveWritten = false;
}

// Turns the view by `across` and `up` degrees, as dragging does. The turns
// are about the view's own vertical and horizontal axes, so the world follows
// the pointer however it is already turned.
inline void orbit(Camera& camera, const float across, const float up)
{
    camera.orbit = QQuaternion::fromAxisAndAngle(1.0F, 0.0F, 0.0F, up)
        * QQuaternion::fromAxisAndAngle(0.0F, 1.0F, 0.0F, across) * camera.orbit;
    camera.orbit.normalize();
}

inline void setDistance(Camera& camera, const float distance)
{
    camera.distance = std::clamp(distance, nearest, furthest);
}

inline void reset(Camera& camera)
{
    camera.orbit = QQuaternion();
    camera.distance = cubeViewDistance;
}

// An event filter for the cube's widget: dragging with the left button
// orbits, the wheel zooms, and a double click resets the camera. The widget
// does not handle pointer input itself. The owner supplies the action for each
// gesture as a function, so it can apply the camera in its own way, and when
// its camera() returns nullptr, the filter lets the event through.
class Pointer final : public QObject {
public:
    struct Actions {
        std::function<Camera*()> camera;            // nullptr unless a camera is installed
        std::function<void(float, float)> orbit;   // degrees across and up
        std::function<void(float)> zoom;           // a factor applied to the distance
        std::function<void()> reset;
    };

    Pointer(CubeWidget* cube, Actions actions) : QObject(cube), m_cube(cube), m_actions(std::move(actions)) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        Camera* camera = watched == m_cube ? m_actions.camera() : nullptr;
        if (camera == nullptr) {
            return false;
        }
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() != Qt::LeftButton) {
                return false;
            }
            camera->dragging = true;
            camera->lastPointer = mouse->position();
            return true;
        }
        case QEvent::MouseMove: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (!camera->dragging || (mouse->buttons() & Qt::LeftButton) == 0) {
                return false;
            }
            const QPointF delta = mouse->position() - camera->lastPointer;
            camera->lastPointer = mouse->position();
            m_actions.orbit(static_cast<float>(delta.x()) * 0.4F, static_cast<float>(delta.y()) * 0.4F);
            return true;
        }
        case QEvent::MouseButtonRelease:
            if (static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton && camera->dragging) {
                camera->dragging = false;
                return true;
            }
            return false;
        case QEvent::MouseButtonDblClick:
            if (static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
                m_actions.reset();
                return true;
            }
            return false;
        case QEvent::Wheel: {
            const float steps = static_cast<float>(static_cast<QWheelEvent*>(event)->angleDelta().y()) / 120.0F;
            m_actions.zoom(std::pow(0.9F, steps));
            return true;
        }
        default:
            return false;
        }
    }

private:
    CubeWidget* m_cube;
    Actions m_actions;
};

} // namespace projection_camera
