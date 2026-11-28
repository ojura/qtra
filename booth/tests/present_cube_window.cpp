// Present one redirected X11 window on a private display, and read every image
// put on the display by this process, including consecutive identical images.
// The window can resize while the booth replaces its widgets.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/shape.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
Picture picture(Display* display, Window window)
{
    XWindowAttributes attributes{};
    XGetWindowAttributes(display, window, &attributes);
    return XRenderCreatePicture(display, window, XRenderFindVisualFormat(display, attributes.visual), 0, nullptr);
}

// The six faces of the ordinary cube are the six saturated RGB colours other
// than black and white. Look for solid faces near the middle of the window;
// an isolated red pixel in a button or a subtitle is not a face.
unsigned measure(XImage* image, int& facePixels, int& longestRun, const unsigned (&marker)[2], int (&counts)[2])
{
    unsigned hash = 2166136261u;
    for (int y = image->height / 5; y < image->height * 4 / 5; ++y) {
        unsigned previous = 0;
        int run = 0;
        for (int x = image->width / 5; x < image->width * 4 / 5; ++x) {
            const unsigned rgb = XGetPixel(image, x, y) & 0xffffff;
            if (x % 8 == 0 && y % 8 == 0) hash = (hash ^ rgb) * 16777619u;
            for (int i = 0; i < 2; ++i) counts[i] += (rgb == marker[i]);
            const unsigned red = rgb >> 16, green = (rgb >> 8) & 255, blue = rgb & 255;
            if (rgb != 0 && rgb != 0xffffff && (red == 0 || red == 255) &&
                (green == 0 || green == 255) && (blue == 0 || blue == 255)) {
                ++facePixels;
                run = (rgb == previous) ? run + 1 : 1;
                longestRun = std::max(longestRun, run);
            } else {
                run = 0;
            }
            previous = rgb;
        }
    }
    return hash;
}
}

int main(int argc, char** argv)
{
    if (argc != 4) return 2;
    const unsigned marker[]{static_cast<unsigned>(std::strtoul(argv[2], nullptr, 16)),
                            static_cast<unsigned>(std::strtoul(argv[3], nullptr, 16))};
    Display* display = XOpenDisplay(nullptr);
    if (!display) return 3;
    const Window root = DefaultRootWindow(display), window = std::strtoul(argv[1], nullptr, 0);
    XCompositeRedirectWindow(display, window, CompositeRedirectManual);
    const Window output = XCompositeGetOverlayWindow(display, root);
    const XserverRegion empty = XFixesCreateRegion(display, nullptr, 0);
    XFixesSetWindowShapeRegion(display, output, ShapeInput, 0, 0, empty);
    XFixesDestroyRegion(display, empty);
    const Picture source = picture(display, window), destination = picture(display, output);
    using Clock = std::chrono::steady_clock;
    auto next = Clock::now();
    for (;;) {
        XWindowAttributes geometry{};
        XGetWindowAttributes(display, window, &geometry);
        XRenderComposite(display, PictOpSrc, source, None, destination, 0, 0, 0, 0, 0, 0, geometry.width, geometry.height);
        XImage* image = XGetImage(display, output, 0, 0, geometry.width, geometry.height, AllPlanes, ZPixmap);
        if (!image) return 4;
        const auto time = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        int pixels = 0, run = 0;
        int counts[2]{};
        const unsigned hash = measure(image, pixels, run, marker, counts);
        XDestroyImage(image);
        std::printf("%lld %d %d %d %d %u\n", static_cast<long long>(time), pixels, run, counts[0], counts[1], hash);
        std::fflush(stdout);
        next = std::max(next + std::chrono::milliseconds(16), Clock::now());
        std::this_thread::sleep_until(next);
    }
}
