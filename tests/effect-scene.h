#ifndef UMBRIEL_TEST_EFFECT_SCENE_H
#define UMBRIEL_TEST_EFFECT_SCENE_H

#include <stdint.h>

/* Fullscreen, unscaled XRGB8888 SHM parent and transparent ARGB8888 child. */
enum {
    EFFECT_WIDTH = 472, EFFECT_HEIGHT = 320,
    CHILD_X = 64, CHILD_Y = 48, CHILD_W = 256, CHILD_H = 192,
    STAMP_X = 8, STAMP_Y = 8, STAMP_SIZE = 16,
};

/* wl_region_{add,subtract} arguments, in child-surface coordinates. */
#define EFFECT_FIRST_RECT  -32, 16, 128, 144
#define EFFECT_HOLE_RECT    24, 48,  40,  48
#define EFFECT_SECOND_RECT 160, 80, 144, 144

static inline uint32_t effect_pixel(int x, int y) {
    /* Both halves have 2x2 checker cells, but different mean luminance. A
     * constant grey fill in both blur regions is not a blurred backdrop. */
    unsigned gray = x < CHILD_X + 128 ? 8u : 100u;
    if (((x / 2) ^ (y / 2)) & 1) gray += 144u;
    return UINT32_C(0xff000000) | (gray * UINT32_C(0x010101));
}

/* Independent desynchronized sibling, with a new level at each stamp N. */
static inline uint32_t effect_stamp(unsigned epoch) {
    return UINT32_C(0xff000000) | ((8u * epoch) * UINT32_C(0x010101));
}

#endif
