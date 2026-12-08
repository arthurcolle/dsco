#include "native_power.h"
#include "native_symbols.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define POWER_PI 3.14159265358979323846

static bool valid_time(double now) { return isfinite(now) && now >= 0.0; }
static bool valid_mode(native_power_mode_t mode) {
    return mode >= NATIVE_POWER_OFF && mode <= NATIVE_POWER_FULL;
}
static double clamp01(double x) { return fmax(0.0, fmin(1.0, x)); }
static double amplitude(native_power_mode_t mode) {
    return mode == NATIVE_POWER_FULL ? 1.0 :
           mode == NATIVE_POWER_EXPRESSIVE ? 0.72 :
           mode == NATIVE_POWER_SUBTLE ? 0.38 : 0.0;
}
static double lifetime(native_power_event_t kind) {
    switch (kind) {
        case NATIVE_POWER_TYPE: return 0.48;
        case NATIVE_POWER_SUBMIT: return 0.72;
        case NATIVE_POWER_TOOL_START: return 0.60;
        case NATIVE_POWER_COMPLETE: return 0.92;
        case NATIVE_POWER_FAILURE: return 1.04;
        default: return 0.0;
    }
}
static uint32_t scramble(uint32_t x) {
    x ^= x >> 16; x *= UINT32_C(0x7feb352d);
    x ^= x >> 15; x *= UINT32_C(0x846ca68b);
    return x ^ (x >> 16);
}
static double random01(uint32_t seed) {
    return (double)(scramble(seed) & UINT32_C(0x00ffffff)) / 16777215.0;
}

bool native_power_mode_parse(const char *name, native_power_mode_t *out) {
    if (!name || !out) return false;
    static const char *const names[] = {"off", "subtle", "expressive", "full"};
    for (int i = NATIVE_POWER_OFF; i <= NATIVE_POWER_FULL; ++i) {
        if (!strcmp(name, names[i])) { *out = (native_power_mode_t)i; return true; }
    }
    return false;
}

const char *native_power_mode_name(native_power_mode_t mode) {
    switch (mode) {
        case NATIVE_POWER_SUBTLE: return "subtle";
        case NATIVE_POWER_EXPRESSIVE: return "expressive";
        case NATIVE_POWER_FULL: return "full";
        default: return "off";
    }
}

void native_power_init(native_power_t *power, native_power_mode_t mode,
                       bool reduced_motion) {
    if (!power) return;
    memset(power, 0, sizeof(*power));
    power->mode = valid_mode(mode) ? mode : NATIVE_POWER_OFF;
    power->reduced_motion = reduced_motion;
    power->last_type_time = -1.0;
    power->last_time = -1.0;
}

void native_power_set_mode(native_power_t *power, native_power_mode_t mode,
                           bool reduced_motion) {
    if (!power) return;
    if (!valid_mode(mode)) mode = NATIVE_POWER_OFF;
    if (power->mode == mode && power->reduced_motion == reduced_motion) return;
    native_power_init(power, mode, reduced_motion);
}

bool native_power_emit(native_power_t *power, native_power_event_t event,
                       double now, uint32_t seed, double u) {
    if (!power || !valid_mode(power->mode) || power->mode == NATIVE_POWER_OFF ||
        power->reduced_motion || !valid_time(now) || !isfinite(u) ||
        lifetime(event) <= 0.0) return false;
    if (power->last_time > now) {
        memset(power->events, 0, sizeof(power->events));
        power->last_type_time = -1.0;
    }
    power->last_time = now;
    int available = -1, oldest = -1, latest_type = -1;
    for (int i = 0; i < NATIVE_POWER_MAX_EVENTS; ++i) {
        native_power_impulse_t *e = &power->events[i];
        if (e->used && (now < e->start || now - e->start >= lifetime(e->kind)))
            e->used = false;
        if (!e->used) { if (available < 0) available = i; continue; }
        if (oldest < 0 || e->start < power->events[oldest].start) oldest = i;
        if (e->kind == NATIVE_POWER_TYPE &&
            (latest_type < 0 || e->start > power->events[latest_type].start))
            latest_type = i;
    }
    /* Keep the existing start time: typing cannot extend a particle forever. */
    if (event == NATIVE_POWER_TYPE && power->last_type_time >= 0.0 &&
        now - power->last_type_time < NATIVE_POWER_TYPE_INTERVAL) {
        if (latest_type >= 0) {
            native_power_impulse_t *e = &power->events[latest_type];
            e->strength = fmin(1.4, e->strength + 0.07);
            e->u = clamp01(u);
        }
        ++power->coalesced;
        return false;
    }
    int slot = available >= 0 ? available : oldest;
    if (slot < 0) return false;
    power->events[slot] = (native_power_impulse_t){
        .kind = event, .start = now, .u = clamp01(u), .strength = 1.0,
        .seed = seed, .used = true
    };
    if (event == NATIVE_POWER_TYPE) power->last_type_time = now;
    ++power->emitted;
    return true;
}

