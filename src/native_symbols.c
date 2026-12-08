#include "native_symbols.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NS_PI 3.14159265358979323846
#define NS_TAU (2.0 * NS_PI)
#define NS_LIMIT 1e9
#define NS_SHAPES 16

typedef enum { NS_LINE, NS_CIRCLE, NS_ARC } ns_shape_kind_t;
typedef struct {
    ns_shape_kind_t kind;
    double x0, y0, x1, y1, radius, half_width, start, sweep;
    bool filled;
} ns_shape_t;
typedef struct { int left, top, right, bottom; } ns_bounds_t;

static bool ns_number(double value) {
    return isfinite(value) && fabs(value) <= NS_LIMIT;
}

static double ns_clamp01(double value) {
    return fmax(0.0, fmin(1.0, value));
}

/* Clip before converting geometry to integers. Intersect all active entries
 * rather than assuming callers supplied a well-formed, nested clip stack. */
static bool ns_bounds(const pixel_fx_surface_t *s, double left, double top,
                      double right, double bottom, ns_bounds_t *out) {
    if (!s || !s->rgb || s->width <= 0 || s->height <= 0 ||
        s->clip_depth < 0 || s->clip_depth > PIXEL_FX_CLIP_DEPTH ||
        (size_t)s->width > SIZE_MAX / 3 / (size_t)s->height ||
        !isfinite(left) || !isfinite(top) ||
        !isfinite(right) || !isfinite(bottom)) return false;
    left = fmax(0.0, floor(left)); top = fmax(0.0, floor(top));
    right = fmin(s->width, ceil(right)); bottom = fmin(s->height, ceil(bottom));
    for (int i = 0; i < s->clip_depth; i++) {
        if (s->clips[i].w <= 0 || s->clips[i].h <= 0) return false;
        left = fmax(left, s->clips[i].x); top = fmax(top, s->clips[i].y);
        right = fmin(right, (double)s->clips[i].x + s->clips[i].w);
        bottom = fmin(bottom, (double)s->clips[i].y + s->clips[i].h);
    }
    if (left >= right || top >= bottom) return false;
    *out = (ns_bounds_t){(int)left, (int)top, (int)right, (int)bottom};
    return true;
}

static double ns_wrap(double value) {
    double wrapped = fmod(value, NS_TAU);
    return wrapped < 0.0 ? wrapped + NS_TAU : wrapped;
}

static double ns_distance(const ns_shape_t *shape, double x, double y) {
    double dx = x - shape->x0, dy = y - shape->y0;
    if (shape->kind == NS_LINE) {
        double vx = shape->x1 - shape->x0, vy = shape->y1 - shape->y0;
        double length = hypot(vx, vy);
        if (length > 0.0) {
            vx /= length; vy /= length;
            double along = fmax(0.0, fmin(length, dx * vx + dy * vy));
            dx -= along * vx; dy -= along * vy;
        }
        return hypot(dx, dy) - shape->half_width;
    }
    double radial = hypot(dx, dy);
    if (shape->kind == NS_CIRCLE)
        return shape->filled ? radial - shape->radius
            : fabs(radial - shape->radius) - shape->half_width;
    if (fabs(shape->sweep) >= NS_TAU)
        return fabs(radial - shape->radius) - shape->half_width;
    double relative = shape->sweep >= 0.0
        ? ns_wrap(atan2(dy, dx) - shape->start)
        : ns_wrap(shape->start - atan2(dy, dx));
    if (relative <= fabs(shape->sweep))
        return fabs(radial - shape->radius) - shape->half_width;
    double end = shape->start + shape->sweep;
    double a = hypot(dx - cos(shape->start) * shape->radius,
                     dy - sin(shape->start) * shape->radius);
    double b = hypot(dx - cos(end) * shape->radius,
                     dy - sin(end) * shape->radius);
    return fmin(a, b) - shape->half_width;
}

