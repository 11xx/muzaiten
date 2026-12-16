/* Standalone procedural album artwork. Define SLEEVE_V2_IMPLEMENTATION before including
   this file in one C11 translation unit. Link with the C math library.

   All calls borrow caller-owned storage, allocate nothing, and return 0 on success or
   -1 on invalid arguments with the destination unchanged. The cover and pixel buffer
   must be disjoint. Read-only covers can be shared across threads.

   This is free and unencumbered software released into the public domain. See UNLICENSE. */

#ifndef SLEEVE_V2_H
#define SLEEVE_V2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SLEEVE_V2_GENERATOR 2

typedef enum sleeve_v2_family {
    SLEEVE_V2_AUTO,
    SLEEVE_V2_SUNSET,
    SLEEVE_V2_NOCTURNE,
    SLEEVE_V2_SURF,
    SLEEVE_V2_PRINT,
    SLEEVE_V2_ALPINE,
    SLEEVE_V2_BLOOM,
} sleeve_v2_family;

enum { SLEEVE_V2_FAMILIES = SLEEVE_V2_BLOOM + 1 };

typedef enum sleeve_v2_role {
    SLEEVE_V2_DEEP,
    SLEEVE_V2_MID,
    SLEEVE_V2_PALE,
    SLEEVE_V2_ACCENT,
    SLEEVE_V2_SECONDARY,
} sleeve_v2_role;

enum { SLEEVE_V2_ROLES = SLEEVE_V2_SECONDARY + 1 };

typedef struct sleeve_v2_colour {
    uint8_t r, g, b, a;
} sleeve_v2_colour;

typedef struct sleeve_v2_cover {
    uint64_t seed;
    int family;
    sleeve_v2_colour palette[SLEEVE_V2_ROLES];
} sleeve_v2_cover;

/* AUTO picks a family from the seed. The result always names a concrete family. */
int sleeve_v2_generate(uint64_t seed, int family, sleeve_v2_cover *cover);

/* Opaque sRGB RGBA8, stretched to width and height (each 1..16384).
   The positive byte stride must span a row. Row offsets must fit in ptrdiff_t. */
int sleeve_v2_render(const sleeve_v2_cover *cover, int width, int height, uint8_t *rgba, ptrdiff_t stride);

/* Writes only [row0, row1) in the full-image buffer, with 0 <= row0 <= row1 <= height. */
int sleeve_v2_render_rows(const sleeve_v2_cover *cover, int width, int height, int row0, int row1, uint8_t *rgba,
                          ptrdiff_t stride);

#ifdef __cplusplus
}
#endif

#endif

#if defined(SLEEVE_V2_IMPLEMENTATION) && !defined(SLEEVE_V2_IMPLEMENTED)
#define SLEEVE_V2_IMPLEMENTED

#if !defined(__GNUC__) && !defined(__clang__)
#include <math.h>
#endif

typedef struct sleeve_v2_rgb {
    float r, g, b;
} sleeve_v2_rgb;

enum { SLEEVE_V2_BREAKERS = 6 };

typedef struct sleeve_v2_ridges {
    float centre, west, east, front;
} sleeve_v2_ridges;

typedef union sleeve_v2_column {
    float skyline;
    float breakers[SLEEVE_V2_BREAKERS];
    sleeve_v2_ridges ridges;
} sleeve_v2_column;

typedef struct sleeve_v2_scene {
    sleeve_v2_rgb deep, mid, pale, accent, secondary;
    uint32_t key;
    float pixel;
    float shift, lift, scale, tilt;
    float cosine, sine;
    sleeve_v2_column column;
} sleeve_v2_scene;

static uint32_t sleeve_v2_hash(uint32_t bits) {
    bits = (bits ^ (bits >> 16)) * UINT32_C(0x7feb352d);
    bits = (bits ^ (bits >> 15)) * UINT32_C(0x846ca68b);
    return bits ^ (bits >> 16);
}