bool native_power_active(const native_power_t *power, double now) {
    if (!power || !valid_time(now) || !valid_mode(power->mode) ||
        power->mode == NATIVE_POWER_OFF || power->reduced_motion) return false;
    for (int i = 0; i < NATIVE_POWER_MAX_EVENTS; ++i) {
        const native_power_impulse_t *e = &power->events[i];
        if (e->used && now >= e->start && now - e->start < lifetime(e->kind))
            return true;
    }
    return false;
}

/* Clip conversion only sees surface-bounded finite coordinates. This also
 * prevents double-to-int overflow when a stale layout supplies bad geometry. */
static bool begin_clip(pixel_fx_surface_t *surface, native_power_rect_t rect,
                       double scale) {
    if (!surface || !surface->rgb || surface->width <= 0 || surface->height <= 0 ||
        surface->clip_depth < 0 || surface->clip_depth >= PIXEL_FX_CLIP_DEPTH ||
        !isfinite(scale) || scale <= 0.0 || scale > 16.0 ||
        !isfinite(rect.x) || !isfinite(rect.y) || !isfinite(rect.w) ||
        !isfinite(rect.h) || rect.w <= 0.0 || rect.h <= 0.0 ||
        !isfinite(rect.x + rect.w) || !isfinite(rect.y + rect.h)) return false;
    double left = fmax(0.0, rect.x), top = fmax(0.0, rect.y);
    double right = fmin((double)surface->width, rect.x + rect.w);
    double bottom = fmin((double)surface->height, rect.y + rect.h);
    if (right <= left || bottom <= top) return false;
    int x = (int)floor(left), y = (int)floor(top);
    return pixel_fx_clip_push(surface, x, y, (int)ceil(right) - x,
                              (int)ceil(bottom) - y);
}

static void draw_forge(pixel_fx_surface_t *surface, native_power_rect_t rect,
                       double scale, const native_power_impulse_t *e,
                       double t, double gain, int particles) {
    pixel_fx_rgb_t cyan = {105, 226, 255}, hot = {255, 217, 145};
    double bottom = rect.y + rect.h - 1.5 * scale;
    double room = fmax(0.0, rect.w - 8.0 * scale);
    double anchor = rect.x + fmin(4.0 * scale, rect.w * 0.5) + e->u * room;
    double fade = (1.0 - t) * (1.0 - t) * gain * e->strength;
    bool submit = e->kind == NATIVE_POWER_SUBMIT;
    if (submit) {
        double x = rect.x + fmin(4.0 * scale, rect.w * 0.5) + room * t * t;
        double tail = room * fmax(0.0, t * t - 0.075);
        native_symbols_line(surface, rect.x + fmin(4.0 * scale, rect.w * 0.5) + tail,
                             bottom, x, bottom, 1.5 * scale, cyan, fade * 0.8);
        anchor = x;
    } else {
        double spread = (3.0 + 8.0 * t) * scale;
        native_symbols_line(surface, anchor - spread, bottom, anchor + spread,
                             bottom, 0.8 * scale, cyan, fade * 0.45);
    }
    for (int p = 0; p < particles; ++p) {
        uint32_t key = e->seed ^ ((uint32_t)p + 1u) * UINT32_C(0x9e3779b9);
        double a = random01(key), b = random01(key ^ UINT32_C(0x85ebca6b));
        double direction = a < 0.5 ? -1.0 : 1.0;
        double vx = direction * (3.0 + a * 13.0) * scale;
        double lift = sin(t * POWER_PI) * (2.0 + b * 5.5) * scale;
        double x = anchor + vx * t, y = bottom - lift;
        double tail = (0.4 + b * 1.5) * scale * (1.0 - t);
        native_symbols_line(surface, x - direction * tail, y + tail * 0.4,
                             x, y, (0.65 + 0.45 * b) * scale,
                             p % 3 ? cyan : hot, fade * (0.55 + b * 0.4));
    }
}