static void ns_render(pixel_fx_surface_t *surface, const ns_shape_t *shapes,
                       int count, pixel_fx_rgb_t color, double alpha) {
    if (count <= 0 || count > NS_SHAPES || !isfinite(alpha) || alpha <= 0.0) return;
    alpha = ns_clamp01(alpha);
    double left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    for (int i = 0; i < count; i++) {
        const ns_shape_t *shape = &shapes[i];
        double pad = shape->half_width + 1.0;
        double x1 = shape->x0, y1 = shape->y0;
        if (shape->kind == NS_LINE) { x1 = shape->x1; y1 = shape->y1; }
        else pad += shape->radius;
        left = fmin(left, fmin(shape->x0, x1) - pad);
        top = fmin(top, fmin(shape->y0, y1) - pad);
        right = fmax(right, fmax(shape->x0, x1) + pad);
        bottom = fmax(bottom, fmax(shape->y0, y1) + pad);
    }
    ns_bounds_t bounds;
    if (!ns_bounds(surface, left, top, right, bottom, &bounds)) return;
    for (int y = bounds.top; y < bounds.bottom; y++) {
        uint8_t *p = surface->rgb + ((size_t)y * (size_t)surface->width +
                                    (size_t)bounds.left) * 3;
        for (int x = bounds.left; x < bounds.right; x++, p += 3) {
            double distance = INFINITY;
            for (int i = 0; i < count; i++)
                distance = fmin(distance, ns_distance(&shapes[i], x + 0.5, y + 0.5));
            double coverage = alpha * ns_clamp01(0.5 - distance);
            if (coverage <= 0.0) continue;
            p[0] = (uint8_t)lround(p[0] + (color.r - p[0]) * coverage);
            p[1] = (uint8_t)lround(p[1] + (color.g - p[1]) * coverage);
            p[2] = (uint8_t)lround(p[2] + (color.b - p[2]) * coverage);
        }
    }
}

void native_symbols_line(pixel_fx_surface_t *surface, double x0, double y0,
                         double x1, double y1, double width,
                         pixel_fx_rgb_t color, double alpha) {
    if (!ns_number(x0) || !ns_number(y0) || !ns_number(x1) ||
        !ns_number(y1) || !ns_number(width) || width <= 0.0) return;
    ns_shape_t shape = {.kind = NS_LINE, .x0 = x0, .y0 = y0,
        .x1 = x1, .y1 = y1, .half_width = width * 0.5};
    ns_render(surface, &shape, 1, color, alpha);
}

void native_symbols_circle(pixel_fx_surface_t *surface, double cx, double cy,
                           double radius, double width,
                           pixel_fx_rgb_t color, double alpha) {
    if (!ns_number(cx) || !ns_number(cy) || !ns_number(radius) || radius < 0.0 ||
        !ns_number(width)) return;
    ns_shape_t shape = {.kind = NS_CIRCLE, .x0 = cx, .y0 = cy,
        .radius = radius, .half_width = fmax(0.0, width * 0.5), .filled = width <= 0.0};
    ns_render(surface, &shape, 1, color, alpha);
}

void native_symbols_arc(pixel_fx_surface_t *surface, double cx, double cy,
                        double radius, double start, double end, double width,
                        pixel_fx_rgb_t color, double alpha) {
    if (!ns_number(cx) || !ns_number(cy) || !ns_number(radius) || radius < 0.0 ||
        !ns_number(start) || !ns_number(end) || !ns_number(width) || width <= 0.0) return;
    ns_shape_t shape = {.kind = NS_ARC, .x0 = cx, .y0 = cy,
        .radius = radius, .half_width = width * 0.5,
        .start = ns_wrap(start), .sweep = end - start};
    ns_render(surface, &shape, 1, color, alpha);
}

/* Local geometry stays in a unit square until this final raster transform. */
void native_symbol_draw(pixel_fx_surface_t *surface, native_symbol_t kind,
                        double cx, double cy, double size, double stroke,
                        pixel_fx_rgb_t color, double alpha) {
    if (kind < 0 || kind >= NATIVE_SYMBOL_COUNT || !ns_number(cx) || !ns_number(cy) ||
        !ns_number(size) || size <= 0.0 || !ns_number(stroke)) return;
    if (stroke <= 0.0) stroke = fmax(1.0, size * 0.085);
    stroke = fmin(stroke, size * 0.25);
    ns_shape_t shapes[NS_SHAPES];
    int count = 0;
#define LINE(ax, ay, bx, by) do { shapes[count++] = (ns_shape_t){.kind=NS_LINE, \
    .x0=cx+(ax)*size, .y0=cy+(ay)*size, .x1=cx+(bx)*size, .y1=cy+(by)*size, \
    .half_width=stroke*0.5}; } while (0)
#define DISC(x, y, r) do { shapes[count++] = (ns_shape_t){.kind=NS_CIRCLE, \
    .x0=cx+(x)*size, .y0=cy+(y)*size, .radius=(r)*size, .filled=true}; } while (0)