/* SplitMix64 finalizer. A zero key centres the composition and selects the first palette. */
static uint64_t sleeve_v2_key(uint64_t seed) {
    seed = (seed ^ (seed >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    seed = (seed ^ (seed >> 27)) * UINT64_C(0x94d049bb133111eb);
    return seed ^ (seed >> 31);
}

int sleeve_v2_generate(uint64_t seed, int family, sleeve_v2_cover *cover) {
    static const uint32_t inks[][4][SLEEVE_V2_ROLES] = {
        [SLEEVE_V2_SUNSET] =
            {
                {0x080c10, 0x64362c, 0xffb338, 0xff5210, 0xdb2712},
                {0x0a1020, 0x493355, 0xffe393, 0xff6f4b, 0xd32858},
                {0x060f15, 0x20525f, 0xe5ffea, 0x64e8dc, 0x078dba},
                {0x170f20, 0x73304b, 0xffeee3, 0xff9a91, 0xcf3a57},
            },
        [SLEEVE_V2_NOCTURNE] =
            {
                {0x060607, 0x524e4b, 0xfff4e6, 0xd7c6b5, 0x242224},
                {0x090716, 0x534363, 0xffdfc1, 0xf48f62, 0x271431},
                {0x100908, 0x7a3c32, 0xffeab9, 0xffae60, 0x36101c},
                {0x030b10, 0x294c64, 0xf6fcff, 0x8dfbea, 0x0d2335},
            },
        [SLEEVE_V2_SURF] =
            {
                {0x020b1c, 0x133960, 0xe7f5ff, 0x90badf, 0x326694},
                {0x031519, 0x13555c, 0xeefff1, 0x92e9da, 0x159290},
                {0x0f0821, 0x54366c, 0xffecd1, 0xff9a94, 0xad5693},
                {0x100d0d, 0x5b2e23, 0xfff0c3, 0xffb757, 0xbd5b2c},
            },
        [SLEEVE_V2_PRINT] =
            {
                {0x131210, 0xb9916f, 0xecd3af, 0xa41f11, 0xd4551e},
                {0x141a26, 0xb79b87, 0xf3e6cd, 0x164884, 0xe85435},
                {0x1e241f, 0x9a9680, 0xeee2c4, 0x247064, 0xe4a733},
                {0x1f1b26, 0xbda394, 0xf9eacd, 0xf09e0e, 0xac1b2a},
            },
        [SLEEVE_V2_ALPINE] =
            {
                {0x090e19, 0x465060, 0xffd9ac, 0xff8234, 0xc64225},
                {0x0d1220, 0x43445f, 0xfff0dc, 0xfc9a8f, 0xd44358},
                {0x021224, 0x324760, 0xf5fbff, 0x89d4e8, 0x3176a6},
                {0x0c1522, 0x425866, 0xfff9ce, 0xffcd7a, 0xdf692b},
            },
        [SLEEVE_V2_BLOOM] =
            {
                {0x080806, 0x66141b, 0xffca72, 0xd23a40, 0xff7a4d},
                {0x080714, 0x3f175a, 0xffdb66, 0xb47ace, 0xfc9fd5},
                {0x031219, 0x13377e, 0xfde590, 0x37a4e7, 0xafffff},
                {0x0f120e, 0x82563a, 0xffbf35, 0xffedcd, 0xff9164},
            },
    };
    _Static_assert(sizeof inks / sizeof *inks == SLEEVE_V2_FAMILIES, "each family needs inks");

    if (!cover || family < SLEEVE_V2_AUTO || family >= SLEEVE_V2_FAMILIES) {
        return -1;
    }
    uint64_t key = sleeve_v2_key(seed);
    if (family == SLEEVE_V2_AUTO) {
        family = 1 + (int)(key % (SLEEVE_V2_FAMILIES - 1));
    }
    cover->seed = seed;
    cover->family = family;
    for (int i = 0; i < SLEEVE_V2_ROLES; i++) {
        uint32_t rgb = inks[family][key >> 62][i];
        cover->palette[i] = (sleeve_v2_colour){
            .r = (uint8_t)(rgb >> 16),
            .g = (uint8_t)(rgb >> 8),
            .b = (uint8_t)rgb,
            .a = 255,
        };
    }
    return 0;
}

static float sleeve_v2_unit(uint32_t bits) {
    return (float)(bits >> 8) * 0x1p-24f;
}

static float sleeve_v2_choice(uint32_t key, uint32_t stream) {
    float r = sleeve_v2_unit(sleeve_v2_hash(key * (stream * 2 + 1)));
    return 2 * (r < 0.5f ? r : r - 1);
}

static float sleeve_v2_clamp(float n) {
    return n < 0 ? 0 : n > 1 ? 1 : n;
}

static float sleeve_v2_lerp(float a, float b, float t) {
    return a + (b - a) * t;
}

static float sleeve_v2_smooth(float a, float b, float x) {
    float t = sleeve_v2_clamp((x - a) / (b - a));
    return t * t * (3 - 2 * t);
}

static float sleeve_v2_sq(float x) {
    return x * x;
}

static float sleeve_v2_sqrt(float x) {
#if defined(__GNUC__) || defined(__clang__)
    return x > 0 ? __builtin_sqrtf(x) : 0;
#else
    return sqrtf(x);
#endif
}

static float sleeve_v2_min(float a, float b) {
    return a < b ? a : b;
}

static float sleeve_v2_max(float a, float b) {
    return a > b ? a : b;
}

static float sleeve_v2_abs(float x) {
    return x < 0 ? -x : x;
}

/* Grid locations are bounded by the normalized scene coordinates and octave frequencies. */
static int sleeve_v2_floor(float x) {
    int i = (int)x;
    return i - ((float)i > x);
}

/* All phases are under 4096 radians. Split pi keeps the half-turn reduction precise in
   binary32. A degree-eleven series on [-pi/2, pi/2] avoids a host-specific sine routine. */
static float sleeve_v2_sin(float x) {
    int turns = sleeve_v2_floor(x * 0.31830988618f + 0.5f);
    float t = (x - (float)turns * 3.140625f) - (float)turns * 0.00096765358979f;
    float u = t * t;
    float f = 1.0f / 362880 - u / 39916800;
    f = 1.0f / 5040 - u * f;
    f = 1.0f / 120 - u * f;
    f = 1.0f / 6 - u * f;
    return (turns % 2 ? -t : t) * (1 - u * f);
}

static float sleeve_v2_length(float x, float y) {
    return sleeve_v2_sqrt(x * x + y * y);
}

static float sleeve_v2_bell(float x) {
    return 1 / sleeve_v2_sq(1 + x * x);
}

static sleeve_v2_rgb sleeve_v2_mix(sleeve_v2_rgb a, sleeve_v2_rgb b, float t) {
    t = sleeve_v2_clamp(t);
    return (sleeve_v2_rgb){
        .r = sleeve_v2_lerp(a.r, b.r, t),
        .g = sleeve_v2_lerp(a.g, b.g, t),
        .b = sleeve_v2_lerp(a.b, b.b, t),
    };
}

static sleeve_v2_rgb sleeve_v2_light(sleeve_v2_rgb c, float gain, float lift) {
    return (sleeve_v2_rgb){
        .r = c.r * gain + lift,
        .g = c.g * gain + lift,
        .b = c.b * gain + lift,
    };
}

static uint32_t sleeve_v2_grid(uint32_t key, int x, int y) {
    return key + (uint32_t)x * UINT32_C(0x1e35a7bd) + (uint32_t)y * UINT32_C(0x9e3779b9);
}

/* Cubic value noise in [-1,1]. The grid wraps in unsigned arithmetic across the axes. */
static float sleeve_v2_noise(uint32_t key, float x, float y) {
    int ix = sleeve_v2_floor(x);
    int iy = sleeve_v2_floor(y);
    float u = sleeve_v2_smooth(0, 1, x - (float)ix);
    float v = sleeve_v2_smooth(0, 1, y - (float)iy);
    float a = sleeve_v2_unit(sleeve_v2_hash(sleeve_v2_grid(key, ix, iy)));
    float b = sleeve_v2_unit(sleeve_v2_hash(sleeve_v2_grid(key, ix + 1, iy)));
    float c = sleeve_v2_unit(sleeve_v2_hash(sleeve_v2_grid(key, ix, iy + 1)));
    float d = sleeve_v2_unit(sleeve_v2_hash(sleeve_v2_grid(key, ix + 1, iy + 1)));
    return 2 * sleeve_v2_lerp(sleeve_v2_lerp(a, b, u), sleeve_v2_lerp(c, d, u), v) - 1;
}

static float sleeve_v2_cloud(uint32_t key, float x, float y) {
    float a = sleeve_v2_noise(key, x, y);
    float b = sleeve_v2_noise(key + 11, x * 2.17f + y * 0.32f, y * 2.17f - x * 0.32f);
    float c = sleeve_v2_noise(key + 31, x * 5.37f, y * 5.37f);
    return a * 0.58f + b * 0.28f + c * 0.14f;
}

static float sleeve_v2_edge(float inside, float pixel) {
    return sleeve_v2_clamp(inside / pixel + 0.5f);
}

static float sleeve_v2_segment(float x, float y, float ax, float ay, float bx, float by, float ra, float rb) {
    float dx = bx - ax;
    float dy = by - ay;
    float t = sleeve_v2_clamp(((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy));
    return sleeve_v2_lerp(ra, rb, t) - sleeve_v2_length(x - ax - t * dx, y - ay - t * dy);
}

static float sleeve_v2_walker(float dx, float y, float pixel) {
    float x = sleeve_v2_abs(dx);
    if (x > 0.047f || y < -0.205f || y > 0.02f) {
        return 0;
    }
    float head = 0.0128f - sleeve_v2_length(x, (y + 0.171f) * 0.85f);
    float neck = sleeve_v2_segment(x, y, 0, -0.161f, 0, -0.144f, 0.007f, 0.008f);
    float body = sleeve_v2_segment(x, y, 0, -0.132f, 0, -0.082f, 0.019f, 0.016f);
    float arm = sleeve_v2_segment(x, y, 0.019f, -0.139f, 0.028f, -0.085f, 0.007f, 0.0035f);
    float hand = sleeve_v2_segment(x, y, 0.027f, -0.085f, 0.027f, -0.074f, 0.003f, 0.004f);
    float leg = sleeve_v2_segment(x, y, 0.009f, -0.084f, 0.012f, -0.003f, 0.0095f, 0.0044f);
    float foot = sleeve_v2_segment(x, y, 0.012f, -0.004f, 0.016f, -0.002f, 0.005f, 0.004f);
    float shoulders = sleeve_v2_segment(x, y, 0.003f, -0.145f, 0.018f, -0.139f, 0.009f, 0.009f);
    float upper = sleeve_v2_max(sleeve_v2_max(head, neck), sleeve_v2_max(body, shoulders));
    float lower = sleeve_v2_max(sleeve_v2_max(arm, hand), sleeve_v2_max(leg, foot));
    return sleeve_v2_edge(sleeve_v2_max(upper, lower), pixel);
}

static sleeve_v2_rgb sleeve_v2_sky(const sleeve_v2_scene *s, float x, float y, float horizon, float radius) {
    float dy = y - (horizon - 0.50f * radius);
    float radial = sleeve_v2_length(x, dy);
    float altitude = dy / radius;
    float vapour = sleeve_v2_cloud(s->key + 5, x * 4, y * 19);
    float low = sleeve_v2_smooth(-0.33f, 0.53f, altitude);
    float high = sleeve_v2_smooth(0.24f, -1.14f, altitude);
    float mist = sleeve_v2_smooth(0.17f, 0, horizon - y);
    float glow = sleeve_v2_bell((radial - radius) * 5.5f);
    sleeve_v2_rgb sky = sleeve_v2_mix(s->deep, s->mid, 0.21f + 0.28f * y + 0.11f * vapour + 0.44f * mist);
    sky = sleeve_v2_mix(sky, s->accent, glow * 0.13f + 0.02f * mist);
    sleeve_v2_rgb sun = sleeve_v2_mix(s->accent, s->pale, high * high * 0.92f + 0.05f * vapour);
    sun = sleeve_v2_mix(sun, s->secondary, low * 0.92f);
    sun = sleeve_v2_mix(sun, s->mid, mist * 0.46f + 0.08f * vapour * low);
    float strata = sleeve_v2_cloud(s->key + 391, 7 * x, 61 * y + vapour * 0.5f);
    float cloud = sleeve_v2_smooth(0.002f, 0.51f, strata + 0.25f * vapour);
    float rim = sleeve_v2_edge(radius - radial, s->pixel);
    sleeve_v2_rgb c = sleeve_v2_mix(sky, sun, rim);
    c = sleeve_v2_mix(c, s->mid, (0.04f + low * 0.36f) * cloud);
    float skyline = s->column.skyline;
    c = sleeve_v2_mix(c, s->deep, 0.37f * sleeve_v2_smooth(skyline + 0.004f, skyline, horizon - y));
    return sleeve_v2_mix(c, s->accent, 0.45f * sleeve_v2_bell(x * 6) * mist);
}

static sleeve_v2_rgb sleeve_v2_tide(const sleeve_v2_scene *s, float x, float depth, float radius) {
    float towards = depth / (0.115f + depth);
    float u = x * (10 - 8 * towards);
    float v = 18 * towards + 6 * depth;
    float swell = sleeve_v2_cloud(s->key + 15, u * 0.83f, 0.54f * v);
    float bend = v + 0.43f * swell;
    float chop = sleeve_v2_cloud(s->key + 31, u * 3.7f, bend * 4.2f);
    float ripples = sleeve_v2_noise(s->key + 70, u * 12, bend * 14 + chop * 0.71f);
    float crest = sleeve_v2_sin(5.7f * bend + 0.73f * sleeve_v2_sin(2.7f * v) + 1.8f * x);
    float wave = 0.61f * crest + 0.6f * sleeve_v2_noise(s->key + 121, u, bend) + 0.49f * chop + 0.18f * ripples;
    float low = sleeve_v2_smooth(-0.59f, -0.25f, wave);
    float high = sleeve_v2_smooth(0.61f, 0.34f, wave);
    float flash = sleeve_v2_bell((wave - 0.38f) * 8);
    float column = sleeve_v2_bell((x + swell * 0.068f) / (radius * (0.58f + 0.12f * towards)));
    float spread = sleeve_v2_smooth(0.10f, 0.49f, column + (0.16f * chop + 0.12f * swell) * towards);
    float reflect = spread * low * high;
    float haze = sleeve_v2_smooth(0.11f, 0, depth);
    float caustic = sleeve_v2_smooth(0.42f, 1.0f, column + 0.39f * wave + 0.54f * chop);
    sleeve_v2_rgb c = sleeve_v2_mix(s->deep, s->mid, 0.12f + 0.20f * haze + 0.11f * swell + 0.22f * flash);
    c = sleeve_v2_mix(c, s->secondary, 0.65f * reflect + 0.16f * column);
    c = sleeve_v2_mix(c, s->accent, reflect * (0.19f + caustic * 0.56f) + column * (0.3f * haze + 0.12f * ripples));
    c = sleeve_v2_mix(c, s->pale, (flash * spread * 0.43f + reflect * 0.16f) * caustic);
    return sleeve_v2_mix(c, s->pale, 0.25f * flash * sleeve_v2_smooth(0.46f, 0.87f, ripples));
}

static sleeve_v2_rgb sleeve_v2_sunset(const sleeve_v2_scene *s, float dx, float y) {
    float horizon = 0.673f + 0.082f * s->lift;
    float radius = 0.341f + 0.078f * s->scale;
    float depth = y - horizon;
    float foot = depth - 0.112f;
    float person = dx + 0.068f * s->tilt;
    sleeve_v2_rgb c = depth < 0 ? sleeve_v2_sky(s, dx, y, horizon, radius) : sleeve_v2_tide(s, dx, depth, radius);
    if (foot > 0 && sleeve_v2_abs(person) < 0.09f) {
        float ripple = sleeve_v2_noise(s->key + 9, 12 * person, 202 * foot);
        float reflected = sleeve_v2_walker(person + foot * ripple * 0.11f, -foot * 0.94f, s->pixel + 0.08f * foot);
        float fade = sleeve_v2_smooth(0.215f, 0, foot);
        c = sleeve_v2_mix(c, s->deep, reflected * fade * (0.85f + ripple * 0.27f));
    }
    float shadow = sleeve_v2_bell(18 * person) * sleeve_v2_bell(310 * foot);
    float figure = sleeve_v2_walker(person, foot, s->pixel);
    return sleeve_v2_mix(c, sleeve_v2_light(s->deep, 0.62f, 0), figure + shadow * 0.77f);
}

static float sleeve_v2_spot(float x, float y, float w, float h) {
    return 1 / sleeve_v2_sq(1 + sleeve_v2_sq(x / w) + sleeve_v2_sq(y / h));
}

/* Cubic Hermite contours are single-valued in local portrait height. */
typedef struct sleeve_v2_knot {
    float y, x, slope;
} sleeve_v2_knot;

static float sleeve_v2_profile(float y) {
    static const sleeve_v2_knot outline[] = {
        {0.028f, 0.449f, 1.9f},   {0.139f, 0.665f, 1.2f},   {0.218f, 0.731f, 0.52f},  {0.285f, 0.751f, 0.11f},
        {0.311f, 0.753f, 0},      {0.352f, 0.748f, 0},      {0.427f, 0.801f, 1.05f},  {0.451f, 0.823f, 0},
        {0.474f, 0.808f, -1.76f}, {0.496f, 0.761f, -0.39f}, {0.501f, 0.76f, 0},       {0.538f, 0.785f, 0.59f},
        {0.548f, 0.79f, 0},       {0.566f, 0.773f, -0.39f}, {0.585f, 0.783f, 0},      {0.624f, 0.747f, -0.64f},
        {0.637f, 0.741f, 0},      {0.668f, 0.75f, 0},       {0.697f, 0.729f, -1.71f}, {0.735f, 0.611f, -2.81f},
        {0.793f, 0.547f, -0.34f}, {0.916f, 0.534f, 0.04f},  {1.31f, 0.66f, 0.12f},
    };
    size_t n = sizeof outline / sizeof *outline;
    size_t lo = 0;
    size_t hi = n - 1;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (y < outline[mid].y) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    sleeve_v2_knot a = outline[lo];
    sleeve_v2_knot b = outline[hi];
    float h = b.y - a.y;
    float t = sleeve_v2_clamp((y - a.y) / h);
    return sleeve_v2_lerp(a.x, b.x, t * t * (3 - 2 * t)) + h * t * (1 - t) * ((1 - t) * a.slope - t * b.slope);
}

static float sleeve_v2_eye(float u, float v, float pixel) {
    float h = u - 0.635f;
    float lid = v - 0.39f + 1.94f * h * h;
    float arc = 0.297f + 3.41f * sleeve_v2_sq(h + 0.016f);
    float stroke = sleeve_v2_smooth(0.11f, 0.05f, sleeve_v2_abs(h)) * 0.014f;
    float brow =
        sleeve_v2_edge(stroke - sleeve_v2_abs(v - arc), 0.021f) * sleeve_v2_smooth(0.129f, 0.091f, sleeve_v2_abs(h));
    float lashes = sleeve_v2_smooth(0.103f, 0.064f, sleeve_v2_abs(h + 0.013f));
    float wing =
        sleeve_v2_smooth(0.006f + pixel, 0.0005f, sleeve_v2_abs(lid + 0.013f * sleeve_v2_smooth(-0.058f, -0.114f, h)));
    float lash_tip = lid + 0.013f * sleeve_v2_smooth(-0.042f, -0.115f, h);
    float lash = sleeve_v2_smooth(0.112f, 0.078f, sleeve_v2_abs(h + 0.011f)) * sleeve_v2_bell(208 * lash_tip);
    lash *= sleeve_v2_smooth(-0.04f, -0.09f, h) * sleeve_v2_smooth(-0.81f, 0.68f, sleeve_v2_sin(589 * h + 328 * lid));
    float crease = sleeve_v2_spot(h, lid + 0.043f, 0.09f, 0.019f);
    float light = sleeve_v2_spot(h, lid + 0.017f, 0.069f, 0.024f);
    return 0.63f * light - 0.28f * lash - 0.31f * crease - 0.62f * brow - 0.96f * wing * lashes;
}

static float sleeve_v2_mouth(float u, float v) {
    float corner = sleeve_v2_smooth(0.622f, 0.746f, u);
    float seam = v - 0.569f + 0.008f * sleeve_v2_sin((u - 0.637f) * 37);
    float height = 0.028f * corner;
    float lower = sleeve_v2_smooth(0, height + 0.001f, seam) * sleeve_v2_smooth(height + 0.02f, height, seam);
    float upper = sleeve_v2_smooth(-height - 0.008f, -height, seam) * sleeve_v2_smooth(0, -0.006f, seam);
    float line = sleeve_v2_bell(seam * 197);
    float shine = sleeve_v2_spot(u - 0.759f, seam - 0.017f, 0.046f, 0.012f);
    return corner * (0.145f * lower - 0.15f * upper - 0.49f * line + 0.48f * shine);
}

static float sleeve_v2_portrait_light(float u, float v, float pixel) {
    float cheek = sleeve_v2_spot(u - 0.566f, v - 0.466f + (u - 0.566f) * 0.21f, 0.133f, 0.071f);
    float brow = sleeve_v2_spot(u - 0.631f, v - 0.27f, 0.148f, 0.108f);
    float jaw = sleeve_v2_spot(u - 0.657f, v - 0.644f - (u - 0.657f) * 0.27f, 0.151f, 0.066f);
    float bridge = sleeve_v2_spot(u - 0.732f - 0.46f * (v - 0.37f), v - 0.37f, 0.039f, 0.134f);
    float nostril = sleeve_v2_spot(u - 0.743f, v - 0.474f - 0.09f * (u - 0.743f), 0.024f, 0.009f);
    float nose = sleeve_v2_spot(u - 0.716f, v - 0.448f, 0.031f, 0.024f);
    float tip = sleeve_v2_spot(u - 0.798f, v - 0.44f, 0.046f, 0.034f);
    float chin = sleeve_v2_spot(u - 0.716f, v - 0.659f, 0.049f, 0.038f);
    float neck = sleeve_v2_spot(u - 0.38f + 0.32f * (v - 0.81f), v - 0.838f, 0.061f, 0.186f);
    float tone = 0.19f * sleeve_v2_spot(u - 0.678f, v - 0.399f, 0.26f, 0.41f) + 0.20f * neck;
    tone += 0.645f * cheek + 0.61f * brow + 0.143f * jaw + 0.19f * chin;
    tone += 0.44f * bridge + 0.74f * tip + 0.28f * nose - 0.53f * nostril;
    return tone + sleeve_v2_eye(u, v, pixel) + sleeve_v2_mouth(u, v);
}

static sleeve_v2_rgb sleeve_v2_nocturne(const sleeve_v2_scene *s, float x, float y) {
    float cs = s->cosine;
    float sn = s->sine;
    float dx = (x - 0.49f - 0.059f * s->shift) * (1 + 0.161f * s->scale);
    float dy = (y - 0.46f - 0.067f * s->lift) * (1 + 0.161f * s->scale);
    float u = 0.5f + cs * dx - sn * dy;
    float v = 0.5f + sn * dx + cs * dy;
    float edge = sleeve_v2_profile(v) - u;
    float curls = sleeve_v2_cloud(s->key + 91, u * 16, v * 17);
    float coil = sleeve_v2_noise(s->key + 21, u * 71 + curls, v * 87);
    float hair = 0.343f + 0.042f * s->scale - sleeve_v2_length((u - 0.294f) * 0.91f, (v - 0.304f) * 0.85f) +
                 0.079f * curls + 0.019f * coil;
    float fringe = sleeve_v2_smooth(0.476f, 0.08f, v) * 0.307f + 0.306f + 0.05f * curls + 0.013f * coil;
    hair = sleeve_v2_min(hair, fringe - u);
    float left = u - 0.292f + sleeve_v2_smooth(0.686f, 0.929f, v) * 0.27f;
    float shape = sleeve_v2_edge(sleeve_v2_min(sleeve_v2_min(edge, left), v - 0.027f - 0.86f * sleeve_v2_sq(u - 0.45f)),
                                 s->pixel);
    sleeve_v2_rgb c =
        sleeve_v2_mix(s->deep, s->secondary, 0.24f + 0.77f * sleeve_v2_spot(u - 0.79f, v - 0.41f, 0.42f, 0.67f));
    if (shape > 0) {
        float tone = sleeve_v2_portrait_light(u, v, s->pixel);
        float sheen = sleeve_v2_smooth(0.011f, 0, edge) * 0.17f * sleeve_v2_smooth(0.783f, 0.26f, v);
        float shadow = sleeve_v2_smooth(0.37f, 0.693f, u) * sleeve_v2_smooth(0.719f, 0.668f, v);
        tone += sheen + shadow * 0.031f;
        sleeve_v2_rgb skin = sleeve_v2_mix(s->deep, s->mid, 2.87f * tone);
        skin = sleeve_v2_mix(skin, s->pale, 1.27f * tone - 0.35f);
        c = sleeve_v2_mix(c, skin, shape);
    }
    if (hair + 0.008f + 0.5f * s->pixel > 0) {
        float strand = sleeve_v2_noise(s->key + 61, 206 * u + 4 * curls, 162 * v + 5 * coil);
        float gloss = sleeve_v2_bell((hair - 0.058f) * 12) * sleeve_v2_smooth(0.73f, 0.16f, v);
        float shine = sleeve_v2_bell((coil + 0.61f * curls + 0.19f * strand - 0.46f) * 5.7f);
        sleeve_v2_rgb mane = sleeve_v2_mix(s->deep, s->mid, gloss * (0.096f + 0.92f * shine + 0.14f * strand));
        c = sleeve_v2_mix(c, mane, sleeve_v2_edge(hair + 0.008f * strand, s->pixel));
    }
    float ear = sleeve_v2_length((u - 0.33f + 0.17f * (v - 0.51f)) * 1.47f, v - 0.512f);
    float helix = sleeve_v2_bell((ear - 0.052f) * 112) * sleeve_v2_smooth(0.365f, 0.28f, u);
    c = sleeve_v2_mix(c, s->mid, 0.61f * helix);
    float ex = dx + 0.163f * cs - 0.065f * sn;
    float ey = dy - 0.163f * sn - 0.065f * cs;
    float hoop = sleeve_v2_abs(sleeve_v2_length(ex * 1.46f, ey - 0.077f) - 0.078f);
    float glint = 0.47f + 0.54f * sleeve_v2_sin(ey * 94 + ex * 35);
    float metal =
        sleeve_v2_edge(0.0032f - hoop, 1.19f * s->pixel) + sleeve_v2_edge(0.008f - sleeve_v2_length(ex, ey), s->pixel);
    return sleeve_v2_mix(c, sleeve_v2_mix(s->mid, s->accent, glint), metal);
}

typedef struct sleeve_v2_breaker {
    float x, y, depth, slope;
} sleeve_v2_breaker;

static sleeve_v2_rgb sleeve_v2_surf(const sleeve_v2_scene *s, float x, float y) {
    static const sleeve_v2_breaker peaks[] = {
        {.x = 0.24f, .y = 0.006f, .depth = 0.115f, .slope = 0.04f},
        {.x = 0.89f, .y = 0.141f, .depth = 0.17f, .slope = -0.11f},
        {.x = 0.072f, .y = 0.214f, .depth = 0.27f, .slope = -0.14f},
        {.x = 0.78f, .y = 0.289f, .depth = 0.24f, .slope = -0.21f},
        {.x = 0.34f, .y = 0.474f, .depth = 0.36f, .slope = 0.036f},
        {.x = 0.79f, .y = 0.875f, .depth = 0.26f, .slope = -0.06f},
    };
    _Static_assert(sizeof peaks / sizeof *peaks == SLEEVE_V2_BREAKERS, "each breaker needs a peak");
    float flow = sleeve_v2_cloud(s->key + 2, x * 9, y * 13);
    float spray = sleeve_v2_cloud(s->key + 514, x * 48, y * 66);
    float salt = sleeve_v2_noise(s->key + 17, x * 405, y * 425);
    float gust = 0.032f * flow + 0.017f * spray + 0.003f * salt;
    float foam = 0;
    float distance = y;
    float dx = x;
    int band = 0;
    for (int i = SLEEVE_V2_BREAKERS - 1; i >= 0; i--) {
        sleeve_v2_breaker wave = peaks[i];
        dx = x - wave.x - (i == 4 ? s->shift : s->tilt) * 0.14f;
        float wind = sleeve_v2_smooth(0, 0.2f, y - wave.y - s->lift * 0.074f);
        dx -= wind * (0.08f + 0.032f * s->scale) + 0.04f * flow;
        float bow = sleeve_v2_length(dx, 0.019f) - 0.019f;
        float arc = 1 - 1 / (1 + bow * (dx < 0 ? 3.9f : 6.1f));
        float crest = wave.y + wave.depth * arc + dx * wave.slope + s->lift * 0.074f;
        float rough = s->column.breakers[i];
        distance = y - crest + rough;
        float edge = distance + gust;
        if (edge > -0.006f || i == 0) {
            band = i;
            break;
        }
        float plumes = sleeve_v2_smooth(-0.064f, 0, edge + 0.026f * (flow + spray) + salt * 0.026f);
        foam = sleeve_v2_max(foam, plumes * sleeve_v2_smooth(0.34f, 0, sleeve_v2_abs(dx)));
    }

    float depth = sleeve_v2_abs(distance);
    float curl = depth * 0.89f + 0.18f * y + flow * 0.027f;
    float streaks = sleeve_v2_cloud(s->key + 29, dx * 14, curl * 51 + 0.44f * flow + 0.34f * spray);
    float threads = sleeve_v2_noise(s->key + 19, x * 30, curl * 138 + 3.1f * flow + streaks * 0.82f);
    float haze = (SLEEVE_V2_BREAKERS - 1 - (float)band) * 0.17f;
    float shine = sleeve_v2_smooth(0.24f, 0, depth) * sleeve_v2_smooth(-0.24f, 0.54f, streaks + 0.31f * threads);
    float face = sleeve_v2_smooth(0.22f, -0.12f, dx);
    float whitecap = 0.015f + 0.041f * face + 0.018f * sleeve_v2_smooth(0.28f, 0, sleeve_v2_abs(dx));
    float froth = sleeve_v2_smooth(whitecap, 0, depth + 0.71f * gust + 0.011f * threads);
    foam = sleeve_v2_max(foam, froth * (0.31f + 0.64f * face + 0.35f * spray + 0.22f * salt + 0.37f * shine));
    sleeve_v2_rgb c = sleeve_v2_mix(s->deep, s->mid, haze * 0.52f + face * 0.26f + 0.46f * shine + 0.34f * streaks);
    c = sleeve_v2_mix(c, s->secondary, haze * haze * 0.64f + 0.21f * shine + 0.31f * sleeve_v2_bell(depth * 23));
    c = sleeve_v2_mix(c, s->accent, 0.21f * haze + face * shine * 0.27f + 0.46f * foam);
    c = sleeve_v2_mix(c, s->pale, foam + 0.29f * sleeve_v2_smooth(0.46f, 0.84f, streaks + 0.37f * threads));
    return sleeve_v2_light(c, 0.96f + 0.094f * salt + 0.18f * flow, 0);
}

static sleeve_v2_rgb sleeve_v2_print(const sleeve_v2_scene *s, float x, float y) {
    float dx = x - 0.5f;
    float dy = y - 0.5f;
    float thread = sleeve_v2_cloud(s->key, 45 * x, 45 * y);
    float fibre = sleeve_v2_noise(s->key + 2, (dx - dy) * 83, (dx + dy) * 260);
    float pulp = sleeve_v2_noise(s->key + 3, x * 431, y * 431);
    float wrinkle = sleeve_v2_cloud(s->key + 7, 10 * dx, 10 * dy);
    float rough = 0.0018f * (thread + fibre + pulp);
    float a = sleeve_v2_length(dx + 0.114f - 0.154f * s->shift, dy + 0.106f + 0.114f * s->lift);
    float b = sleeve_v2_length(dx - 0.235f + 0.328f * s->tilt, dy - 0.342f - 0.098f * s->shift);
    float first = sleeve_v2_edge(0.354f + 0.089f * s->scale + rough - a, s->pixel);
    float second = sleeve_v2_edge(0.379f - 0.137f * s->lift - rough - b, s->pixel);
    float fleck = sleeve_v2_smooth(0.71f, 1.27f, fibre + 0.47f * pulp + 0.29f * thread);
    float wear = sleeve_v2_noise(s->key + 17, (x + y) * 245, (x - y) * 12 + 0.53f * thread);
    float edge = sleeve_v2_smooth(0.19f, 0.68f, sleeve_v2_length(dx, dy));
    sleeve_v2_rgb paper = sleeve_v2_mix(s->pale, s->mid, 0.16f * edge + 0.09f * wrinkle + fleck * 0.27f);
    sleeve_v2_rgb red = sleeve_v2_mix(s->accent, s->secondary, 0.10f + 0.13f * wear + 0.09f * wrinkle);
    sleeve_v2_rgb c = sleeve_v2_mix(paper, red, first);
    if (s->key & 1) {
        float hole = sleeve_v2_edge(0.182f + 0.067f * s->lift + rough - a, s->pixel);
        c = sleeve_v2_mix(c, paper, hole);
    }
    c = sleeve_v2_mix(c, s->deep, second);
    if (s->key & 2) {
        float sun = sleeve_v2_length(dx - 0.289f - 0.083f * s->scale, dy + 0.238f + 0.088f * s->tilt);
        c = sleeve_v2_mix(c, s->secondary, sleeve_v2_edge(0.143f - 0.055f * s->shift - sun + rough, s->pixel));
    }
    float ink = 1 - (1 - first) * (1 - second);
    c = sleeve_v2_mix(c, paper, ink * fleck * 0.16f);
    return sleeve_v2_light(c, 1, 8 * thread + 5 * pulp + 4 * fibre + 3 * wear);
}

static float sleeve_v2_ridge(uint32_t key, float x) {
    return sleeve_v2_cloud(key, x * 15, 33.4f) + 0.23f * sleeve_v2_cloud(key + 31, x * 81, 12.5f);
}

static sleeve_v2_rgb sleeve_v2_rock(const sleeve_v2_scene *s, float dx, float dy, float light, uint32_t key) {
    float run = sleeve_v2_max(dy + 0.044f, 0.02f);
    float stone = sleeve_v2_cloud(key, 13 * dx, 17 * dy);
    float crag = sleeve_v2_cloud(key + 13, 61 * dx, 80 * dy);
    float cut = sleeve_v2_noise(key + 41, dx * 240, dy * 280);
    float ray =
        (dx + 0.011f * stone + 0.0034f * crag + 0.0011f * cut + 0.042f * sleeve_v2_noise(key, dx * 7, dy * 4)) / run;
    float fold = sleeve_v2_cloud(key + 3, ray * 5, dy * 6);
    float stria = sleeve_v2_cloud(key + 23, ray * 28 + 0.42f * stone, dy * 8);
    float face = ray + 0.13f * fold + 0.04f * stria;
    float direct = sleeve_v2_smooth(0.02f, -0.025f, face);
    float shadow = sleeve_v2_smooth(-0.09f, 0.16f, fold + 0.21f * stria);
    float ledge = sleeve_v2_smooth(-0.38f, 0.32f, stone + 0.64f * crag + 0.26f * cut + stria);
    float snow = sleeve_v2_smooth(-0.34f, 0.18f, 0.32f + fold + 0.21f * stria + 0.59f * ledge - 1.21f * dy);
    float glow = sleeve_v2_smooth(0.39f, 0.09f, dy + 0.18f * ray * ray + stone * 0.08f + crag * 0.04f);
    float hot = (0.21f + 0.72f * direct + 0.31f * shadow + stria * 0.35f) * light;
    float value = 0.29f * ledge + 0.27f * shadow + 0.32f * direct + 0.27f * snow + 0.22f * stria;
    sleeve_v2_rgb stone_colour = sleeve_v2_mix(s->deep, s->mid, 0.14f + 1.35f * value);
    stone_colour = sleeve_v2_mix(stone_colour, s->pale, snow * value * 0.44f);
    sleeve_v2_rgb lit = sleeve_v2_mix(s->secondary, s->accent, hot * hot + 0.12f * crag - 0.28f);
    lit = sleeve_v2_mix(lit, s->pale, sleeve_v2_smooth(0.84f, 1.65f, hot) * (0.42f * ledge + 0.61f * snow));
    sleeve_v2_rgb c = sleeve_v2_mix(stone_colour, lit, glow * sleeve_v2_smooth(0.16f, 0.79f, hot) * light);
    return sleeve_v2_light(c, 0.79f + 0.28f * shadow + 0.095f * cut + 0.22f * stria, 0);
}

static sleeve_v2_rgb sleeve_v2_alpine(const sleeve_v2_scene *s, float x, float y) {
    float u = x - 0.59f - 0.12f * s->shift;
    float v = y - 0.194f - 0.078f * s->lift;
    float slope = 0.94f + 0.173f * s->scale;
    float rough = s->column.ridges.centre;
    float centre = v - sleeve_v2_abs(u) * slope - rough * 0.078f * sleeve_v2_smooth(0, 0.16f, sleeve_v2_abs(u));
    float west = v - 0.191f - sleeve_v2_abs(u + 0.42f) * 0.85f - s->column.ridges.west * 0.089f;
    float east = v - 0.127f - sleeve_v2_abs(u - 0.292f) * 1.32f - s->column.ridges.east * 0.061f;
    float front = y - 0.879f + sleeve_v2_abs(x - 0.345f) * 0.51f - 0.054f * s->column.ridges.front;
    float mist = sleeve_v2_cloud(s->key + 414, x * 4, y * 13);
    if (front > 0) {
        float tree = sleeve_v2_noise(s->key + 41, 361 * x, 48 * y);
        float valley = sleeve_v2_smooth(0.38f, 0.02f, front + 0.082f * mist + 0.016f * tree);
        float foothills = sleeve_v2_smooth(0, -0.013f, front - 0.085f + 0.058f * mist + 0.026f * rough);
        return sleeve_v2_mix(s->deep, s->mid, 0.19f * valley * valley + 0.07f * mist + 0.14f * foothills);
    }
    if (centre < 0 && west < 0 && east < 0) {
        float sweep = sleeve_v2_smooth(0.03f, 0.71f, y + 0.096f * mist);
        sleeve_v2_rgb sky = sleeve_v2_mix(s->mid, s->pale, 0.75f * sweep + 0.05f * mist);
        return sleeve_v2_mix(sky, s->secondary, 0.42f * sweep);
    }
    sleeve_v2_rgb c;
    if (east > 0 && u > 0.103f - 0.19f * v + 0.06f * mist) {
        c = sleeve_v2_rock(s, u - 0.292f, v - 0.127f, 0.91f, s->key + 14);
    } else if (west > 0 && centre < 0) {
        c = sleeve_v2_rock(s, u + 0.42f, v - 0.191f, 0.68f, s->key + 31);
    } else {
        c = sleeve_v2_rock(s, u, v, 1, s->key + 3);
    }
    float haze = sleeve_v2_smooth(0.27f, 0.69f, v + 0.09f * mist);
    c = sleeve_v2_mix(c, s->mid, 0.51f * haze);
    return sleeve_v2_mix(c, s->deep, 0.89f * haze);
}

typedef struct sleeve_v2_petal {
    float dx, dy, length, width, curve, light;
} sleeve_v2_petal;

static sleeve_v2_rgb sleeve_v2_paint_petal(const sleeve_v2_scene *s, sleeve_v2_rgb under, sleeve_v2_petal petal,
                                           float x, float y, uint32_t key) {
    float along = (x * petal.dx + y * petal.dy) / petal.length;
    if (along < -0.02f || along > 1.12f) {
        return under;
    }
    float q = y * petal.dx - x * petal.dy;
    q -= along * (1 - 0.52f * along) * petal.curve;
    float ray = q / ((along + 0.164f) * petal.width);
    if (sleeve_v2_abs(ray) > 2.1f) {
        return under;
    }
    float corrugation = sleeve_v2_cloud(key, 4 * ray, along * 3.8f);
    float texture = sleeve_v2_noise(key, ray * 22, along * 6);
    float lace = sleeve_v2_noise(key + 1, ray * 63, along * 21);
    float pleat = sleeve_v2_sin(ray * 13 + corrugation * 3 + along * 2.9f);
    float lip = 0.041f * corrugation + 0.014f * texture + 0.031f * pleat + 0.004f * lace;
    float t = sleeve_v2_clamp(along - lip * along);
    if (t == 1) {
        return under;
    }
    float width = petal.width * (0.24f + 1.47f * t) * 1.59f * sleeve_v2_sqrt(t * (1 - t));
    float edge = width * (1 + 1.3f * lip) - sleeve_v2_abs(q);
    float coverage = sleeve_v2_edge(edge, s->pixel);
    if (coverage <= 0) {
        return under;
    }

    float ribs = sleeve_v2_noise(key + 37, ray * 119 + corrugation * 4, along * 11);
    float velvet = 0.27f * corrugation + 0.08f * texture + 0.031f * lace + 0.046f * ribs;
    float curl = 0.13f * pleat + 0.16f * sleeve_v2_sin(4 * ray + 1.3f * along + corrugation);
    float tone = petal.light * (0.33f + 0.53f * along + velvet + curl);
    float light = sleeve_v2_smooth(0.06f, 0, edge) * (0.28f + 0.28f * corrugation);
    sleeve_v2_rgb c = sleeve_v2_mix(s->deep, s->mid, tone * 1.64f + 0.22f);
    c = sleeve_v2_mix(c, s->accent, 1.51f * tone - 0.57f + 0.13f * light);
    float stigma = sleeve_v2_bell((ray + 0.28f * corrugation) * 2.5f);
    float pollen = stigma * sleeve_v2_smooth(0.48f, 0, t + 0.16f * texture);
    c = sleeve_v2_mix(c, s->secondary, 0.81f * pollen + light * 0.35f);
    c = sleeve_v2_mix(c, s->pale, 1.01f * pollen * pollen);
    float rim = sleeve_v2_smooth(0.006f, 0, edge);
    return sleeve_v2_mix(under, sleeve_v2_light(c, 0.71f + 0.33f * tone + 0.28f * rim, 0), coverage);
}

static sleeve_v2_rgb sleeve_v2_bloom(const sleeve_v2_scene *s, float x, float y) {
    static const sleeve_v2_petal petals[] = {
        {.dx = -0.97f, .dy = 0.24f, .length = 0.37f, .width = 0.14f, .curve = -0.085f, .light = 0.47f},
        {.dx = 0.97f, .dy = 0.24f, .length = 0.34f, .width = 0.12f, .curve = -0.079f, .light = 0.54f},
        {.dx = -0.19f, .dy = -0.98f, .length = 0.546f, .width = 0.186f, .curve = 0.102f, .light = 1.03f},
        {.dx = -0.80f, .dy = -0.60f, .length = 0.526f, .width = 0.218f, .curve = -0.245f, .light = 0.78f},
        {.dx = 0.55f, .dy = -0.835f, .length = 0.559f, .width = 0.231f, .curve = 0.196f, .light = 1.04f},
        {.dx = 0.71f, .dy = 0.71f, .length = 0.433f, .width = 0.205f, .curve = 0.218f, .light = 0.84f},
    };
    float u = x - 0.48f - 0.097f * s->shift;
    float v = y - 0.567f - 0.079f * s->lift;
    float axis = u + v * 0.57f - v * v * 0.45f;
    float stem = sleeve_v2_smooth(0.033f, 0.013f, sleeve_v2_abs(axis)) * sleeve_v2_smooth(0, 0.27f, v);
    float glow = 0.089f * sleeve_v2_bell((u + 0.29f) * 7) * sleeve_v2_smooth(0.22f, 0.97f, y);
    sleeve_v2_rgb c = sleeve_v2_mix(s->deep, s->mid, glow + 0.76f * stem);
    c = sleeve_v2_mix(c, s->pale, sleeve_v2_bell((axis - 0.015f) * 163) * stem * 0.12f);
    float cosine = s->cosine * (1 + 0.16f * s->scale);
    float sine = s->sine * (1 + 0.16f * s->scale);
    float dx = cosine * u - sine * v;
    float dy = sine * u + cosine * v;
    dx += 0.025f * sleeve_v2_cloud(s->key + 923, u * 4.1f, v * 5) + 0.157f * v * v;
    dy += 0.019f * sleeve_v2_cloud(s->key + 723, u * 5, v * 3.9f);
    for (size_t i = 0; i < sizeof petals / sizeof *petals; i++) {
        c = sleeve_v2_paint_petal(s, c, petals[i], dx, dy, s->key + 241 * (uint32_t)i);
    }
    if (dy < 0 && dy > -0.209f && sleeve_v2_abs(dx) < 0.16f) {
        for (int i = -1; i <= 1; i++) {
            float n = (float)i;
            float h = 0.163f - 0.042f * n * n;
            float stem_x = dx + n * dy * 0.49f - dy * dy * 1.3f;
            float tip = sleeve_v2_length(stem_x * 1.78f, dy + h);
            float thread =
                sleeve_v2_edge(0.0028f - sleeve_v2_abs(stem_x), s->pixel) * sleeve_v2_smooth(-h, -h + 0.01f, dy);
            c = sleeve_v2_mix(c, s->pale, thread * 0.76f);
            c = sleeve_v2_mix(c, s->deep, sleeve_v2_edge(0.013f - tip, s->pixel));
            c = sleeve_v2_mix(c, s->pale,
                              sleeve_v2_edge(0.009f - tip, s->pixel) * sleeve_v2_smooth(0.001f, -0.009f, stem_x));
        }
    }
    return c;
}

/* Heights and coastline texture depend on x alone. A short strip shares them without
   any storage proportional to the image size. */
static float sleeve_v2_prepare_column(sleeve_v2_scene *s, int family, float x) {
    if ((family == SLEEVE_V2_NOCTURNE || family == SLEEVE_V2_ALPINE || family == SLEEVE_V2_SURF) && (s->key & 1)) {
        x = 1 - x;
    }
    if (family == SLEEVE_V2_SUNSET) {
        x -= 0.5f + 0.109f * s->shift;
        float hills = sleeve_v2_cloud(s->key + 81, 10 * x, 9.1f) + 0.28f * sleeve_v2_noise(s->key, 52 * x, 4);
        s->column.skyline = (0.024f + 0.015f * hills) * sleeve_v2_smooth(0.07f, 0.4f, sleeve_v2_abs(x));
    } else if (family == SLEEVE_V2_ALPINE) {
        s->column.ridges.centre = sleeve_v2_ridge(s->key + 3, x);
        s->column.ridges.west = sleeve_v2_ridge(s->key + 31, x);
        s->column.ridges.east = sleeve_v2_ridge(s->key + 14, x);
        s->column.ridges.front = sleeve_v2_ridge(s->key + 74, x);
    } else if (family == SLEEVE_V2_SURF) {
        for (uint32_t i = 0; i < SLEEVE_V2_BREAKERS; i++) {
            s->column.breakers[i] = sleeve_v2_noise(s->key + i, x * 12, 2) * 0.016f;
        }
    }
    return x;
}

static sleeve_v2_rgb sleeve_v2_rgb8(sleeve_v2_colour c) {
    return (sleeve_v2_rgb){.r = c.r, .g = c.g, .b = c.b};
}

static uint8_t sleeve_v2_channel(float v) {
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)(v + 0.5f);
}

typedef sleeve_v2_rgb (*sleeve_v2_painter)(const sleeve_v2_scene *, float, float);

int sleeve_v2_render_rows(const sleeve_v2_cover *cover, int width, int height, int row0, int row1, uint8_t *rgba,
                          ptrdiff_t stride) {
    static const sleeve_v2_painter painters[] = {
        [SLEEVE_V2_SUNSET] = sleeve_v2_sunset, [SLEEVE_V2_NOCTURNE] = sleeve_v2_nocturne,
        [SLEEVE_V2_SURF] = sleeve_v2_surf,     [SLEEVE_V2_PRINT] = sleeve_v2_print,
        [SLEEVE_V2_ALPINE] = sleeve_v2_alpine, [SLEEVE_V2_BLOOM] = sleeve_v2_bloom,
    };
    _Static_assert(sizeof painters / sizeof *painters == SLEEVE_V2_FAMILIES, "each family needs a painter");

    if (!cover || !rgba || cover->family <= SLEEVE_V2_AUTO || cover->family >= SLEEVE_V2_FAMILIES || width < 1 ||
        width > 16384 || height < 1 || height > 16384 || row0 < 0 || row1 < row0 || row1 > height || stride < 0 ||
        (uintmax_t)stride < (uintmax_t)width * 4 ||
        (height > 1 && stride > (PTRDIFF_MAX - (ptrdiff_t)width * 4) / (height - 1))) {
        return -1;
    }
    for (int i = 0; i < SLEEVE_V2_ROLES; i++) {
        if (cover->palette[i].a != 255) {
            return -1;
        }
    }
    uint64_t key = sleeve_v2_key(cover->seed);
    uint32_t bits = (uint32_t)key ^ (uint32_t)(key >> 32);
    float sx = 1 / (float)width;
    float sy = 1 / (float)height;
    sleeve_v2_scene scene = {
        .deep = sleeve_v2_rgb8(cover->palette[SLEEVE_V2_DEEP]),
        .mid = sleeve_v2_rgb8(cover->palette[SLEEVE_V2_MID]),
        .pale = sleeve_v2_rgb8(cover->palette[SLEEVE_V2_PALE]),
        .accent = sleeve_v2_rgb8(cover->palette[SLEEVE_V2_ACCENT]),
        .secondary = sleeve_v2_rgb8(cover->palette[SLEEVE_V2_SECONDARY]),
        .key = bits,
        .pixel = 0.5f * (sx + sy),
        .shift = sleeve_v2_choice((uint32_t)key, 1),
        .lift = sleeve_v2_choice((uint32_t)(key >> 32), 2),
        .scale = sleeve_v2_choice(bits, 3),
        .tilt = sleeve_v2_choice(bits, 4),
    };
    float angle = cover->family == SLEEVE_V2_NOCTURNE ? 0.403f + 0.242f * scene.tilt : 0.83f * scene.tilt;
    scene.cosine = sleeve_v2_sin(angle + 1.57079632679f);
    scene.sine = sleeve_v2_sin(angle);
    sleeve_v2_painter paint = painters[cover->family];
    for (int top = row0; top < row1; top += 16) {
        int end = top + 16 < row1 ? top + 16 : row1;
        for (int x = 0; x < width; x++) {
            float u = sleeve_v2_prepare_column(&scene, cover->family, ((float)x + 0.5f) * sx);
            for (int y = top; y < end; y++) {
                uint8_t *pixel = rgba + (ptrdiff_t)y * stride + (ptrdiff_t)x * 4;
                float v = ((float)y + 0.5f) * sy;
                float grain = sleeve_v2_unit(sleeve_v2_hash(sleeve_v2_grid(bits, x, y))) - 0.5f;
                sleeve_v2_rgb c = paint(&scene, u, v);
                c = sleeve_v2_light(c, 1, grain * 6);
                pixel[0] = sleeve_v2_channel(c.r);
                pixel[1] = sleeve_v2_channel(c.g);
                pixel[2] = sleeve_v2_channel(c.b);
                pixel[3] = 255;
            }
        }
    }
    return 0;
}

int sleeve_v2_render(const sleeve_v2_cover *cover, int width, int height, uint8_t *rgba, ptrdiff_t stride) {
    return sleeve_v2_render_rows(cover, width, height, 0, height, rgba, stride);
}

#endif