static void draw_resolve(pixel_fx_surface_t *surface, native_power_rect_t rect,
                         double scale, const native_power_impulse_t *e,
                         double t, double gain) {
    bool failed = e->kind == NATIVE_POWER_FAILURE;
    bool tool = e->kind == NATIVE_POWER_TOOL_START;
    pixel_fx_rgb_t color = failed ? (pixel_fx_rgb_t){255, 157, 113} :
                           tool ? (pixel_fx_rgb_t){161, 173, 255} :
                                  (pixel_fx_rgb_t){119, 244, 205};
    double anchor = rect.x + rect.w * e->u;
    double y = rect.y + 1.2 * scale;
    double eased = 1.0 - (1.0 - t) * (1.0 - t);
    double radius = (2.0 + (tool ? 11.0 : 19.0) * eased) * scale;
    double fade = (1.0 - t) * gain;
    if (failed) {
        for (int i = 0; i < 4; ++i) {
            double start = i * POWER_PI * 0.5 + 0.22;
            native_symbols_arc(surface, anchor, y, radius, start,
                                start + POWER_PI * 0.32, scale, color, fade * 0.9);
        }
    } else {
        native_symbols_arc(surface, anchor, y, radius, 0.08, POWER_PI - 0.08,
                            (tool ? 1.0 : 1.3) * scale, color, fade * 0.9);
        if (!tool) native_symbols_arc(surface, anchor, y, radius * 0.66,
                                      0.12, POWER_PI - 0.12, 0.65 * scale,
                                      color, fade * 0.35);
    }
    double half = (4.0 + 25.0 * eased) * scale;
    native_symbols_line(surface, anchor - half, y, anchor + half, y,
                         0.8 * scale, color, fade * 0.45);
}

void native_power_draw(const native_power_t *power, pixel_fx_surface_t *surface,
                       native_power_rect_t rect, double scale, double now) {
    if (!native_power_active(power, now) || !begin_clip(surface, rect, scale)) return;
    /* Draw under two extra clips rather than letting spark trajectories enter
     * the text region. Full clip stacks simply omit presentation. */
    double band = fmin(rect.h * 0.5, 10.0 * scale);
    double gain = amplitude(power->mode);
    int particles = power->mode == NATIVE_POWER_FULL ? 10 :
                    power->mode == NATIVE_POWER_EXPRESSIVE ? 6 : 3;
    for (int i = 0; i < NATIVE_POWER_MAX_EVENTS; ++i) {
        const native_power_impulse_t *e = &power->events[i];
        double duration = lifetime(e->kind);
        if (!e->used || now < e->start || duration <= 0.0 ||
            now - e->start >= duration) continue;
        bool forge = e->kind == NATIVE_POWER_TYPE || e->kind == NATIVE_POWER_SUBMIT;
        native_power_rect_t edge = rect;
        edge.h = band;
        if (forge) edge.y = rect.y + rect.h - band;
        if (!begin_clip(surface, edge, scale)) continue;
        double t = clamp01((now - e->start) / duration);
        if (forge) draw_forge(surface, rect, scale, e, t, gain, particles);
        else draw_resolve(surface, rect, scale, e, t, gain);
        pixel_fx_clip_pop(surface);
    }
    pixel_fx_clip_pop(surface);
}

void native_power_draw_signal(pixel_fx_surface_t *surface,
                              native_power_rect_t rail, double scale, double now,
                              native_power_mode_t mode, bool reduced_motion,
                              int phase, pixel_fx_rgb_t color) {
    if (!valid_mode(mode) || mode == NATIVE_POWER_OFF || phase <= 0 ||
        !valid_time(now) || !begin_clip(surface, rail, scale)) return;
    double gain = amplitude(mode), center = rail.y + rail.h * 0.5;
    double clock = reduced_motion ? 0.0 : fmod(now, 3600.0);
    double speed = phase == 2 ? 2.2 : phase == 3 ? 1.0 : 1.4;
    double motion = reduced_motion ? 0.0 : clock * speed;
    double excursion = fmin(1.5 * scale, fmax(0.0, (rail.h - scale) * 0.3));
    double stroke = fmax(0.65, 0.8 * scale);
    native_symbols_line(surface, rail.x, center, rail.x + rail.w, center,
                         stroke, color, gain * 0.18);
    enum { SEGMENTS = 40 };
    double previous_x = rail.x;
    double previous_y = center + sin(-motion) * excursion;
    for (int i = 1; i <= SEGMENTS; ++i) {
        double u = (double)i / SEGMENTS;
        double x = rail.x + rail.w * u;
        double y = center + sin(u * POWER_PI * 4.0 - motion) * excursion;
        double envelope = 0.42 + 0.3 * sin(u * POWER_PI);
        native_symbols_line(surface, previous_x, previous_y, x, y,
                             stroke, color, gain * envelope);
        previous_x = x; previous_y = y;
    }
    /* A small packet follows the ribbon only while the caller is active. */
    double packet = reduced_motion ? 0.5 : fmod(clock * speed * 0.22, 1.0);
    double x = rail.x + rail.w * packet;
    double y = center + sin(packet * POWER_PI * 4.0 - motion) * excursion;
    native_symbols_circle(surface, x, y, 1.1 * scale, 0.0, color, gain * 0.85);
    pixel_fx_clip_pop(surface);
}