#define ARC(x, y, r, a, b) do { shapes[count++] = (ns_shape_t){.kind=NS_ARC, \
    .x0=cx+(x)*size, .y0=cy+(y)*size, .radius=(r)*size, .half_width=stroke*0.5, \
    .start=ns_wrap(a), .sweep=(b)-(a)}; } while (0)
    switch (kind) {
    case NATIVE_SYMBOL_POWER:
        ARC(0, 0.035, 0.32, -NS_PI/4, NS_PI*1.25);
        LINE(0, -0.39, 0, -0.04);
        break;
    case NATIVE_SYMBOL_SPARK:
        LINE(0, -0.39, 0.11, -0.11); LINE(0.11, -0.11, 0.36, 0);
        LINE(0.36, 0, 0.11, 0.11); LINE(0.11, 0.11, 0, 0.39);
        LINE(0, 0.39, -0.11, 0.11); LINE(-0.11, 0.11, -0.36, 0);
        LINE(-0.36, 0, -0.11, -0.11); LINE(-0.11, -0.11, 0, -0.39);
        break;
    case NATIVE_SYMBOL_THINK:
        ARC(0, -0.055, 0.30, NS_PI*0.75, NS_PI*2.25);
        LINE(-0.21, 0.157, -0.26, 0.34);
        DISC(-0.14, -0.035, 0.045); DISC(0, -0.035, 0.045); DISC(0.14, -0.035, 0.045);
        break;
    case NATIVE_SYMBOL_TOOL:
        LINE(-0.31, 0.32, 0.12, -0.11);
        ARC(0.17, -0.17, 0.17, NS_PI*0.06, NS_PI*1.44);
        LINE(0.18, -0.337, 0.13, -0.18); LINE(0.13, -0.18, 0.337, -0.138);
        break;
    case NATIVE_SYMBOL_CHECK:
        LINE(-0.34, 0.005, -0.105, 0.24); LINE(-0.105, 0.24, 0.35, -0.24);
        break;
    case NATIVE_SYMBOL_ERROR:
        ARC(0, 0, 0.36, 0, NS_TAU);
        LINE(0, -0.18, 0, 0.055); DISC(0, 0.20, 0.045);
        break;
    case NATIVE_SYMBOL_ARROW:
        LINE(-0.34, 0, 0.32, 0);
        LINE(0.08, -0.24, 0.32, 0); LINE(0.32, 0, 0.08, 0.24);
        break;
    case NATIVE_SYMBOL_MIC:
        ARC(0, -0.23, 0.12, NS_PI, NS_TAU);
        ARC(0, -0.04, 0.12, 0, NS_PI);
        LINE(-0.12, -0.23, -0.12, -0.04); LINE(0.12, -0.23, 0.12, -0.04);
        ARC(0, -0.025, 0.25, 0, NS_PI);
        LINE(0, 0.225, 0, 0.35); LINE(-0.13, 0.35, 0.13, 0.35);
        break;
    case NATIVE_SYMBOL_PAUSE:
        LINE(-0.13, -0.29, -0.13, 0.29); LINE(0.13, -0.29, 0.13, 0.29);
        break;
    case NATIVE_SYMBOL_ORBIT:
        ARC(0, 0, 0.31, NS_PI*0.10, NS_PI*1.71);
        DISC(0.31*cos(-0.28), 0.31*sin(-0.28), 0.075);
        DISC(0, 0, 0.055);
        break;
    default: return;
    }
#undef LINE
#undef DISC
#undef ARC
    ns_render(surface, shapes, count, color, alpha);
}

native_symbol_t native_symbol_from_name(const char *name) {
    if (!name || !*name) return NATIVE_SYMBOL_INVALID;
    static const struct { const char *name; native_symbol_t symbol; } names[] = {
        {"power", NATIVE_SYMBOL_POWER}, {"reactor", NATIVE_SYMBOL_POWER},
        {"spark", NATIVE_SYMBOL_SPARK}, {"forge", NATIVE_SYMBOL_SPARK},
        {"think", NATIVE_SYMBOL_THINK}, {"thinking", NATIVE_SYMBOL_THINK},
        {"reasoning", NATIVE_SYMBOL_THINK}, {"tool", NATIVE_SYMBOL_TOOL},
        {"executing", NATIVE_SYMBOL_TOOL}, {"check", NATIVE_SYMBOL_CHECK},
        {"done", NATIVE_SYMBOL_CHECK}, {"success", NATIVE_SYMBOL_CHECK},
        {"resolve", NATIVE_SYMBOL_CHECK}, {"error", NATIVE_SYMBOL_ERROR},
        {"failed", NATIVE_SYMBOL_ERROR}, {"blocked", NATIVE_SYMBOL_ERROR},
        {"arrow", NATIVE_SYMBOL_ARROW}, {"send", NATIVE_SYMBOL_ARROW},
        {"responding", NATIVE_SYMBOL_ARROW}, {"mic", NATIVE_SYMBOL_MIC},
        {"voice", NATIVE_SYMBOL_MIC}, {"microphone", NATIVE_SYMBOL_MIC},
        {"signal", NATIVE_SYMBOL_MIC}, {"pause", NATIVE_SYMBOL_PAUSE},
        {"waiting", NATIVE_SYMBOL_PAUSE}, {"orbit", NATIVE_SYMBOL_ORBIT},
        {"idle", NATIVE_SYMBOL_ORBIT}, {"running", NATIVE_SYMBOL_ORBIT}
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(name, names[i].name)) return names[i].symbol;
    return NATIVE_SYMBOL_INVALID;
}
