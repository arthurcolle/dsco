#include "native_power.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WIDTH 320
#define HEIGHT 180
#define BYTES (WIDTH * HEIGHT * 3)
#define GUARD 64

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

static uint8_t image_a[BYTES + GUARD * 2], image_b[BYTES + GUARD * 2];
static const native_power_rect_t composer = {20, 20, 280, 130};

static void canvas(pixel_fx_surface_t *surface, uint8_t *buffer) {
    memset(buffer, 0xa5, BYTES + GUARD * 2);
    memset(buffer + GUARD, 0, BYTES);
    pixel_fx_surface_init(surface, buffer + GUARD, WIDTH, HEIGHT);
}
static uint64_t energy(const uint8_t *buffer) {
    uint64_t total = 0;
    for (int i = 0; i < BYTES; ++i) total += buffer[GUARD + i];
    return total;
}
static uint64_t hash(const uint8_t *buffer) {
    uint64_t out = UINT64_C(1469598103934665603);
    for (int i = 0; i < BYTES; ++i) {
        out ^= buffer[GUARD + i]; out *= UINT64_C(1099511628211);
    }
    return out;
}
static bool guards_intact(const uint8_t *buffer) {
    for (int i = 0; i < GUARD; ++i)
        if (buffer[i] != 0xa5 || buffer[GUARD + BYTES + i] != 0xa5) return false;
    return true;
}
static unsigned used(const native_power_t *power) {
    unsigned count = 0;
    for (int i = 0; i < NATIVE_POWER_MAX_EVENTS; ++i) count += power->events[i].used;
    return count;
}

static int lifecycle(void) {
    native_power_t power;
    native_power_mode_t mode = NATIVE_POWER_FULL;
    CHECK(native_power_mode_parse("off", &mode) && mode == NATIVE_POWER_OFF);
    CHECK(native_power_mode_parse("subtle", &mode) && mode == NATIVE_POWER_SUBTLE);
    CHECK(native_power_mode_parse("expressive", &mode) && mode == NATIVE_POWER_EXPRESSIVE);
    CHECK(native_power_mode_parse("full", &mode) && mode == NATIVE_POWER_FULL);
    CHECK(!native_power_mode_parse("unexpected", &mode) && mode == NATIVE_POWER_FULL);
    CHECK(!native_power_mode_parse(NULL, &mode));
    CHECK(!native_power_mode_parse("full", NULL));
    CHECK(!strcmp(native_power_mode_name(NATIVE_POWER_EXPRESSIVE), "expressive"));
    CHECK(!strcmp(native_power_mode_name((native_power_mode_t)44), "off"));
    native_power_init(&power, NATIVE_POWER_EXPRESSIVE, false);
    CHECK(!native_power_active(&power, 0.0));
    CHECK(native_power_emit(&power, NATIVE_POWER_SUBMIT, 0.0, 1, 0.5));
    CHECK(native_power_active(&power, 0.0));
    CHECK(native_power_active(&power, 0.70));
    CHECK(!native_power_active(&power, 0.72));
    CHECK(!native_power_active(&power, 10000.0));
    native_power_set_mode(&power, NATIVE_POWER_EXPRESSIVE, false);
    CHECK(used(&power) == 1); /* unchanged policy preserves a live effect */
    native_power_set_mode(&power, NATIVE_POWER_FULL, false);
    CHECK(used(&power) == 0);
    CHECK(native_power_emit(&power, NATIVE_POWER_FAILURE, 3.0, 1, 0.5));
    CHECK(native_power_active(&power, 4.03));
    CHECK(!native_power_active(&power, 4.05));
    native_power_set_mode(&power, NATIVE_POWER_OFF, false);
    CHECK(used(&power) == 0 && !native_power_active(&power, 3.01));
    CHECK(!native_power_emit(&power, NATIVE_POWER_COMPLETE, 3.01, 1, 0.5));
    native_power_set_mode(&power, NATIVE_POWER_FULL, true);
    CHECK(!native_power_emit(&power, NATIVE_POWER_TYPE, 5.0, 1, 0.5));
    CHECK(!native_power_active(&power, 5.0));
    native_power_set_mode(&power, NATIVE_POWER_FULL, false);
    CHECK(native_power_emit(&power, NATIVE_POWER_COMPLETE, 10.0, 1, 0.5));
    CHECK(native_power_emit(&power, NATIVE_POWER_TOOL_START, 2.0, 2, 0.3));
    CHECK(used(&power) == 1); /* stale clock effects cannot reappear */
    CHECK(!native_power_active(&power, 2.61));
    native_power_set_mode(&power, (native_power_mode_t)77, false);
    CHECK(power.mode == NATIVE_POWER_OFF && used(&power) == 0);
    native_power_init(NULL, NATIVE_POWER_FULL, false);
    native_power_set_mode(NULL, NATIVE_POWER_FULL, false);
    CHECK(!native_power_emit(NULL, NATIVE_POWER_TYPE, 0, 1, 0.5));
    CHECK(!native_power_active(NULL, 0));
    return 0;
}

