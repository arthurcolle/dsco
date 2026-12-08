#ifndef DSCO_NATIVE_POWER_H
#define DSCO_NATIVE_POWER_H

#include "pixel_fx.h"
#include <stdbool.h>
#include <stdint.h>

/* Procedural presentation only: callers emit actual lifecycle observations.
 * Coordinates and rectangles are device pixels; scale is backing pixels per
 * logical pixel. Events use one monotonic seconds clock and normalized x u. */
typedef enum {
    NATIVE_POWER_OFF = 0,
    NATIVE_POWER_SUBTLE,
    NATIVE_POWER_EXPRESSIVE,
    NATIVE_POWER_FULL
} native_power_mode_t;

typedef enum {
    NATIVE_POWER_TYPE = 0,
    NATIVE_POWER_SUBMIT,
    NATIVE_POWER_TOOL_START,
    NATIVE_POWER_COMPLETE,
    NATIVE_POWER_FAILURE
} native_power_event_t;

typedef struct { double x, y, w, h; } native_power_rect_t;

#define NATIVE_POWER_MAX_EVENTS 24
#define NATIVE_POWER_TYPE_INTERVAL 0.05

typedef struct {
    native_power_event_t kind;
    double start, u, strength;
    uint32_t seed;
    bool used;
} native_power_impulse_t;

typedef struct {
    native_power_mode_t mode;
    bool reduced_motion;
    native_power_impulse_t events[NATIVE_POWER_MAX_EVENTS];
    double last_type_time, last_time;
    uint32_t emitted, coalesced;
} native_power_t;

bool native_power_mode_parse(const char *name, native_power_mode_t *out);
const char *native_power_mode_name(native_power_mode_t mode);
void native_power_init(native_power_t *power, native_power_mode_t mode,
                       bool reduced_motion);
/* Changing mode or motion policy clears old effects. */
void native_power_set_mode(native_power_t *power, native_power_mode_t mode,
                           bool reduced_motion);
/* Returns true for a new impulse, false for coalesced/disabled/invalid input.
 * Typing may coalesce presentation; the engine never receives input text.
 * Backward clock observations clear stale presentation before accepting events. */
bool native_power_emit(native_power_t *power, native_power_event_t event,
                       double now, uint32_t seed, double u);
/* False once all impulses expire; idle needs no animation tick. */
bool native_power_active(const native_power_t *power, double now);
/* Effects are clipped to the rectangle and its <=10 logical pixel edge bands. */
void native_power_draw(const native_power_t *power, pixel_fx_surface_t *surface,
                       native_power_rect_t rect, double scale, double now);
/* Caller invokes only during actual active lifecycle: phase 1 reasoning,
 * 2 execution, 3 response; <=0 parks. Reduced motion yields a static rail. */
void native_power_draw_signal(pixel_fx_surface_t *surface,
                              native_power_rect_t rail, double scale, double now,
                              native_power_mode_t mode, bool reduced_motion,
                              int phase, pixel_fx_rgb_t color);

#endif
