/* ease.c: de_ease, the standard easing curves (DENG-1325). The first nine curves are the formulas
 * de_ui used before they moved here, unchanged, so de_ui tweens keep their exact values. */
#include <dengine/de_math.h>

#include <math.h>

#define EASE_PI 3.14159265358979323846f
#define BACK_C1 1.70158f
#define BACK_C2 (BACK_C1 * 1.525f)
#define BACK_C3 (BACK_C1 + 1.0f)

f32 de_ease(de_ease_curve curve, f32 t) {
    if (!(t > 0)) /* also NaN */
        return 0;
    if (t > 1)
        t = 1;
    switch (curve) {
    case DE_EASE_QUAD_IN:
        return t * t;
    case DE_EASE_QUAD_OUT:
        return 1 - (1 - t) * (1 - t);
    case DE_EASE_QUAD_IN_OUT:
        return t < .5f ? 2 * t * t : 1 - powf(-2 * t + 2, 2) * .5f;
    case DE_EASE_CUBIC_IN:
        return t * t * t;
    case DE_EASE_CUBIC_OUT:
        return 1 - powf(1 - t, 3);
    case DE_EASE_CUBIC_IN_OUT:
        return t < .5f ? 4 * t * t * t : 1 - powf(-2 * t + 2, 3) * .5f;
    case DE_EASE_QUINT_IN:
        return t * t * t * t * t;
    case DE_EASE_QUINT_OUT:
        return 1 - powf(1 - t, 5);
    case DE_EASE_QUINT_IN_OUT:
        return t < .5f ? 16 * t * t * t * t * t : 1 - powf(-2 * t + 2, 5) * .5f;
    case DE_EASE_BACK_IN:
        return BACK_C3 * t * t * t - BACK_C1 * t * t;
    case DE_EASE_BACK_OUT: {
        f32 x = t - 1;
        return 1 + 2.70158f * x * x * x + 1.70158f * x * x;
    }
    case DE_EASE_BACK_IN_OUT:
        return t < .5f ? (powf(2 * t, 2) * ((BACK_C2 + 1) * 2 * t - BACK_C2)) * .5f
                       : (powf(2 * t - 2, 2) * ((BACK_C2 + 1) * (t * 2 - 2) + BACK_C2) + 2) * .5f;
    case DE_EASE_ELASTIC_IN:
        return t >= 1 ? 1
                      : -powf(2, 10 * t - 10) * sinf((t * 10 - 10.75f) * (2 * EASE_PI / 3));
    case DE_EASE_ELASTIC_OUT:
        return t >= 1 ? 1
                      : powf(2, -10 * t) * sinf((t * 10 - .75f) * (2 * EASE_PI / 3)) + 1;
    case DE_EASE_ELASTIC_IN_OUT: {
        const f32 c5 = 2 * EASE_PI / 4.5f;
        if (t >= 1)
            return 1;
        return t < .5f ? -(powf(2, 20 * t - 10) * sinf((20 * t - 11.125f) * c5)) * .5f
                       : powf(2, -20 * t + 10) * sinf((20 * t - 11.125f) * c5) * .5f + 1;
    }
    case DE_EASE_SPRING:
        /* 1 - e^(-5t) cos(3.5 pi t): cos(3.5 pi) = 0, so it lands on 1 and overshoots on the way. */
        return t >= 1 ? 1 : 1 - expf(-5 * t) * cosf(3.5f * EASE_PI * t);
    case DE_EASE_SMOOTHSTEP:
        return t * t * (3 - 2 * t);
    case DE_EASE_LINEAR:
    default:
        return t;
    }
}

f32 de_ease_range(de_ease_curve curve, f32 a, f32 b, f32 x) {
    if (isnan(a) || isnan(b) || isnan(x))
        return 0;
    if (a == b)
        return x >= a ? 1.0f : 0.0f;
    return de_ease(curve, (x - a) / (b - a));
}