static int bounded(void) {
    native_power_t power;
    native_power_init(&power, NATIVE_POWER_FULL, false);
    for (unsigned i = 0; i < 2000; ++i)
        native_power_emit(&power, NATIVE_POWER_TYPE, i / 2000.0, i, 0.5);
    CHECK(power.emitted <= 20 && power.emitted >= 19);
    CHECK(power.emitted + power.coalesced == 2000);
    CHECK(used(&power) <= 10);
    CHECK(!native_power_active(&power, 1.50));
    native_power_init(&power, NATIVE_POWER_FULL, false);
    CHECK(native_power_emit(&power, NATIVE_POWER_TYPE, 0, 1, 0.2));
    CHECK(!native_power_emit(&power, NATIVE_POWER_TYPE, 0.001, 2, 0.8));
    CHECK(power.events[0].start == 0 && power.events[0].u == 0.8);
    CHECK(power.events[0].strength > 1.0);
    CHECK(!native_power_active(&power, 0.48));
    for (unsigned i = 0; i < 5000; ++i)
        CHECK(native_power_emit(&power, NATIVE_POWER_TOOL_START,
                                2.0 + i * 0.00001, i, 0.5));
    CHECK(used(&power) == NATIVE_POWER_MAX_EVENTS);
    CHECK(!native_power_active(&power, 3.0));
    CHECK(native_power_emit(&power, NATIVE_POWER_COMPLETE, 4.0, 1, -2));
    CHECK(used(&power) == 1 && power.events[0].u == 0.0);
    CHECK(native_power_emit(&power, NATIVE_POWER_COMPLETE, 4.1, 1, 3));
    CHECK(power.events[1].u == 1.0);
    const double invalid[] = {NAN, INFINITY, -INFINITY, -0.1};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        native_power_t before = power;
        CHECK(!native_power_emit(&power, NATIVE_POWER_SUBMIT, invalid[i], 1, 0.5));
        CHECK(!memcmp(&power, &before, sizeof(power)));
        CHECK(!native_power_active(&power, invalid[i]));
    }
    native_power_t before = power;
    CHECK(!native_power_emit(&power, NATIVE_POWER_SUBMIT, 4.2, 1, NAN));
    CHECK(!native_power_emit(&power, (native_power_event_t)87, 4.2, 1, 0.5));
    CHECK(!memcmp(&power, &before, sizeof(power)));
    return 0;
}

static int raster(void) {
    pixel_fx_surface_t a, b;
    native_power_t power, duplicate;
    native_power_init(&power, NATIVE_POWER_FULL, false);
    native_power_init(&duplicate, NATIVE_POWER_FULL, false);
    for (int k = NATIVE_POWER_TYPE; k <= NATIVE_POWER_FAILURE; ++k) {
        CHECK(native_power_emit(&power, (native_power_event_t)k, 10, (uint32_t)k, 0.5));
        CHECK(native_power_emit(&duplicate, (native_power_event_t)k, 10, (uint32_t)k, 0.5));
    }
    canvas(&a, image_a); canvas(&b, image_b);
    native_power_draw(&power, &a, composer, 1.5, 10.19);
    native_power_draw(&duplicate, &b, composer, 1.5, 10.19);
    CHECK(energy(image_a) > 0 && !memcmp(image_a, image_b, sizeof(image_a)));
    CHECK(guards_intact(image_a) && a.clip_depth == 0);
    uint64_t first = hash(image_a);
    canvas(&b, image_b);
    native_power_draw(&power, &b, composer, 1.5, 10.27);
    CHECK(first != hash(image_b));
    for (int y = 0; y < HEIGHT; ++y) for (int x = 0; x < WIDTH; ++x) {
        bool allowed = x >= 20 && x < 300 &&
                       ((y >= 20 && y < 35) || (y >= 135 && y < 150));
        if (!allowed) {
            int i = GUARD + (y * WIDTH + x) * 3;
            CHECK(!image_a[i] && !image_a[i + 1] && !image_a[i + 2]);
        }
    }
    canvas(&a, image_a);
    native_power_draw(&power, &a, composer, 1.5, 12);
    CHECK(!energy(image_a) && !native_power_active(&power, 12));
    uint64_t levels[4] = {0};
    for (int mode = NATIVE_POWER_SUBTLE; mode <= NATIVE_POWER_FULL; ++mode) {
        canvas(&a, image_a);
        native_power_init(&power, (native_power_mode_t)mode, false);
        CHECK(native_power_emit(&power, NATIVE_POWER_SUBMIT, 1, 43, 0.5));
        native_power_draw(&power, &a, composer, 1.0, 1.20);
        levels[mode] = energy(image_a);
    }
    CHECK(levels[NATIVE_POWER_FULL] > levels[NATIVE_POWER_EXPRESSIVE]);
    CHECK(levels[NATIVE_POWER_EXPRESSIVE] > levels[NATIVE_POWER_SUBTLE]);
    native_power_init(&power, NATIVE_POWER_FULL, false);
    CHECK(native_power_emit(&power, NATIVE_POWER_SUBMIT, 1, 43, 0.5));
    canvas(&a, image_a);
    CHECK(pixel_fx_clip_push(&a, 50, 25, 210, 120));
    native_power_draw(&power, &a, composer, 1, 1.2);
    CHECK(a.clip_depth == 1);
    for (int y = 0; y < HEIGHT; ++y) for (int x = 0; x < WIDTH; ++x) {
        if (x >= 50 && x < 260 && y >= 25 && y < 145) continue;
        int i = GUARD + (y * WIDTH + x) * 3;
        CHECK(!image_a[i] && !image_a[i + 1] && !image_a[i + 2]);
    }
    CHECK(guards_intact(image_a));
    return 0;
}

