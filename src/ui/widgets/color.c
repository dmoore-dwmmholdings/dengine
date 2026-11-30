/* Pure colour conversions for the colour picker (DENG-931, PFL-R86.AC3).
 * Work is done in double so that every 8-bit colour survives RGB -> HSV (f32) -> RGB exactly:
 * the f32 rounding of h, s and v moves a channel by far less than half a step. */
#include <dengine/de_ui.h>
#include <math.h>
static double unit(f32 x) {
    double d = (double)x;
    return d > 0 ? (d < 1 ? d : 1) : 0; /* NaN compares false: 0 */
}
static u32 channel(double x) {
    double r = floor(x + .5);
    return r <= 0 ? 0u : r >= 255 ? 255u : (u32)r;
}
de_ui_hsv de_ui_rgba_to_hsv(u32 rgba) {
    i32 r = (i32)(rgba >> 24 & 0xFF), g = (i32)(rgba >> 16 & 0xFF), b = (i32)(rgba >> 8 & 0xFF);
    i32 max = r > g ? (r > b ? r : b) : (g > b ? g : b);
    i32 min = r < g ? (r < b ? r : b) : (g < b ? g : b);
    i32 d = max - min;
    double h = 0;
    if (d) {
        if (max == r)
            h = 60.0 * (double)(g - b) / d;
        else if (max == g)
            h = 60.0 * ((double)(b - r) / d + 2);
        else
            h = 60.0 * ((double)(r - g) / d + 4);
        if (h < 0)
            h += 360;
    }
    return (de_ui_hsv){(f32)h, max ? (f32)((double)d / max) : 0.f, (f32)(max / 255.0)};
}
u32 de_ui_hsv_to_rgba(de_ui_hsv hsv, u8 alpha) {
    double h = isfinite(hsv.h) ? fmod((double)hsv.h, 360.0) : 0;
    if (h < 0)
        h += 360;
    if (h >= 360) /* fmod of a tiny negative value can round up to 360 */
        h = 0;
    double top = unit(hsv.v) * 255, chroma = top * unit(hsv.s), low = top - chroma;
    double sector_f = h / 60;
    i32 sector = (i32)sector_f;
    if (sector > 5)
        sector = 5;
    double f = sector_f - sector, mid = low + chroma * (sector & 1 ? 1 - f : f);
    double r, g, b;
    switch (sector) {
    case 0: r = top, g = mid, b = low; break;
    case 1: r = mid, g = top, b = low; break;
    case 2: r = low, g = top, b = mid; break;
    case 3: r = low, g = mid, b = top; break;
    case 4: r = mid, g = low, b = top; break;
    default: r = top, g = low, b = mid; break;
    }
    return channel(r) << 24 | channel(g) << 16 | channel(b) << 8 | alpha;
}
u32 de_ui_color_to_hex(u32 rgba, bool alpha, char *out) {
    static const char digits[] = "0123456789ABCDEF";
    if (!out)
        return 0;
    u32 n = alpha ? 8u : 6u;
    out[0] = '#';
    for (u32 i = 0; i < n; ++i)
        out[1 + i] = digits[rgba >> (28 - 4 * i) & 0xF];
    out[1 + n] = '\0';
    return 1 + n;
}
static i32 hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
static bool space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
de_result de_ui_color_from_hex(de_str text, u32 *rgba) {
    if (!rgba)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_color_from_hex: NULL output");
    const char *p = text.ptr;
    size_t n = p ? text.len : 0;
    while (n && space(*p))
        ++p, --n;
    while (n && space(p[n - 1]))
        --n;
    if (n && *p == '#')
        ++p, --n;
    if (n != 3 && n != 4 && n != 6 && n != 8)
        return DE_FAIL(DE_ERR_PARSE, "colour hex needs 3, 4, 6 or 8 digits");
    u32 nibbles[8];
    for (size_t i = 0; i < n; ++i) {
        i32 v = hex_digit(p[i]);
        if (v < 0)
            return DE_FAIL(DE_ERR_PARSE, "colour hex has a non-hex character");
        nibbles[i] = (u32)v;
    }
    u32 value = 0;
    if (n <= 4) {
        for (size_t i = 0; i < n; ++i)
            value = value << 8 | nibbles[i] * 0x11u;
    } else {
        for (size_t i = 0; i < n; ++i)
            value = value << 4 | nibbles[i];
    }
    *rgba = n == 3 || n == 6 ? value << 8 | 0xFFu : value;
    return DE_OK;
}
static f32 decode(u32 c) {
    f32 x = (f32)c / 255.f;
    return x <= .04045f ? x / 12.92f : powf((x + .055f) / 1.055f, 2.4f);
}
de_vec4 de_ui_color_linear(u32 rgba) {
    return (de_vec4){decode(rgba >> 24 & 0xFF), decode(rgba >> 16 & 0xFF),
                     decode(rgba >> 8 & 0xFF), (f32)(rgba & 0xFF) / 255.f};
}
