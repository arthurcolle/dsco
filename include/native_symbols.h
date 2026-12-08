#ifndef DSCO_NATIVE_SYMBOLS_H
#define DSCO_NATIVE_SYMBOLS_H

#include "pixel_fx.h"

/* Device-pixel geometry on packed RGB. Analytic distance coverage gives a
 * one-pixel antialiased edge at any raster scale. Each draw blends a pixel
 * once, including overlapping strokes in a symbol. Surface clips apply.
 * Nonfinite, excessive (>1e9), or invalid geometry is ignored. */
void native_symbols_line(pixel_fx_surface_t *surface, double x0, double y0,
                         double x1, double y1, double width,
                         pixel_fx_rgb_t color, double alpha);
/* width <= 0 fills the disc; a positive width centers a circular stroke. */
void native_symbols_circle(pixel_fx_surface_t *surface, double cx, double cy,
                           double radius, double width,
                           pixel_fx_rgb_t color, double alpha);
/* Angles are radians; positive spans move clockwise in screen coordinates.
 * Negative spans reverse direction. Full turns draw one ring; round caps. */
void native_symbols_arc(pixel_fx_surface_t *surface, double cx, double cy,
                        double radius, double start, double end, double width,
                        pixel_fx_rgb_t color, double alpha);

typedef enum {
    NATIVE_SYMBOL_INVALID = -1,
    NATIVE_SYMBOL_POWER = 0,
    NATIVE_SYMBOL_SPARK,
    NATIVE_SYMBOL_THINK,
    NATIVE_SYMBOL_TOOL,
    NATIVE_SYMBOL_CHECK,
    NATIVE_SYMBOL_ERROR,
    NATIVE_SYMBOL_ARROW,
    NATIVE_SYMBOL_MIC,
    NATIVE_SYMBOL_PAUSE,
    NATIVE_SYMBOL_ORBIT,
    NATIVE_SYMBOL_COUNT
} native_symbol_t;

/* size is the nominal square side; stroke <= 0 selects a scale-aware width.
 * Symbols have breathing room inside that square. No fonts or image assets. */
void native_symbol_draw(pixel_fx_surface_t *surface, native_symbol_t kind,
                        double cx, double cy, double size, double stroke,
                        pixel_fx_rgb_t color, double alpha);
/* Exact lowercase UI names and semantic aliases; unknown/null -> INVALID. */
native_symbol_t native_symbol_from_name(const char *name);

#endif