static int signal_and_invalid(void) {
    pixel_fx_surface_t a, b;
    const pixel_fx_rgb_t cyan = {100, 230, 255};
    native_power_rect_t rail = {20, 10, 280, 6};
    canvas(&a, image_a); canvas(&b, image_b);
    native_power_draw_signal(&a, rail, 1, 1, NATIVE_POWER_FULL, true, 1, cyan);
    native_power_draw_signal(&b, rail, 1, 1001, NATIVE_POWER_FULL, true, 1, cyan);
    CHECK(energy(image_a) > 0 && !memcmp(image_a, image_b, sizeof(image_a)));
    CHECK(guards_intact(image_a) && a.clip_depth == 0);
    canvas(&a, image_a); canvas(&b, image_b);
    native_power_draw_signal(&a, rail, 1, 1, NATIVE_POWER_FULL, false, 2, cyan);
    native_power_draw_signal(&b, rail, 1, 1.13, NATIVE_POWER_FULL, false, 2, cyan);
    CHECK(hash(image_a) != hash(image_b));
    canvas(&a, image_a);
    native_power_draw_signal(&a, rail, 1, 1, NATIVE_POWER_FULL, false, 0, cyan);
    CHECK(!energy(image_a));
    native_power_draw_signal(&a, rail, 1, 1, NATIVE_POWER_OFF, false, 1, cyan);
    CHECK(!energy(image_a));
    native_power_t power;
    native_power_init(&power, NATIVE_POWER_FULL, false);
    CHECK(native_power_emit(&power, NATIVE_POWER_COMPLETE, 1, 43, 0.5));
    const native_power_rect_t invalid[] = {
        {NAN, 20, 100, 30}, {20, INFINITY, 100, 30}, {20, 20, NAN, 30},
        {20, 20, 100, -1}, {20, 20, 100, 0}, {1e300, 20, 1e300, 30},
        {-1e300, 20, 100, 30}, {20, 20, INFINITY, 30}
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        native_power_draw(&power, &a, invalid[i], 1, 1.1);
        native_power_draw_signal(&a, invalid[i], 1, 1, NATIVE_POWER_FULL, false, 1, cyan);
        CHECK(!energy(image_a) && a.clip_depth == 0);
    }
    const double bad_scale[] = {NAN, INFINITY, -1, 0, 1e300};
    for (unsigned i = 0; i < sizeof(bad_scale) / sizeof(bad_scale[0]); ++i) {
        native_power_draw(&power, &a, composer, bad_scale[i], 1.1);
        native_power_draw_signal(&a, rail, bad_scale[i], 1, NATIVE_POWER_FULL, false, 1, cyan);
        CHECK(!energy(image_a) && a.clip_depth == 0);
    }
    native_power_draw(&power, &a, composer, 1, NAN);
    native_power_draw_signal(&a, rail, 1, INFINITY, NATIVE_POWER_FULL, false, 1, cyan);
    CHECK(!energy(image_a));
    for (int i = 0; i < PIXEL_FX_CLIP_DEPTH; ++i)
        CHECK(pixel_fx_clip_push(&a, 0, 0, WIDTH, HEIGHT));
    native_power_draw(&power, &a, composer, 1, 1.1);
    native_power_draw_signal(&a, rail, 1, 1, NATIVE_POWER_FULL, false, 1, cyan);
    CHECK(!energy(image_a) && a.clip_depth == PIXEL_FX_CLIP_DEPTH);
    pixel_fx_clip_pop(&a);
    native_power_draw(&power, &a, composer, 1, 1.1);
    CHECK(!energy(image_a) && a.clip_depth == PIXEL_FX_CLIP_DEPTH - 1);
    CHECK(guards_intact(image_a));
    native_power_draw(&power, NULL, composer, 1, 1.1);
    native_power_draw_signal(NULL, rail, 1, 1, NATIVE_POWER_FULL, false, 1, cyan);
    return 0;
}

int main(void) {
    if (lifecycle() || bounded() || raster() || signal_and_invalid()) return 1;
    printf("PASS: %u native power checks; deterministic bounded events, idle parking, reduced motion, edge clips\n", checks);
    return 0;
}
