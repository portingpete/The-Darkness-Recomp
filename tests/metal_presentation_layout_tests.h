#pragma once
#include "renderer/metal/engine_preview_metal.h"
#include "renderer/metal/presentation_layout.h"
#include "runtime/native/menu_pointer.h"
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <cmath>
#include <cstdio>
#include <stdexcept>

// A view with a deterministic backing conversion exercises mixed-display
// transitions without requiring a particular physical monitor in the suite.
@interface DarkPresentationFixtureView : NSView
@property(nonatomic) double fixtureScale;
@property(nonatomic) BOOL fixtureFlipped;
@end
@implementation DarkPresentationFixtureView
- (NSSize)convertSizeToBacking:(NSSize)size {
    const double scale = self.fixtureScale > 0 ? self.fixtureScale : 1;
    return NSMakeSize(size.width * scale, size.height * scale);
}
- (BOOL)isFlipped { return self.fixtureFlipped; }
@end

namespace DarkRecomp::MetalPresentationRegression {
inline void require(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}
inline bool near(double a, double b) { return std::abs(a - b) < 1e-6; }
inline void containerInvariant(NSView *view, CALayer *container) {
    const bool correct = container && ![container isKindOfClass:CAMetalLayer.class] &&
                         container.sublayers.count == 1 && container.masksToBounds && container.opaque;
    if (!correct)
        std::fprintf(stderr,
                     "[MetalPresentationContainer] class=%s opaque=%u masksToBounds=%u children=%lu "
                     "delegate=%s wantsLayer=%u\n",
                     container ? NSStringFromClass(container.class).UTF8String : "nil",
                     unsigned(container.opaque), unsigned(container.masksToBounds),
                     static_cast<unsigned long>(container.sublayers.count),
                     container.delegate ? NSStringFromClass([container.delegate class]).UTF8String : "nil",
                     unsigned(view.wantsLayer));
    require(correct, "Metal must be a fitted child inside its own opaque clipped container");
    require(CGColorEqualToColor(container.backgroundColor, CGColorGetConstantColor(kCGColorBlack)),
            "Uncovered presentation bars must be black");
}
inline void run() {
    DarkPresentationFixtureView *view =
        [[DarkPresentationFixtureView alloc] initWithFrame:NSMakeRect(0, 0, 320, 180)];
    view.fixtureScale = 1;
    {
        EnginePreviewMetal renderer((__bridge void *)view, 64, 36, 1);
        CALayer *container = view.layer;
        containerInvariant(view, container);
        CAMetalLayer *metal = (CAMetalLayer *)container.sublayers.firstObject;
        require([metal isKindOfClass:CAMetalLayer.class], "Presentation child must be the actual Metal layer");
        for (double scale : {1.0, 1.5, 2.0})
            for (bool flipped : {false, true})
                for (NSSize size : {NSMakeSize(800, 800), NSMakeSize(1600, 600), NSMakeSize(640, 960),
                                   NSMakeSize(1001.25, 777.75)}) {
                    view.fixtureScale = scale;
                    view.fixtureFlipped = flipped;
                    [view setFrameSize:size];
                    [view setBoundsOrigin:NSMakePoint(-11.5, 7.25)];
                    renderer.layoutPresentation();
                    [view layoutSubtreeIfNeeded];
                    containerInvariant(view, container);
                    const auto b = view.bounds;
                    const auto expected = Metal::presentationLayout(
                        64, 36, {b.origin.x, b.origin.y, b.size.width, b.size.height},
                        b.size.width * scale, b.size.height * scale, flipped);
                    require(!metal.hidden && near(metal.frame.origin.x, expected.frame.x) &&
                                near(metal.frame.origin.y, expected.frame.y) &&
                                near(metal.frame.size.width, expected.frame.width) &&
                                near(metal.frame.size.height, expected.frame.height),
                            "Actual Metal child frame must follow aspect fit on resize/backing transitions");
                    require(CGSizeEqualToSize(metal.drawableSize, CGSizeMake(64, 36)) &&
                                renderer.renderWidth() == 64 && renderer.renderHeight() == 36 &&
                                renderer.renderScale() == 1,
                            "Presentation fitting must not alter native targets, scale or drawable resolution");
                    require(near(metal.contentsScale, scale) && container.geometryFlipped == flipped &&
                                !metal.animationKeys.count,
                            "Backing changes must update content scale without implicit layer animation");
                }
        [view setFrameSize:NSZeroSize];
        renderer.layoutPresentation();
        containerInvariant(view, container);
        require(metal.hidden && CGSizeEqualToSize(metal.drawableSize, CGSizeMake(64, 36)),
                "Zero-size host view hides presentation without changing the Metal workload");
        [view setFrameSize:NSMakeSize(900, 900)];
        renderer.layoutPresentation();
        containerInvariant(view, container);
        require(!metal.hidden && near(metal.frame.size.width, 900) && near(metal.frame.size.height, 506.25),
                "Restoring a hidden view must restore the fixed native aspect");
        require(renderer.resizeRenderTarget(80, 60, 1), "Explicit render-size change must remain supported");
        require(CGSizeEqualToSize(metal.drawableSize, CGSizeMake(80, 60)) &&
                    near(metal.frame.size.width, 900) && near(metal.frame.size.height, 675),
                "Only explicit render-size changes may change drawable pixels and native aspect");
    }
    require(!view.layer.sublayers.count, "Renderer destruction must detach its own Metal child");
    // The real ultrawide image must fill matching host bounds. A wider host
    // must not merely surround a fixed16:9 drawable with pillarbox bars.
    for (double backing : {1.0, 2.0}) {
        DarkPresentationFixtureView *wide = [[DarkPresentationFixtureView alloc]
            initWithFrame:NSMakeRect(0, 0, 3440 / backing, 1440 / backing)];
        wide.fixtureScale = backing;
        EnginePreviewMetal renderer((__bridge void *)wide, 3440, 1440, 2);
        renderer.layoutPresentation();
        [wide layoutSubtreeIfNeeded];
        auto container = wide.layer;
        containerInvariant(wide, container);
        auto metal = (CAMetalLayer *)container.sublayers.firstObject;
        require(!metal.hidden && near(metal.frame.origin.x, 0) && near(metal.frame.origin.y, 0) &&
                    near(metal.frame.size.width, 3440 / backing) &&
                    near(metal.frame.size.height, 1440 / backing) && near(metal.contentsScale, backing) &&
                    CGSizeEqualToSize(metal.drawableSize, CGSizeMake(3440, 1440)) &&
                    renderer.renderWidth() == 3440 && renderer.renderHeight() == 1440,
                "Actual3440x1440 drawable must fill matching ultrawide points/backing without bars or stretch");
        const Native::MenuPointerDisplay display{3440, 1440, 3440, 1440};
        const auto center = Native::mapMenuPointer(display, 1720, 720, 640, 480);
        require(center && center->x == 320 && center->y == 240,
                "Filled ultrawide layer must preserve the existing menu-pointer center mapping");
        [wide setFrameSize:NSMakeSize(2560 / backing, 1440 / backing)];
        renderer.layoutPresentation();
        [wide layoutSubtreeIfNeeded];
        containerInvariant(wide, container);
        require(CGSizeEqualToSize(metal.drawableSize, CGSizeMake(3440, 1440)) &&
                    near(metal.frame.size.width / metal.frame.size.height, 3440.0 / 1440.0) &&
                    metal.frame.origin.y > 0 && !metal.hidden,
                "Presentation-only resize must preserve ultrawide render pixels/aspect and fit narrower bounds");
        const Native::MenuPointerDisplay narrowed{3440, 1440, 2560, 1440};
        require(!Native::mapMenuPointer(narrowed, 1280, 0, 640, 480),
                "Letterbox area from a narrower presentation must remain outside menu hits");
    }
}
} // namespace DarkRecomp::MetalPresentationRegression
inline void runMetalPresentationLayoutTests() { DarkRecomp::MetalPresentationRegression::run(); }
