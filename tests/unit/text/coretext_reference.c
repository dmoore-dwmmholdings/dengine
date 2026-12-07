#include "coretext_reference.h"
#if defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <string.h>

bool de_test_coretext_coverage(const char *path, float px, const uint32_t *codepoints,
                               const float *pen_x, const float *pen_y, uint32_t count,
                               uint8_t *out, uint32_t w, uint32_t h) {
    CGDataProviderRef provider = CGDataProviderCreateWithFilename(path);
    if (!provider)
        return false;
    CGFontRef cg = CGFontCreateWithDataProvider(provider);
    CGDataProviderRelease(provider);
    if (!cg)
        return false;
    CTFontRef font = CTFontCreateWithGraphicsFont(cg, px, NULL, NULL);
    CGFontRelease(cg);
    if (!font)
        return false;
    memset(out, 0, (size_t)w * h);
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w, gray, (CGBitmapInfo)kCGImageAlphaNone);
    CGColorSpaceRelease(gray);
    if (!ctx) {
        CFRelease(font);
        return false;
    }
    CGContextSetShouldAntialias(ctx, true);
    CGContextSetShouldSmoothFonts(ctx, false);
    CGContextSetAllowsFontSubpixelPositioning(ctx, true);
    CGContextSetShouldSubpixelPositionFonts(ctx, true);
    CGContextSetAllowsFontSubpixelQuantization(ctx, false);
    CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
    CGContextSetGrayFillColor(ctx, 1.0, 1.0);
    for (uint32_t i = 0; i < count; ++i) {
        UniChar units[2];
        CGGlyph glyphs[2] = {0, 0};
        CFIndex n = 1;
        if (codepoints[i] > 0xffff) {
            uint32_t v = codepoints[i] - 0x10000;
            units[0] = (UniChar)(0xd800 + (v >> 10));
            units[1] = (UniChar)(0xdc00 + (v & 0x3ff));
            n = 2;
        } else {
            units[0] = (UniChar)codepoints[i];
        }
        if (!CTFontGetGlyphsForCharacters(font, units, glyphs, n))
            continue;
        CGPoint position = CGPointMake(pen_x[i], (CGFloat)h - pen_y[i]);
        CTFontDrawGlyphs(font, glyphs, &position, 1, ctx);
    }
    CGContextRelease(ctx);
    CFRelease(font);
    return true;
}
#else
bool de_test_coretext_coverage(const char *path, float px, const uint32_t *codepoints,
                               const float *pen_x, const float *pen_y, uint32_t count,
                               uint8_t *out, uint32_t w, uint32_t h) {
    (void)path; (void)px; (void)codepoints; (void)pen_x; (void)pen_y; (void)count; (void)out;
    (void)w; (void)h;
    return false;
}
#endif
