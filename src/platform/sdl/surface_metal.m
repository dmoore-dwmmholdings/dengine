/* surface_metal.m: the Objective-C part of the Metal surface (macOS, iOS and iPadOS; DENG-250, DENG-886). Compiled with
 * -fobjc-arc. Kept to what C cannot do: setting a property of the CAMetalLayer that SDL's Metal
 * view owns. Everything else is in surface_sdl.c. */
#include "platform/sdl/sdl_internal.h"

#import <QuartzCore/CAMetalLayer.h>

void de__platform_sdl_metal_layer_set_scale(void *layer, float scale) {
    /* __bridge: the view owns the layer; no retain or release here. */
    CAMetalLayer *ml = (__bridge CAMetalLayer *)layer;
    if (![ml isKindOfClass:[CAMetalLayer class]])
        return;
    ml.contentsScale = (CGFloat)scale;
#if TARGET_OS_IOS
    /* DENG-888: during a rotation or an iPad window resize UIKit animates the layer's bounds
     * before the swapchain has a drawable of the new size. The default gravity (resize) would
     * stretch the old frame to the new shape; centred, it is shown at its own size until the
     * first frame at the new size. */
    ml.contentsGravity = kCAGravityCenter;
#endif
}
