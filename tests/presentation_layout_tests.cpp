#include "renderer/metal/presentation_layout.h"
#include "app/macos/display_options.h"
#include "runtime/native/menu_pointer.h"
#include <array>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace DarkRecomp;
using namespace DarkRecomp::Metal;
void require(bool value, const char *cause) { if (!value) throw std::runtime_error(cause); }
bool near(double a, double b, double tolerance = 1e-6) { return std::abs(a - b) <= tolerance; }
void check(uint32_t iw, uint32_t ih, PresentationBounds bounds, double scale, bool flipped = false) {
    const double bw = bounds.width * scale, bh = bounds.height * scale;
    const auto layout = presentationLayout(iw, ih, bounds, bw, bh, flipped);
    require(layout.visible && layout.backingWidth == uint32_t(bw) && layout.backingHeight == uint32_t(bh),
            "Visible layout must preserve the menu's full integer backing extent");
    const auto fit = presentationRect(iw, ih, uint32_t(bw), uint32_t(bh));
    const auto &f = layout.frame;
    const double top = flipped ? (f.y - bounds.y) * layout.scaleY
                              : (bounds.y + bounds.height - f.y - f.height) * layout.scaleY;
    require(near((f.x - bounds.x) * layout.scaleX, fit.x) && near(top, fit.y) &&
                near(f.width * layout.scaleX, fit.width) && near(f.height * layout.scaleY, fit.height),
            "Displayed layer must match menu fit, including top-down origin/fractional backing rounding");
    require(f.x >= bounds.x - 1e-3 && f.y >= bounds.y - 1e-3 &&
                f.x + f.width <= bounds.x + bounds.width + 1e-3 &&
                f.y + f.height <= bounds.y + bounds.height + 1e-3,
            "Aspect fit must remain inside content bounds without crop");
    require(near(f.width * layout.scaleX / (f.height * layout.scaleY), double(iw) / ih, 2e-6),
            "Displayed image must preserve native pixel aspect");
    const Native::MenuPointerDisplay display{iw, ih, layout.backingWidth, layout.backingHeight};
    const int32_t x = int32_t(std::floor(fit.x + fit.width * .3713));
    const int32_t y = int32_t(std::floor(fit.y + fit.height * .6137));
    const auto cursor = Native::mapMenuPointer(display, x, y, 640, 480);
    require(cursor && cursor->x == int32_t(std::floor((double(x) - fit.x) * 640 / fit.width)) &&
                cursor->y == int32_t(std::floor((double(y) - fit.y) * 480 / fit.height)),
            "The visible content point must hit its corresponding authored menu coordinate");
    if (fit.x >= 1)
        require(!Native::mapMenuPointer(display, int32_t(std::floor(fit.x)) - 1, y, 640, 480),
                "Pillarbox bar must not own a menu hit");
    if (fit.y >= 1)
        require(!Native::mapMenuPointer(display, x, int32_t(std::floor(fit.y)) - 1, 640, 480),
                "Letterbox bar must not own a menu hit");
}
} // namespace
int main() {
    try {
        const NativeDisplaySize requested{1280, 720};
        const auto fullscreen = MacOS::startupDisplaySize(requested, true, false, 3440, 1440);
        const auto ultrawide = renderSizeForDisplay(fullscreen, 1440);
        require(ultrawide.width == 3440 && ultrawide.height == 1440 &&
                    nativeResolutionScale(ultrawide) == 2,
                "Automatic fullscreen must render the owning ultrawide screen's aspect");
        const auto wideLayout = presentationLayout(ultrawide.width, ultrawide.height,
                                                   {0, 0, 3440, 1440}, 3440, 1440);
        require(wideLayout.visible && near(wideLayout.frame.x, 0) && near(wideLayout.frame.y, 0) &&
                    near(wideLayout.frame.width, 3440) && near(wideLayout.frame.height, 1440),
                "Automatic ultrawide fullscreen must fill the display without side bars or stretching");
        for (const bool isFullscreen : {false, true}) {
            const auto explicitSize = MacOS::startupDisplaySize({2560,1440}, isFullscreen, true, 3440,1440);
            const auto explicitRender = renderSizeForDisplay(explicitSize, 1440);
            require(explicitRender.width == 2560 && explicitRender.height == 1440,
                    "Explicit dimensions must retain their requested render aspect in fullscreen too");
        }
        const auto windowed = MacOS::startupDisplaySize(requested, false, false, 3440,1440);
        require(windowed.width == requested.width && windowed.height == requested.height,
                "Windowed startup must retain its requested aspect");
        const auto portrait = MacOS::startupDisplaySize(requested,true,false,1440,3440,1440);
        const auto portraitRender = renderSizeForDisplay(portrait,1440);
        require(portraitRender.width == 2560 && portraitRender.height == 1440,
                "An unsupported rotated screen must fall back without publishing an invalid guest width");
        const auto retinaScreen = MacOS::startupDisplaySize(requested, true, false, 6880,2880);
        const auto retinaRender = renderSizeForDisplay(retinaScreen,1440);
        require(retinaRender.width == ultrawide.width && retinaRender.height == ultrawide.height,
                "Backing scale must not change the fullscreen render aspect or requested height");
        for (const auto invalid : {PresentationSize{0,1440}, {-1,1440}, {3440,0},
                                  {std::numeric_limits<double>::quiet_NaN(),1440},
                                  {3440,std::numeric_limits<double>::infinity()}, {1e20,1440}}) {
            const auto fallback = MacOS::startupDisplaySize(requested,true,false,invalid.width,invalid.height);
            require(fallback.width == requested.width && fallback.height == requested.height,
                    "Missing or invalid screen dimensions must retain a valid requested size");
        }
        auto window = fitWindowContentSize({1280, 720}, {1512, 900}, {0, 28});
        require(near(window.width, 1280) && near(window.height, 720),
                "A fitting point-size request must not be enlarged or Retina-scaled");
        window = fitWindowContentSize({2560, 1440}, {1512, 900}, {0, 28});
        require(near(window.width, 1512) && near(window.height, 850.5),
                "Oversized content must fit the visible screen without changing its aspect");
        window = fitWindowContentSize({1280, 720}, {1200, 700}, {16, 40});
        require(window.width + 16 <= 1200 + 1e-6 && near(window.height + 40, 700) &&
                    near(window.width / window.height, 16.0 / 9.0),
                "Titlebar/border points must fit too, rather than clipping the window frame");
        require(!fitWindowContentSize({1280, 720}, {16, 40}, {16, 40}).width,
                "A screen without content space must fail closed");
        for (double scale : {1.0, 1.5, 2.0})
            for (bool flipped : {false, true})
                for (auto bounds : {PresentationBounds{0, 0, 1280, 720}, {0, 0, 800, 800},
                                    {0, 0, 1600, 600}, {0, 0, 640, 960},
                                    {-11.5, 7.25, 1001.25, 777.75}}) {
                    check(2560, 1440, bounds, scale, flipped);
                    check(1920, 1200, bounds, scale, flipped);
                    check(800, 1200, bounds, scale, flipped);
                }
        auto square = presentationLayout(2560, 1440, {0, 0, 800, 800}, 1600, 1600);
        require(near(square.frame.x, 0) && near(square.frame.y, 175) &&
                    near(square.frame.width, 800) && near(square.frame.height, 450),
                "Retina square must show centered 800x450 points rather than stretched 800x800");
        const auto nan = std::numeric_limits<double>::quiet_NaN();
        const auto inf = std::numeric_limits<double>::infinity();
        for (auto invalid : {
                 presentationLayout(0, 1440, {0, 0, 800, 800}, 1600, 1600),
                 presentationLayout(2560, 0, {0, 0, 800, 800}, 1600, 1600),
                 presentationLayout(2560, 1440, {0, 0, 0, 800}, 0, 1600),
                 presentationLayout(2560, 1440, {0, 0, 800, -1}, 1600, 1600),
                 presentationLayout(2560, 1440, {nan, 0, 800, 800}, 1600, 1600),
                 presentationLayout(2560, 1440, {0, 0, 800, 800}, inf, 1600),
                 presentationLayout(2560, 1440, {0, 0, 800, 800}, .5, 1600)})
            require(!invalid.visible && !invalid.frame.width && !invalid.frame.height,
                    "Hidden/invalid view bounds must not produce invalid layer geometry");
        std::puts("Presentation aspect, Retina/fractional bounds and authored menu hit alignment passed.");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
