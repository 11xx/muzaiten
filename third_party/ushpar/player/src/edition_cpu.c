#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error "edition_cpu.c requires IEEE-compliant floating point without -ffast-math"
#endif

#include "edition_cpu.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const float EC_TAU = 6.28318530717958647692f;
static const float EC_INV_TAU = 0.15915494309189533577f;
static const double EC_TAU_D = 6.28318530717958647692;

enum {
    EC_AURORA_TILE_COLS = 256,
    EC_AURORA_RIBBONS = 4,
    EC_GROOVE_PARAM = 120,
    EC_AURORA_PARAM = 128,
    EC_VINYL_LUT_N = 512,
};

typedef struct ec_rgb {
    float r;
    float g;
    float b;
} ec_rgb;

typedef struct ec_rect {
    float x;
    float y;
    float w;
    float h;
} ec_rect;

typedef struct ec_aurora_params {
    float full_w;
    float full_h;
    float ratio_x;
    float ratio_y;
    float height;
    float twist;
    float light;
    float dust;
    float drive;
    float audio;
    float depth;
    float ph_slow;
    float ph_med;
    float ph_fast;
    float ph_twinkle;
    float orbit_cx;
    float orbit_cy;
    float orbit_rx;
    float orbit_ry;
    float orbit_angle;
    float orbit_intensity;
    float orbit_density;
    float art_cx;
    float art_cy;
    float caption_x[2];
    float caption_y[2];
    float caption_rx;
    float caption_ry;
    float rail_y;
    float footer_y;
    bool has_footer;
    bool portrait;
    ec_rgb dusk;
    ec_rgb warm;
    ec_rgb cool;
    ec_rgb glint;
} ec_aurora_params;

typedef struct ec_ribbon_col {
    float yc;
    float inv_hw;
    float twist_ph;
    float warm_w;
    float amp;
    float fil_fade;
} ec_ribbon_col;

typedef struct ec_aurora_col {
    float xn;
    float vig_x;
    float neb_w;
    float neb_c;
    float dx_art2;
    float caption[2];
    float ends;
    ec_ribbon_col rib[EC_AURORA_RIBBONS];
} ec_aurora_col;

/* Precomputed 1D radial vinyl microgroove profile in sRGB-proportional Q8 units. */
typedef struct ec_vinyl_sample {
    uint16_t gain_q8;
    uint8_t base_add;
    uint8_t rim_add;
} ec_vinyl_sample;

typedef struct ec_groove_params {
    float box_x;
    float box_y;
    float box_w;
    float box_h;
    float sq_x;
    float sq_y;
    float side;
    float inv_side;
    float plat_cx;
    float plat_cy;
    float plat_angle;
    uint32_t grain_x, grain_y;
    float ang_vel;
    float needle_lift;
    float energy;
    float pos;
    float bevel;
    float brushed;
    float groove_def;
    float lamp_gain;
    float wear;
    float global_gain;
    float art_bleed;
    float rough_mul;
    float depth_mul;
    float lx;
    float ly;
    float lz;
    float d1x;
    float d1y;
    float d2x;
    float d2y;
    float vu_l;
    float vu_r;
    float band_energy;
    bool playing;
    ec_rgb warm;
    ec_rgb cool;
    ec_rgb art_avg;
} ec_groove_params;

/* Branchless soft tonemap c/(1+0.5*c) + IEC sRGB Q8.8 table indexed by sqrt(clamp(lin,0,2)). */
static const uint16_t EC_TM_SQRT[513] = {
    0u,     6u,     26u,    58u,    103u,   161u,   232u,   315u,   412u,   521u,   643u,   778u,   926u,   1087u,
    1260u,  1447u,  1646u,  1858u,  2082u,  2320u,  2570u,  2826u,  3079u,  3330u,  3580u,  3827u,  4073u,  4317u,
    4560u,  4801u,  5040u,  5279u,  5516u,  5751u,  5985u,  6218u,  6450u,  6681u,  6911u,  7139u,  7366u,  7593u,
    7818u,  8043u,  8266u,  8488u,  8710u,  8930u,  9150u,  9369u,  9587u,  9804u,  10020u, 10236u, 10451u, 10664u,
    10878u, 11090u, 11302u, 11512u, 11723u, 11932u, 12141u, 12349u, 12556u, 12763u, 12969u, 13174u, 13379u, 13583u,
    13786u, 13989u, 14191u, 14393u, 14594u, 14794u, 14994u, 15193u, 15391u, 15589u, 15786u, 15983u, 16179u, 16375u,
    16570u, 16764u, 16958u, 17152u, 17344u, 17537u, 17729u, 17920u, 18110u, 18301u, 18490u, 18679u, 18868u, 19056u,
    19244u, 19431u, 19617u, 19803u, 19989u, 20174u, 20358u, 20542u, 20726u, 20909u, 21092u, 21274u, 21455u, 21636u,
    21817u, 21997u, 22177u, 22356u, 22535u, 22713u, 22891u, 23068u, 23245u, 23422u, 23598u, 23773u, 23948u, 24123u,
    24297u, 24471u, 24644u, 24817u, 24989u, 25161u, 25332u, 25503u, 25674u, 25844u, 26013u, 26183u, 26351u, 26520u,
    26688u, 26855u, 27022u, 27189u, 27355u, 27521u, 27686u, 27851u, 28015u, 28179u, 28343u, 28506u, 28669u, 28831u,
    28993u, 29155u, 29316u, 29476u, 29637u, 29796u, 29956u, 30115u, 30273u, 30431u, 30589u, 30746u, 30903u, 31060u,
    31216u, 31372u, 31527u, 31682u, 31836u, 31990u, 32144u, 32297u, 32450u, 32602u, 32754u, 32906u, 33057u, 33208u,
    33358u, 33508u, 33658u, 33807u, 33956u, 34104u, 34252u, 34400u, 34547u, 34694u, 34840u, 34986u, 35132u, 35277u,
    35422u, 35567u, 35711u, 35854u, 35998u, 36141u, 36283u, 36425u, 36567u, 36708u, 36849u, 36990u, 37130u, 37270u,
    37410u, 37549u, 37687u, 37826u, 37964u, 38101u, 38238u, 38375u, 38512u, 38648u, 38783u, 38919u, 39053u, 39188u,
    39322u, 39456u, 39589u, 39723u, 39855u, 39988u, 40120u, 40251u, 40382u, 40513u, 40644u, 40774u, 40904u, 41033u,
    41162u, 41291u, 41419u, 41547u, 41675u, 41802u, 41929u, 42055u, 42181u, 42307u, 42433u, 42558u, 42682u, 42807u,
    42931u, 43054u, 43178u, 43301u, 43423u, 43546u, 43667u, 43789u, 43910u, 44031u, 44152u, 44272u, 44392u, 44511u,
    44630u, 44749u, 44867u, 44986u, 45103u, 45221u, 45338u, 45455u, 45571u, 45687u, 45803u, 45918u, 46033u, 46148u,
    46262u, 46376u, 46490u, 46603u, 46716u, 46829u, 46942u, 47054u, 47165u, 47277u, 47388u, 47499u, 47609u, 47719u,
    47829u, 47938u, 48047u, 48156u, 48265u, 48373u, 48481u, 48588u, 48695u, 48802u, 48909u, 49015u, 49121u, 49227u,
    49332u, 49437u, 49541u, 49646u, 49750u, 49854u, 49957u, 50060u, 50163u, 50265u, 50368u, 50470u, 50571u, 50672u,
    50773u, 50874u, 50974u, 51074u, 51174u, 51274u, 51373u, 51472u, 51570u, 51669u, 51766u, 51864u, 51962u, 52059u,
    52155u, 52252u, 52348u, 52444u, 52540u, 52635u, 52730u, 52825u, 52919u, 53013u, 53107u, 53201u, 53294u, 53387u,
    53480u, 53572u, 53665u, 53757u, 53848u, 53939u, 54031u, 54121u, 54212u, 54302u, 54392u, 54482u, 54571u, 54660u,
    54749u, 54838u, 54926u, 55014u, 55102u, 55189u, 55277u, 55363u, 55450u, 55537u, 55623u, 55709u, 55794u, 55880u,
    55965u, 56050u, 56134u, 56219u, 56303u, 56386u, 56470u, 56553u, 56636u, 56719u, 56802u, 56884u, 56966u, 57048u,
    57129u, 57210u, 57291u, 57372u, 57453u, 57533u, 57613u, 57693u, 57772u, 57851u, 57930u, 58009u, 58088u, 58166u,
    58244u, 58322u, 58399u, 58477u, 58554u, 58631u, 58707u, 58784u, 58860u, 58936u, 59011u, 59087u, 59162u, 59237u,
    59312u, 59386u, 59460u, 59534u, 59608u, 59682u, 59755u, 59828u, 59901u, 59974u, 60046u, 60118u, 60190u, 60262u,
    60334u, 60405u, 60476u, 60547u, 60617u, 60688u, 60758u, 60828u, 60898u, 60967u, 61037u, 61106u, 61175u, 61244u,
    61312u, 61380u, 61448u, 61516u, 61584u, 61651u, 61718u, 61785u, 61852u, 61919u, 61985u, 62051u, 62117u, 62183u,
    62249u, 62314u, 62379u, 62444u, 62509u, 62573u, 62638u, 62702u, 62766u, 62830u, 62893u, 62957u, 63020u, 63083u,
    63145u, 63208u, 63270u, 63333u, 63395u, 63456u, 63518u, 63579u, 63641u, 63702u, 63762u, 63823u, 63884u, 63944u,
    64004u, 64064u, 64124u, 64183u, 64243u, 64302u, 64361u, 64419u, 64478u, 64537u, 64595u, 64653u, 64711u, 64768u,
    64826u, 64883u, 64941u, 64998u, 65054u, 65111u, 65168u, 65224u, 65280u,
};

static const uint8_t EC_BAYER4[4][4] = {
    {0u, 128u, 32u, 160u},
    {192u, 64u, 224u, 96u},
    {48u, 176u, 16u, 144u},
    {240u, 112u, 208u, 80u},
};

static const int32_t EC_BAYER8_Q16[4][8] = {
    {0, 32768, 8192, 40960, 0, 32768, 8192, 40960},
    {49152, 16384, 57344, 24576, 49152, 16384, 57344, 24576},
    {12288, 45056, 4096, 36864, 12288, 45056, 4096, 36864},
    {61440, 28672, 53248, 20480, 61440, 28672, 53248, 20480},
};

static inline float ec_finite(float v, float fallback) {
    return isfinite(v) ? v : fallback;
}

static inline float ec_clampf(float v, float lo, float hi) {
    float t = v < lo ? lo : v;
    return t > hi ? hi : t;
}

static inline int ec_clamp_i(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float ec_minf(float a, float b) {
    return a < b ? a : b;
}

static inline float ec_maxf(float a, float b) {
    return a > b ? a : b;
}

static inline float ec_lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static inline float ec_smoothstep(float e0, float e1, float x) {
    if (e1 <= e0) {
        return x >= e1 ? 1.0f : 0.0f;
    }
    float t = ec_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline ec_rgb ec_rgb_lerp(ec_rgb a, ec_rgb b, float t) {
    return (ec_rgb){
        .r = ec_lerpf(a.r, b.r, t),
        .g = ec_lerpf(a.g, b.g, t),
        .b = ec_lerpf(a.b, b.b, t),
    };
}

static inline float ec_srgb_u8_to_lin(uint8_t v) {
    float s = (float)v * (1.0f / 255.0f);
    return s * (s * (s * 0.305306011f + 0.682171111f) + 0.012522878f);
}

static inline uint32_t ec_tm_srgb_q8(float lin) {
    float c = lin < 0.0f ? 0.0f : (lin > 2.0f ? 2.0f : lin);
    return EC_TM_SQRT[(int)(sqrtf(c) * 362.0386720f + 0.5f)];
}

static inline int32_t ec_tm_srgb_q16(float lin) {
    return (int32_t)(ec_tm_srgb_q8(lin) << 8);
}

static inline uint8_t ec_tm_srgb_u8(float lin, uint8_t dither) {
    uint32_t v = (ec_tm_srgb_q8(lin) + (uint32_t)dither) >> 8;
    return (uint8_t)(v > 255u ? 255u : v);
}

static inline uint32_t ec_pack_rgba(uint32_t r, uint32_t g, uint32_t b) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return (r << 24) | (g << 16) | (b << 8) | 0xFFu;
#else
    return r | (g << 8) | (b << 16) | 0xFF000000u;
#endif
}

static inline float ec_fast_cos(float turns) {
    int32_t k = (int32_t)turns;
    float u = turns - (float)k;
    u += (u < 0.0f) ? 1.0f : 0.0f;
    float z = 4.0f * fabsf(u - 0.5f) - 1.0f;
    return z * (1.5f - 0.5f * z * z);
}

static inline float ec_fast_sin(float turns) {
    return ec_fast_cos(turns - 0.25f);
}

static inline float ec_fast_atan2_turns(float y, float x) {
    float ax = fabsf(x), ay = fabsf(y);
    float hi = ax > ay ? ax : ay;
    float lo = ax > ay ? ay : ax;
    if (hi <= 1e-8f) {
        return 0.0f;
    }
    float t = lo / hi;
    float a = t * (0.125f - (t - 1.0f) * (0.0389f + 0.0105f * t));
    if (ay > ax) {
        a = 0.25f - a;
    }
    if (x < 0.0f) {
        a = 0.5f - a;
    }
    if (y < 0.0f) {
        a = 1.0f - a;
    }
    return a;
}

static inline uint32_t ec_hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static inline float ec_hash_u01(uint32_t x) {
    return (float)(ec_hash32(x) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

static inline float ec_wrap_phase(double seconds, double rate_rad_per_sec) {
    double r = fmod(seconds * rate_rad_per_sec, EC_TAU_D);
    if (r < 0.0) {
        r += EC_TAU_D;
    }
    return (float)r;
}

static inline ec_rect ec_read_rect(const gw_uniforms *u, int idx) {
    return (ec_rect){
        .x = ec_finite(u->params[idx][0], 0.0f),
        .y = ec_finite(u->params[idx][1], 0.0f),
        .w = ec_finite(u->params[idx][2], 0.0f),
        .h = ec_finite(u->params[idx][3], 0.0f),
    };
}

static inline bool ec_rect_valid(ec_rect r) {
    return r.w > 0.5f && r.h > 0.5f;
}

/* Leave headroom for rotated extents, flare pads and pixel centers in binary32. */
static bool ec_raster_bounds(float x, float y, float w, float h) {
    return fabsf(x) <= 0x1p22f && fabsf(y) <= 0x1p22f && w <= 0x1p22f && h <= 0x1p22f;
}

static inline bool ec_vec4_zero(const float v[4]) {
    return fabsf(ec_finite(v[0], 0.0f)) <= 1e-6f && fabsf(ec_finite(v[1], 0.0f)) <= 1e-6f &&
           fabsf(ec_finite(v[2], 0.0f)) <= 1e-6f && fabsf(ec_finite(v[3], 0.0f)) <= 1e-6f;
}

static inline ec_rgb ec_read_linear_rgb(const float v[4], ec_rgb fallback) {
    float r = ec_clampf(ec_finite(v[0], 0.0f), 0.0f, 4.0f);
    float g = ec_clampf(ec_finite(v[1], 0.0f), 0.0f, 4.0f);
    float b = ec_clampf(ec_finite(v[2], 0.0f), 0.0f, 4.0f);
    float a = ec_finite(v[3], 0.0f);
    if (r + g + b <= 1e-5f && fabsf(a) <= 1e-5f) {
        return fallback;
    }
    return (ec_rgb){.r = r, .g = g, .b = b};
}

static inline void ec_screen_srgb_px(uint8_t *dst, float add_r, float add_g, float add_b) {
    uint32_t ar = add_r <= 0.0f ? 0u : (add_r >= 255.0f ? 255u : (uint32_t)(add_r + 0.5f));
    uint32_t ag = add_g <= 0.0f ? 0u : (add_g >= 255.0f ? 255u : (uint32_t)(add_g + 0.5f));
    uint32_t ab = add_b <= 0.0f ? 0u : (add_b >= 255.0f ? 255u : (uint32_t)(add_b + 0.5f));
    uint32_t dr = dst[0], dg = dst[1], db = dst[2];
    uint32_t rv = dr + (((255u - dr) * ar + 128u) >> 8);
    uint32_t gv = dg + (((255u - dg) * ag + 128u) >> 8);
    uint32_t bv = db + (((255u - db) * ab + 128u) >> 8);
    uint32_t px = ec_pack_rgba(rv > 255u ? 255u : rv, gv > 255u ? 255u : gv, bv > 255u ? 255u : bv);
    memcpy(dst, &px, 4u);
}

static inline void ec_blend_srgb_px(uint8_t *dst, float r, float g, float b, float alpha) {
    if (alpha <= 0.0f) {
        return;
    }
    uint32_t rv, gv, bv;
    if (alpha >= 1.0f) {
        rv = (uint32_t)ec_clampf(r + 0.5f, 0.0f, 255.0f);
        gv = (uint32_t)ec_clampf(g + 0.5f, 0.0f, 255.0f);
        bv = (uint32_t)ec_clampf(b + 0.5f, 0.0f, 255.0f);
    } else {
        float inv = 1.0f - alpha;
        rv = (uint32_t)ec_clampf((float)dst[0] * inv + r * alpha + 0.5f, 0.0f, 255.0f);
        gv = (uint32_t)ec_clampf((float)dst[1] * inv + g * alpha + 0.5f, 0.0f, 255.0f);
        bv = (uint32_t)ec_clampf((float)dst[2] * inv + b * alpha + 0.5f, 0.0f, 255.0f);
    }
    uint32_t px = ec_pack_rgba(rv, gv, bv);
    memcpy(dst, &px, 4u);
}

static void ec_decode_aurora(int w, int h, const gw_uniforms *u, ec_aurora_params *p) {
    float rx = ec_finite(u->params[GW_BACKDROP_SCALE][0], 0.0f);
    float ry = ec_finite(u->params[GW_BACKDROP_SCALE][1], 0.0f);
    p->ratio_x = rx > 0.01f ? rx : 1.0f;
    p->ratio_y = ry > 0.01f ? ry : 1.0f;
    float sz_w = ec_finite(u->params[GW_SIZE][0], 0.0f);
    float sz_h = ec_finite(u->params[GW_SIZE][1], 0.0f);
    p->full_w = sz_w > 0.5f ? sz_w : (float)w * p->ratio_x;
    p->full_h = sz_h > 0.5f ? sz_h : (float)h * p->ratio_y;
    p->portrait = p->full_w < 1.05f * p->full_h;

    const float *m0 = u->params[EC_AURORA_PARAM + 0];
    bool authored = u->params[129][3] > .5f;
    bool m0_zero = !authored && ec_vec4_zero(m0);
    p->height = m0_zero ? 1.0f : ec_clampf(ec_finite(m0[0], 1.0f), 0.0f, 2.0f);
    p->twist = m0_zero ? 1.0f : ec_clampf(ec_finite(m0[1], 1.0f), 0.0f, 2.0f);
    p->light = m0_zero ? 1.0f : ec_clampf(ec_finite(m0[2], 1.0f), 0.0f, 2.0f);
    p->dust = m0_zero ? 1.0f : ec_clampf(ec_finite(m0[3], 1.0f), 0.0f, 2.0f);

    ec_rgb def_dusk = {.r = 0.008f, .g = 0.005f, .b = 0.024f};
    ec_rgb def_warm = {.r = 0.98f, .g = 0.40f, .b = 0.14f};
    ec_rgb def_cool = {.r = 0.42f, .g = 0.11f, .b = 0.92f};
    ec_rgb def_glint = {.r = 1.00f, .g = 0.86f, .b = 0.68f};
    float acc_p = ec_clampf(ec_finite(u->params[GW_ACCENT][3], 0.0f), 0.0f, 1.0f);
    if (acc_p > 0.05f) {
        ec_rgb acc = {
            .r = ec_clampf(ec_finite(u->params[GW_ACCENT][0], def_warm.r), 0.0f, 1.0f),
            .g = ec_clampf(ec_finite(u->params[GW_ACCENT][1], def_warm.g), 0.0f, 1.0f),
            .b = ec_clampf(ec_finite(u->params[GW_ACCENT][2], def_warm.b), 0.0f, 1.0f),
        };
        def_warm = ec_rgb_lerp(def_warm, acc, 0.35f * acc_p);
    }
    p->dusk = ec_read_linear_rgb(u->params[EC_AURORA_PARAM + 1], def_dusk);
    p->warm = ec_read_linear_rgb(u->params[EC_AURORA_PARAM + 2], def_warm);
    p->cool = ec_read_linear_rgb(u->params[EC_AURORA_PARAM + 3], def_cool);
    p->glint = ec_read_linear_rgb(u->params[EC_AURORA_PARAM + 4], def_glint);

    const float *dyn = u->params[EC_AURORA_PARAM + 5];
    bool reduced = ec_finite(u->params[GW_FLAGS][2], 0.0f) > 0.5f;
    p->drive = ec_clampf(ec_finite(dyn[0], 0.0f), -0.5f, 0.5f);
    p->audio = ec_clampf(ec_finite(dyn[1], 0.0f), 0.0f, 1.0f);
    double phase_s = reduced ? 0.0 : (double)ec_finite(dyn[2], 0.0f);
    if (phase_s == 0.0 && !reduced) {
        phase_s = (double)ec_finite(u->params[GW_SIZE][3], 0.0f);
    }
    p->depth = !authored && ec_vec4_zero(dyn) ? 1.0f : ec_clampf(ec_finite(dyn[3], 1.0f), 0.0f, 2.0f);
    p->ph_slow = ec_wrap_phase(phase_s, 0.17319);
    p->ph_med = ec_wrap_phase(phase_s, 0.28107);
    p->ph_fast = ec_wrap_phase(phase_s, 0.43783);
    p->ph_twinkle = ec_wrap_phase(phase_s, 0.91351);

    const float *orb = u->params[EC_AURORA_PARAM + 6];
    bool orb_def = !authored && fabsf(ec_finite(orb[1], 0.0f)) <= 1e-6f && fabsf(ec_finite(orb[2], 0.0f)) <= 1e-6f &&
                   fabsf(ec_finite(orb[3], 0.0f)) <= 1e-6f;
    p->orbit_angle = ec_finite(orb[0], 0.f) - .83f;
    p->orbit_intensity = orb_def ? 1.0f : ec_clampf(ec_finite(orb[1], 1.0f), 0.0f, 2.0f);
    float rad_mul = orb_def ? 1.0f : ec_clampf(ec_finite(orb[2], 1.0f), 0.1f, 3.0f);
    p->orbit_density = orb_def ? 1.0f : ec_clampf(ec_finite(orb[3], 1.0f), 0.0f, 2.0f);

    ec_rect art = ec_read_rect(u, GW_MAIN_ART);
    ec_rect orect = ec_read_rect(u, EC_AURORA_PARAM + 7);
    float base_cx = p->full_w * 0.5f;
    float base_cy = p->full_h * (p->portrait ? 0.36f : 0.40f);
    float base_r = ec_minf(p->full_w, p->full_h) * (p->portrait ? 0.34f : 0.30f);
    if (ec_rect_valid(art)) {
        p->art_cx = art.x + 0.5f * art.w;
        p->art_cy = art.y + 0.5f * art.h;
        base_cx = p->art_cx;
        base_cy = p->art_cy;
        base_r = 0.72f * ec_maxf(art.w, art.h);
    } else {
        p->art_cx = base_cx;
        p->art_cy = base_cy;
    }
    if (ec_rect_valid(orect)) {
        base_cx = orect.x + 0.5f * orect.w;
        base_cy = orect.y + 0.5f * orect.h;
        float o_side = ec_minf(orect.w, orect.h);
        base_r = (ec_rect_valid(art) && o_side < art.w * 1.12f) ? (0.72f * o_side) : (0.5f * o_side);
    }
    p->orbit_cx = base_cx / p->ratio_x;
    p->orbit_cy = base_cy / p->ratio_y;
    p->orbit_rx = (base_r * rad_mul) / p->ratio_x;
    p->orbit_ry = (base_r * rad_mul) / p->ratio_y;
    if (!ec_raster_bounds(p->orbit_cx, p->orbit_cy, p->orbit_rx, p->orbit_ry)) {
        p->orbit_intensity = 0.0f;
    }

    /* The print and text can move independently. Blend the two fields by
       their strongest contribution so their overlap cannot form a stripe. */
    float dp = ec_maxf(.01f, ec_finite(u->params[GW_SIZE][2], 1));
    p->caption_rx = p->full_w / ec_minf(.44f * p->full_w, dp * 495.f);
    p->caption_ry = p->full_h / (dp * 87.f);
    for (int i = 0; i < 2; i++) {
        ec_rect text = ec_read_rect(u, 138 + i);
        p->caption_x[i] = (text.x + .5f * text.w) / p->full_w;
        p->caption_y[i] = ec_rect_valid(text) ? (text.y + .5f * text.h) / p->full_h : -32.f;
    }
    ec_rect track = ec_read_rect(u, GW_TRACK_BOX);
    p->rail_y = ec_rect_valid(track) ? (track.y + .5f * track.h) / p->full_h : -32.f;
    ec_rect foot = ec_read_rect(u, GW_FOOTER_BOX);
    p->has_footer = ec_rect_valid(foot);
    p->footer_y = foot.y / p->full_h;
}

static void ec_aurora_eval_col(const ec_aurora_params *p, float xn, ec_aurora_col *col) {
    col->xn = xn;
    float vx = (xn - 0.5f) * 2.0f;
    col->vig_x = vx * vx;
    col->ends = ec_smoothstep(.20f, .85f, fabsf(vx));
    for (int i = 0; i < 2; ++i) {
        float d = fabsf(xn - p->caption_x[i]) * p->caption_rx;
        col->caption[i] = 1 - ec_smoothstep(.22f, 1.19f, d);
    }
    float dx_art = xn - (p->art_cx / ec_maxf(p->full_w, 1.0f));
    col->dx_art2 = dx_art * dx_art * 6.5f;

    /* Aspect-normalized wave frequency keeps silk curves graceful in both landscape and portrait. */
    float xf = p->portrait ? 0.62f : 1.0f;
    float h_amp = (p->portrait ? 0.032f : 0.052f) + (p->portrait ? 0.052f : 0.088f) * p->height;
    float tw = 0.45f + 0.75f * p->twist;
    float dr = p->drive * 0.24f;
    float dep = 0.45f + 0.55f * p->depth;
    float aud = 1.0f + 0.20f * p->audio;
    float center_y = p->art_cy / ec_maxf(p->full_h, 1.0f);
    float base_y = ec_clampf(center_y + 0.05f, 0.30f, 0.58f);

    float sx = (xn + dr * 0.35f) * xf;
    float w0 = ec_fast_sin(sx * 0.85f + p->ph_slow * EC_INV_TAU);
    float w1 = ec_fast_sin(sx * (1.15f * (0.78f + 0.22f * tw)) - p->ph_med * EC_INV_TAU + 0.12f);
    float w2 = ec_fast_cos(sx * (1.72f * (0.74f + 0.26f * tw)) + p->ph_fast * EC_INV_TAU - 0.19f);
    float w3 = ec_fast_sin(sx * 1.42f + p->ph_slow * EC_INV_TAU * 1.25f + 0.38f);

    float wing_l = 1.0f / (1.0f + ((xn - 0.22f) * 3.8f) * ((xn - 0.22f) * 3.8f));
    float wing_r = 1.0f / (1.0f + ((xn - 0.78f) * 3.6f) * ((xn - 0.78f) * 3.6f));
    col->neb_c = (0.18f + 0.82f * wing_l + 0.28f * wing_r) * dep;
    col->neb_w = (0.12f + 0.85f * wing_r + 0.38f * (1.0f / (1.0f + vx * vx * 3.6f)));

    float y0 = base_y - 0.05f * dep + 0.07f * (xn - 0.45f) + h_amp * (0.70f * w0 + 0.22f * w2) + dr * 0.10f;
    float hw0 = (0.135f + 0.060f * (0.5f + 0.5f * w1)) * (0.65f + 0.35f * p->height);
    col->rib[0] = (ec_ribbon_col){
        .yc = y0,
        .inv_hw = 1.0f / ec_maxf(hw0, 0.025f),
        .twist_ph = sx * 1.6f * tw + p->ph_slow * EC_INV_TAU,
        .warm_w = ec_clampf(0.14f + 0.42f * xn + 0.16f * w0, 0.0f, 1.0f),
        .amp = 0.24f * p->light * dep * aud,
        .fil_fade = 0.85f,
    };

    float sweep1 = -0.09f * ec_fast_sin(xn * 0.82f * xf + 0.06f) + 0.09f * (xn - 0.48f);
    float y1 = base_y + sweep1 + h_amp * (0.82f * w1 - 0.26f * w2) + dr * 0.20f;
    float pinch1 = 0.52f + 0.48f * ec_fast_cos(sx * 1.60f * tw + 0.32f - p->ph_med * EC_INV_TAU);
    float hw1 = (0.066f + 0.084f * pinch1) * (0.55f + 0.45f * p->height);
    col->rib[1] = (ec_ribbon_col){
        .yc = y1,
        .inv_hw = 1.0f / ec_maxf(hw1, 0.020f),
        .twist_ph = sx * 2.4f * tw - p->ph_med * EC_INV_TAU * 1.3f,
        .warm_w = ec_clampf(0.16f + 0.76f * ec_smoothstep(0.18f, 0.82f, xn + 0.10f * w1), 0.0f, 1.0f),
        .amp = 1.12f * p->light * aud,
        .fil_fade = 1.0f,
    };

    float y2 = base_y + 0.045f - 0.08f * (xn - 0.50f) + h_amp * (-0.65f * w1 + 0.40f * w3) - dr * 0.16f;
    float pinch2 = 0.46f + 0.54f * ec_fast_sin(sx * 1.85f * tw + p->ph_fast * EC_INV_TAU + 0.15f);
    float hw2 = (0.046f + 0.066f * pinch2) * (0.55f + 0.45f * p->height);
    col->rib[2] = (ec_ribbon_col){
        .yc = y2,
        .inv_hw = 1.0f / ec_maxf(hw2, 0.018f),
        .twist_ph = -sx * 2.9f * tw + p->ph_fast * EC_INV_TAU * 1.1f,
        .warm_w = ec_clampf(0.80f - 0.64f * ec_smoothstep(0.10f, 0.86f, xn) + 0.22f * w2, 0.0f, 1.0f),
        .amp = 0.88f * p->light * (0.65f + 0.35f * dep) * aud,
        .fil_fade = 1.0f,
    };

    float y3 = base_y + 0.21f + 0.06f * dep + h_amp * 0.36f * w3 + dr * 0.08f;
    float hw3 = (0.056f + 0.034f * (0.5f + 0.5f * w0)) * (0.60f + 0.40f * p->height);
    col->rib[3] = (ec_ribbon_col){
        .yc = y3,
        .inv_hw = 1.0f / ec_maxf(hw3, 0.022f),
        .twist_ph = sx * 2.0f * tw + p->ph_slow * EC_INV_TAU * 0.8f,
        .warm_w = ec_clampf(0.45f * (1.0f - xn) + 0.20f, 0.0f, 1.0f),
        .amp = 0.28f * p->light * dep,
        .fil_fade = 0.75f,
    };
}

static void ec_aurora_eval_row(const ec_aurora_params *p, const ec_aurora_col *cols, int n_pts, int y, float inv_h,
                               float art_yn, float strand_freq, int32_t *rq, int32_t *gq, int32_t *bq) {
    float yn = ((float)y + 0.5f) * inv_h;
    float vy = (yn - 0.44f) * 2.0f;
    float vig_y = vy * vy * 0.78f;
    float art_dy = yn - art_yn;
    float art_dy2 = art_dy * art_dy * 6.0f;
    float neb_v = 1.0f / (1.0f + (yn - 0.44f) * (yn - 0.44f) * 11.0f);
    float dim = 1.0f;
    if (p->has_footer && yn > p->footer_y) {
        dim = 1.0f - 0.46f * ec_smoothstep(p->footer_y, p->footer_y + 0.14f, yn);
    } else if (yn > 0.74f) {
        dim = 1.0f - 0.28f * ec_smoothstep(0.74f, 1.0f, yn);
    }
    float safe = 1 - ec_smoothstep(.0f, .164f, yn);
    float rail = 1 - ec_smoothstep(.08f, 1.41f, fabsf(yn - p->rail_y) * p->caption_ry);
    float top = 1 - ec_smoothstep(.06f, 1.57f, fabsf(yn - p->caption_y[0]) * p->caption_ry);
    float bottom = 1 - ec_smoothstep(.06f, 1.57f, fabsf(yn - p->caption_y[1]) * p->caption_ry);
    float sky_grad = 0.47f + 0.47f * (1.0f - yn);
    float dusk_r = p->dusk.r * sky_grad, dusk_g = p->dusk.g * sky_grad, dusk_b = p->dusk.b * sky_grad;
    float neb_c_s = 0.036f * neb_v * p->light;
    float neb_w_s = 0.020f * neb_v * p->light;
    float halo_s = 0.095f * p->light;
    float dc_r = p->warm.r - p->cool.r, dc_g = p->warm.g - p->cool.g, dc_b = p->warm.b - p->cool.b;

    for (int i = 0; i < n_pts; ++i) {
        const ec_aurora_col *col = &cols[i];
        float vig = ec_clampf(1.0f - 0.52f * (col->vig_x * 0.65f + vig_y), 0.18f, 1.0f);
        float r = dusk_r * vig, g = dusk_g * vig, b = dusk_b * vig;

        float hd = 1.0f + (col->dx_art2 + art_dy2) * 1.9f;
        float halo2 = (hd < 8.0f) ? (1.0f / (hd * hd)) : 0.0f;
        float c_neb = col->neb_c * neb_c_s;
        float w_neb = col->neb_w * neb_w_s + halo2 * halo_s;
        r += p->cool.r * c_neb + p->warm.r * w_neb;
        g += p->cool.g * c_neb + p->warm.g * w_neb;
        b += p->cool.b * c_neb + p->warm.b * w_neb;

        for (int k = 0; k < EC_AURORA_RIBBONS; ++k) {
            const ec_ribbon_col *rb = &col->rib[k];
            float s = (yn - rb->yc) * rb->inv_hw;
            float as = fabsf(s);
            if (as >= 1.18f) {
                continue;
            }
            float u = 1.0f - ec_minf(as, 1.0f);
            float body = u * u * (2.0f - u);
            float rim_u = ec_maxf(0.0f, 1.0f - fabsf(as - 0.68f) * 2.4f);
            float rim = rim_u * rim_u * (3.0f - 2.0f * rim_u);
            float sheen_env = body * 0.48f + rim * 0.46f;

            float arc_s = s + 0.14f * s * s * s;
            float cw = ec_fast_cos(arc_s * strand_freq + rb->twist_ph);
            float f1 = 0.5f + 0.5f * cw;
            float fil = (f1 * f1 * 0.72f + cw * cw * 0.28f) * rb->fil_fade;
            float density = rb->amp * sheen_env * (0.58f + 0.54f * fil);

            float wm = ec_smoothstep(.14f, .86f, rb->warm_w + .24f * s);
            float hot = rim * (0.38f + 0.62f * fil) * rb->amp * (k == 1 || k == 2 ? 0.54f : 0.12f);

            r += (p->cool.r + dc_r * wm) * density + p->glint.r * hot;
            g += (p->cool.g + dc_g * wm) * density + p->glint.g * hot;
            b += (p->cool.b + dc_b * wm) * density + p->glint.b * hot;
        }
        float text = ec_maxf(top * col->caption[0], bottom * col->caption[1]);
        float shade = ec_maxf(.968f * text, col->ends * ec_maxf(.91f * safe, .78f * rail));
        float gain = dim * (1 - shade) * (1 - .71f * ec_smoothstep(.37f, .58f, yn));
        rq[i] = ec_tm_srgb_q16(r * gain);
        gq[i] = ec_tm_srgb_q16(g * gain);
        bq[i] = ec_tm_srgb_q16(b * gain);
    }
}

static void ec_aurora_emit_row(uint8_t *row, int x, int y, int step_x, int n_full, int tail, const int32_t *rq,
                               const int32_t *gq, const int32_t *bq) {
    const int32_t *brow = EC_BAYER8_Q16[y & 3];
    uint8_t *dst = row + (size_t)x * 4u;

    if (step_x == 8) {
        for (int i = 0; i < n_full; ++i, dst += 32) {
            int32_t r0 = rq[i], g0 = gq[i], b0 = bq[i];
            int32_t dr = (rq[i + 1] - r0) >> 3;
            int32_t dg = (gq[i + 1] - g0) >> 3;
            int32_t db = (bq[i + 1] - b0) >> 3;
            uint32_t px[8];
            for (int k = 0; k < 8; ++k) {
                int32_t d = brow[k];
                px[k] = ec_pack_rgba((uint32_t)(r0 + k * dr + d) >> 16, (uint32_t)(g0 + k * dg + d) >> 16,
                                     (uint32_t)(b0 + k * db + d) >> 16);
            }
            memcpy(dst, px, sizeof(px));
        }
    } else {
        for (int i = 0; i < n_full; ++i, dst += 4) {
            int32_t d = brow[(x + i) & 7];
            uint32_t px =
                ec_pack_rgba((uint32_t)(rq[i] + d) >> 16, (uint32_t)(gq[i] + d) >> 16, (uint32_t)(bq[i] + d) >> 16);
            memcpy(dst, &px, 4u);
        }
    }
    if (tail > 0) {
        int32_t r0 = rq[n_full], g0 = gq[n_full], b0 = bq[n_full];
        int32_t dr = (rq[n_full + 1] - r0) / tail;
        int32_t dg = (gq[n_full + 1] - g0) / tail;
        int32_t db = (bq[n_full + 1] - b0) / tail;
        int x_base = x + n_full * step_x;
        for (int k = 0; k < tail; ++k, dst += 4) {
            int32_t d = brow[(x_base + k) & 7];
            uint32_t px = ec_pack_rgba((uint32_t)(r0 + k * dr + d) >> 16, (uint32_t)(g0 + k * dg + d) >> 16,
                                       (uint32_t)(b0 + k * db + d) >> 16);
            memcpy(dst, &px, 4u);
        }
    }
}

/* 8x4 coarse grid with bilinear Q8.16 emission keeps steep silk curves smooth and fast. */
static void ec_aurora_sky_pass(int w, int h, const ec_aurora_params *p, uint8_t *out) {
    int step_x = (w >= 64) ? 8 : 1;
    int step_y = (h >= 64) ? 4 : 1;
    float inv_w = p->ratio_x / ec_maxf(p->full_w, 1.0f);
    float inv_h = p->ratio_y / ec_maxf(p->full_h, 1.0f);
    float art_yn = p->art_cy / ec_maxf(p->full_h, 1.0f);
    float strand_freq = (p->portrait ? 1.85f : 2.35f) + 1.15f * p->twist;

    for (int x = 0; x < w;) {
        int rem = w - x;
        int n_full = rem / step_x;
        if (n_full > EC_AURORA_TILE_COLS) {
            n_full = EC_AURORA_TILE_COLS;
        }
        int tail = (n_full < EC_AURORA_TILE_COLS) ? (rem - n_full * step_x) : 0;
        int n_pts = n_full + (tail > 0 ? 1 : 0) + 1;
        if (step_x == 1) {
            n_pts = n_full;
            tail = 0;
        }

        ec_aurora_col cols[EC_AURORA_TILE_COLS + 2];
        for (int i = 0; i < n_pts; ++i) {
            int xi = (i <= n_full) ? (x + i * step_x) : (x + n_full * step_x + tail);
            ec_aurora_eval_col(p, ((float)xi + 0.5f) * inv_w, &cols[i]);
        }
        if (step_x > 1 && n_pts >= 3) {
            for (int i = 1; i + 1 < n_pts; ++i) {
                for (int k = 0; k < EC_AURORA_RIBBONS; ++k) {
                    float slope = fabsf(cols[i + 1].rib[k].yc - cols[i - 1].rib[k].yc) * cols[i].rib[k].inv_hw;
                    cols[i].rib[k].fil_fade *= ec_clampf(1.25f - slope * 1.45f, 0.20f, 1.0f);
                }
            }
        }

        int32_t rb_a[EC_AURORA_TILE_COLS + 2], gb_a[EC_AURORA_TILE_COLS + 2], bb_a[EC_AURORA_TILE_COLS + 2];
        int32_t rb_b[EC_AURORA_TILE_COLS + 2], gb_b[EC_AURORA_TILE_COLS + 2], bb_b[EC_AURORA_TILE_COLS + 2];
        int32_t rm[EC_AURORA_TILE_COLS + 2], gm[EC_AURORA_TILE_COLS + 2], bm[EC_AURORA_TILE_COLS + 2];

        if (step_y == 1) {
            for (int y = 0; y < h; ++y) {
                ec_aurora_eval_row(p, cols, n_pts, y, inv_h, art_yn, strand_freq, rb_a, gb_a, bb_a);
                ec_aurora_emit_row(out + (size_t)y * (size_t)w * 4u, x, y, step_x, n_full, tail, rb_a, gb_a, bb_a);
            }
        } else {
            int32_t *rq0 = rb_a, *gq0 = gb_a, *bq0 = bb_a;
            int32_t *rq1 = rb_b, *gq1 = gb_b, *bq1 = bb_b;
            ec_aurora_eval_row(p, cols, n_pts, 0, inv_h, art_yn, strand_freq, rq0, gq0, bq0);
            ec_aurora_emit_row(out, x, 0, step_x, n_full, tail, rq0, gq0, bq0);

            int y = 0;
            while (y < h - 1) {
                int y_next = y + step_y;
                if (y_next >= h) {
                    y_next = h - 1;
                }
                int span = y_next - y;
                ec_aurora_eval_row(p, cols, n_pts, y_next, inv_h, art_yn, strand_freq, rq1, gq1, bq1);
                for (int dy = 1; dy < span; ++dy) {
                    if (span == 4) {
                        int32_t w0 = 4 - dy, w1 = dy;
                        for (int i = 0; i < n_pts; ++i) {
                            rm[i] = (rq0[i] * w0 + rq1[i] * w1) >> 2;
                            gm[i] = (gq0[i] * w0 + gq1[i] * w1) >> 2;
                            bm[i] = (bq0[i] * w0 + bq1[i] * w1) >> 2;
                        }
                    } else {
                        for (int i = 0; i < n_pts; ++i) {
                            rm[i] = rq0[i] + ((rq1[i] - rq0[i]) * dy) / span;
                            gm[i] = gq0[i] + ((gq1[i] - gq0[i]) * dy) / span;
                            bm[i] = bq0[i] + ((bq1[i] - bq0[i]) * dy) / span;
                        }
                    }
                    ec_aurora_emit_row(out + (size_t)(y + dy) * (size_t)w * 4u, x, y + dy, step_x, n_full, tail, rm, gm,
                                       bm);
                }
                ec_aurora_emit_row(out + (size_t)y_next * (size_t)w * 4u, x, y_next, step_x, n_full, tail, rq1, gq1,
                                   bq1);
                int32_t *tr = rq0, *tg = gq0, *tb = bq0;
                rq0 = rq1;
                gq0 = gq1;
                bq0 = bq1;
                rq1 = tr;
                gq1 = tg;
                bq1 = tb;
                y = y_next;
            }
        }
        x += n_full * step_x + tail;
    }
}

static void ec_stamp_flare(int w, int h, float fx, float fy, float rad, float r, float g, float b, float gr, float gg,
                           float gb, uint8_t *out) {
    int pad = (int)ceilf(rad);
    int ix0 = ec_clamp_i((int)floorf(fx) - pad, 0, w);
    int ix1 = ec_clamp_i((int)ceilf(fx) + pad, 0, w);
    int iy0 = ec_clamp_i((int)floorf(fy) - pad, 0, h);
    int iy1 = ec_clamp_i((int)ceilf(fy) + pad, 0, h);
    float inv_r = 1.0f / ec_maxf(rad, 1.0f);
    for (int y = iy0; y < iy1; ++y) {
        float dy = ((float)y + 0.5f - fy) * inv_r;
        float dy2 = dy * dy;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ix0; x < ix1; ++x) {
            float dx = ((float)x + 0.5f - fx) * inv_r;
            float d2 = dx * dx + dy2;
            if (d2 >= 1.0f) {
                continue;
            }
            float u = 1.0f - sqrtf(d2);
            float u2 = u * u;
            float halo = u2 * u * 0.55f;
            float core = u2 * u2 * u2 * 1.15f;
            ec_screen_srgb_px(row + (size_t)x * 4u, r * halo + gr * core, g * halo + gg * core, b * halo + gb * core);
        }
    }
}

/* The broad folds are filtered in the sky grid. Deposit the fine warp
 * directly at output resolution, preserving fractional coverage on motion. */
static void ec_weave(int w, int h, const ec_aurora_params *p, uint8_t *out) {
    float pitch = ec_minf(w / 900.f, h / 550.f);
    if (pitch < .3f || p->light < .01f) {
        return;
    }
    float flux = ec_clampf(pitch * .66f, .1f, 1.15f);
    for (int x = 0; x < w; ++x) {
        float u = (x + .5f) / w;
        ec_aurora_col c;
        ec_aurora_eval_col(p, u, &c);
        for (int k = 0; k < 3; k++) {
            const ec_ribbon_col *rib = &c.rib[k];
            float tint = ec_smoothstep(.1f, .8f, rib->warm_w);
            ec_rgb dye = ec_rgb_lerp(p->cool, p->warm, tint);
            dye = ec_rgb_lerp(dye, p->glint, .28f);
            float phase = rib->twist_ph;
            for (int j = 0; j < 16; ++j) {
                float a = (j + .5f) * .0625f;
                float pol = ec_fast_sin(.16f + .64f * phase + a * 2.4f);
                float depth = 1 - 2 * a;
                float v = rib->yc + (depth * .82f + .045f * pol) / rib->inv_hw;
                float sy = v * h - .5f;
                if (!(sy >= 0 && sy < (float)(h - 1))) {
                    continue;
                }
                float mid =
                    ec_maxf(c.caption[0] * (1 - ec_smoothstep(0, 1.6f, fabsf(v - p->caption_y[0]) * p->caption_ry)),
                            c.caption[1] * (1 - ec_smoothstep(0, 1.6f, fabsf(v - p->caption_y[1]) * p->caption_ry)));
                float zone = (1 - mid) * ec_smoothstep(.04f, .18f, v) * (1 - ec_smoothstep(.45f, .64f, v));
                float shine = .5f + .5f * ec_fast_cos(phase + a * 2);
                float flash = j == 1 || j == 14 ? 100.f : 6.f + 28.f * shine * shine;
                float energy = rib->amp * zone * flux * flash;
                int row = (int)sy;
                float b = (sy - row) * energy;
                uint8_t *px = out + 4u * ((size_t)row * w + x);
                ec_screen_srgb_px(px, (energy - b) * dye.r, (energy - b) * dye.g, (energy - b) * dye.b);
                ec_screen_srgb_px(px + (size_t)w * 4, b * dye.r, b * dye.g, b * dye.b);
            }
        }
    }
}

static void ec_aurora_orbit_pass(int w, int h, const ec_aurora_params *p, uint8_t *out) {
    float gain = p->orbit_intensity * (0.35f + 0.65f * p->light);
    float radius = 0.5f * (p->orbit_rx + p->orbit_ry);
    if (gain <= 0.004f || radius < 2.5f) {
        return;
    }
    float inv_rx = 1.0f / ec_maxf(p->orbit_rx, 1.0f);
    float inv_ry = 1.0f / ec_maxf(p->orbit_ry, 1.0f);
    float pad_n = ec_maxf(0.070f, 9.0f / radius);
    float inv_pad = 1.0f / pad_n;
    float outer_ry = p->orbit_ry * (1.0f + pad_n);
    float inner_ry = ec_maxf(0.0f, p->orbit_ry * (1.0f - pad_n));
    float outer_rx = p->orbit_rx * (1.0f + pad_n);
    float inner_rx = ec_maxf(0.0f, p->orbit_rx * (1.0f - pad_n));

    int iy0 = ec_clamp_i((int)floorf(p->orbit_cy - outer_ry), 0, h);
    int iy1 = ec_clamp_i((int)ceilf(p->orbit_cy + outer_ry), 0, h);

    float c1 = cosf(p->orbit_angle), s1 = sinf(p->orbit_angle);
    float c2 = cosf(p->orbit_angle + 2.52f), s2 = sinf(p->orbit_angle + 2.52f);
    float c3 = cosf(p->orbit_angle + 4.38f), s3 = sinf(p->orbit_angle + 4.38f);
    float core_w = ec_maxf(0.014f, 3.0f / radius);
    float inv_core = 1.0f / core_w;
    float inv_sub = 1.0f / ec_maxf(0.010f, 2.0f / radius);
    float dens = p->orbit_density;
    float r2_lo = (1.0f - pad_n) * (1.0f - pad_n);
    float r2_hi = (1.0f + pad_n) * (1.0f + pad_n);

    float wr = sqrtf(ec_clampf(p->warm.r, 0.0f, 1.0f)) * 250.0f * gain;
    float wg = sqrtf(ec_clampf(p->warm.g, 0.0f, 1.0f)) * 250.0f * gain;
    float wb = sqrtf(ec_clampf(p->warm.b, 0.0f, 1.0f)) * 250.0f * gain;
    float cr = sqrtf(ec_clampf(p->cool.r, 0.0f, 1.0f)) * 240.0f * gain;
    float cg = sqrtf(ec_clampf(p->cool.g, 0.0f, 1.0f)) * 240.0f * gain;
    float cb = sqrtf(ec_clampf(p->cool.b, 0.0f, 1.0f)) * 240.0f * gain;
    float gr = sqrtf(ec_clampf(p->glint.r, 0.0f, 1.0f)) * 255.0f * gain;
    float gg = sqrtf(ec_clampf(p->glint.g, 0.0f, 1.0f)) * 255.0f * gain;
    float gb = sqrtf(ec_clampf(p->glint.b, 0.0f, 1.0f)) * 255.0f * gain;
    float dcr = wr - cr, dcg = wg - cg, dcb = wb - cb;

    for (int y = iy0; y < iy1; ++y) {
        float dy = ((float)y + 0.5f) - p->orbit_cy;
        float yn_o = dy / ec_maxf(outer_ry, 1.0f);
        if (fabsf(yn_o) >= 1.0f) {
            continue;
        }
        float x_out = outer_rx * sqrtf(1.0f - yn_o * yn_o);
        float yn_i = inner_ry > 1.0f ? (dy / inner_ry) : 2.0f;
        float x_in = fabsf(yn_i) < 1.0f ? (inner_rx * sqrtf(1.0f - yn_i * yn_i)) : 0.0f;

        int segs[2][2];
        int n_seg = 1;
        if (x_in > 1.0f) {
            segs[0][0] = ec_clamp_i((int)floorf(p->orbit_cx - x_out), 0, w);
            segs[0][1] = ec_clamp_i((int)ceilf(p->orbit_cx - x_in), 0, w);
            segs[1][0] = ec_clamp_i((int)floorf(p->orbit_cx + x_in), 0, w);
            segs[1][1] = ec_clamp_i((int)ceilf(p->orbit_cx + x_out), 0, w);
            n_seg = 2;
        } else {
            segs[0][0] = ec_clamp_i((int)floorf(p->orbit_cx - x_out), 0, w);
            segs[0][1] = ec_clamp_i((int)ceilf(p->orbit_cx + x_out), 0, w);
        }

        float ny = dy * inv_ry;
        float orbit = 1 - ec_smoothstep(.52f, .87f, ny);
        float ny2 = ny * ny;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int s = 0; s < n_seg; ++s) {
            int x0 = segs[s][0], x1 = segs[s][1];
            float nx = (((float)x0 + 0.5f) - p->orbit_cx) * inv_rx;
            for (int x = x0; x < x1; ++x, nx += inv_rx) {
                float r2 = nx * nx + ny2;
                if (r2 < r2_lo || r2 > r2_hi) {
                    continue;
                }
                float r = 0.5f * (1.0f + r2);
                float adr = fabsf(r - 1.0f);
                float hu = 1.0f - adr * inv_pad;
                float halo = hu * hu * hu;
                bool in_sub = (dens > 0.01f && adr > 0.040f && adr < 0.060f);
                if (adr >= core_w && halo < 0.065f && !in_sub) {
                    continue;
                }

                float inv_r = 2.0f - r;
                float ux = nx * inv_r, uy = ny * inv_r;
                float dot1 = ux * c1 + uy * s1;
                float crs1 = -ux * s1 + uy * c1;
                float tail1 = (crs1 < 0.0f && dot1 > -0.25f) ? (0.25f + dot1) : 0.0f;
                if (tail1 > 1.0f) {
                    tail1 = 1.0f;
                }
                tail1 *= tail1;

                float ring_e = halo * (0.30f + 0.16f * tail1);
                float hot_e = 0.0f;
                float arc3 = 0.0f;
                if (adr < core_w) {
                    float dot3 = ux * c3 + uy * s3;
                    arc3 = dot3 > 0.0f ? dot3 * dot3 * dot3 : 0.0f;
                    float cu = 1.0f - adr * inv_core;
                    float core = cu * cu * cu;
                    ring_e += core * (0.68f + 0.55f * tail1 + 0.42f * arc3);
                    hot_e = core * core * (0.42f + 0.52f * tail1 + 0.36f * arc3);
                } else if (in_sub) {
                    float si = ec_maxf(0.0f, 1.0f - fabsf(r - 0.948f) * inv_sub);
                    float so = ec_maxf(0.0f, 1.0f - fabsf(r - 1.048f) * inv_sub);
                    float tick = 0.55f + 0.45f * ((ux * ux - uy * uy) * (2.0f * ux * uy));
                    ring_e += (si * si * (0.28f + 0.24f * tick) + so * so * 0.16f) * dens;
                }
                ring_e *= orbit;
                hot_e *= orbit;
                if (ring_e + hot_e < 0.015f) {
                    continue;
                }
                float warm_m = ec_clampf(0.28f + 0.60f * ec_maxf(0.0f, dot1) + 0.52f * arc3, 0.0f, 1.0f);
                ec_screen_srgb_px(row + (size_t)x * 4u, (cr + dcr * warm_m) * ring_e + gr * hot_e,
                                  (cg + dcg * warm_m) * ring_e + gg * hot_e, (cb + dcb * warm_m) * ring_e + gb * hot_e);
            }
        }
    }

    float f_rad = ec_maxf(14.0f, radius * 0.17f);
    float g1 = 1 - ec_smoothstep(.52f, .87f, s1), g2 = 1 - ec_smoothstep(.52f, .87f, s2);
    ec_stamp_flare(w, h, p->orbit_cx + c1 * p->orbit_rx, p->orbit_cy + s1 * p->orbit_ry, f_rad, wr * g1, wg * g1,
                   wb * g1, gr * g1, gg * g1, gb * g1, out);
    ec_stamp_flare(w, h, p->orbit_cx + c2 * p->orbit_rx, p->orbit_cy + s2 * p->orbit_ry, f_rad * .78f, cr * g2, cg * g2,
                   cb * g2, gr * g2, gg * g2, gb * g2, out);
}

static void ec_stamp_star(int w, int h, float sx, float sy, float rad, float r, float g, float b, bool cross,
                          uint8_t *out) {
    int pad = (int)ceilf(rad * (cross ? 2.6f : 1.5f));
    if (pad < 1) {
        pad = 1;
    }
    int ix0 = ec_clamp_i((int)floorf(sx) - pad, 0, w);
    int ix1 = ec_clamp_i((int)ceilf(sx) + pad, 0, w);
    int iy0 = ec_clamp_i((int)floorf(sy) - pad, 0, h);
    int iy1 = ec_clamp_i((int)ceilf(sy) + pad, 0, h);
    float inv_r2 = 1.0f / ec_maxf(rad * rad, 0.25f);
    for (int y = iy0; y < iy1; ++y) {
        float dy = ((float)y + 0.5f) - sy;
        float dy2 = dy * dy;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ix0; x < ix1; ++x) {
            float dx = ((float)x + 0.5f) - sx;
            float d2 = dx * dx + dy2;
            float e = 1.0f / (1.0f + d2 * inv_r2 * 3.5f);
            e *= e;
            if (cross) {
                float ax = 1.0f / (1.0f + dy2 * 4.2f + dx * dx * inv_r2 * 0.42f);
                float ay = 1.0f / (1.0f + dx * dx * 4.2f + dy2 * inv_r2 * 0.42f);
                e += 0.48f * (ax * ax + ay * ay);
            }
            if (e > 0.015f) {
                ec_screen_srgb_px(row + (size_t)x * 4u, r * e, g * e, b * e);
            }
        }
    }
}

static void ec_aurora_stars_pass(int w, int h, const ec_aurora_params *p, uint8_t *out) {
    float dust_gain = p->dust * (0.28f + 0.72f * p->light);
    if (dust_gain <= 0.005f || w < 2 || h < 2) {
        return;
    }
    float fw = (float)w, fh = (float)h;
    float px_scale = ec_clampf(ec_minf(fw, fh) / 1080.0f, 0.35f, 2.5f);

    float wr = sqrtf(ec_clampf(p->warm.r, 0.0f, 1.0f)) * 255.0f;
    float wg = sqrtf(ec_clampf(p->warm.g, 0.0f, 1.0f)) * 255.0f;
    float wb = sqrtf(ec_clampf(p->warm.b, 0.0f, 1.0f)) * 255.0f;
    float cr = sqrtf(ec_clampf(p->cool.r, 0.0f, 1.0f)) * 255.0f;
    float cg = sqrtf(ec_clampf(p->cool.g, 0.0f, 1.0f)) * 255.0f;
    float cb = sqrtf(ec_clampf(p->cool.b, 0.0f, 1.0f)) * 255.0f;
    float gr = sqrtf(ec_clampf(p->glint.r, 0.0f, 1.0f)) * 255.0f;
    float gg = sqrtf(ec_clampf(p->glint.g, 0.0f, 1.0f)) * 255.0f;
    float gb = sqrtf(ec_clampf(p->glint.b, 0.0f, 1.0f)) * 255.0f;

    int n_stars = (int)(160.0f * ec_clampf(p->dust, 0.0f, 1.8f));
    for (int i = 0; i < n_stars; ++i) {
        uint32_t seed = (uint32_t)i * 7919u + 131u;
        float sx = ec_hash_u01(seed + 1u) * fw;
        float sy = ec_hash_u01(seed + 2u) * fh;
        float size_u = ec_hash_u01(seed + 3u);
        float twk = 0.68f + 0.32f * ec_fast_sin(ec_hash_u01(seed + 4u) + p->ph_twinkle * EC_INV_TAU * (0.7f + size_u));
        float lum = (0.28f + 0.85f * size_u * size_u) * dust_gain * twk;
        bool hero = size_u > 0.88f;
        float rad = (hero ? 2.2f : (0.80f + 0.95f * size_u)) * px_scale;
        float tint_u = ec_hash_u01(seed + 5u);
        ec_stamp_star(w, h, sx, sy, rad, ec_lerpf(gr, tint_u > 0.5f ? wr : cr, 0.32f) * lum,
                      ec_lerpf(gg, tint_u > 0.5f ? wg : cg, 0.32f) * lum,
                      ec_lerpf(gb, tint_u > 0.5f ? wb : cb, 0.32f) * lum, hero, out);
    }

    int n_dust = (int)(1320.0f * ec_clampf(p->dust, 0.0f, 1.8f));
    for (int i = 0; i < n_dust; ++i) {
        uint32_t seed = (uint32_t)i * 6271u + 9103u;
        float xn = ec_hash_u01(seed + 1u);
        float spread = (ec_hash_u01(seed + 2u) - 0.5f) * 1.83f;
        ec_aurora_col col;
        ec_aurora_eval_col(p, xn, &col);
        const ec_ribbon_col *rb = &col.rib[(i & 1) ? 1 : 2];
        float yn = rb->yc + spread * (1.0f / rb->inv_hw) * 1.2f;
        if (yn < 0.0f || yn > 1.0f) {
            continue;
        }
        float twk = 0.58f + 0.42f * ec_fast_cos(ec_hash_u01(seed + 3u) + p->ph_twinkle * EC_INV_TAU * 1.3f);
        float lum = (0.38f + 0.82f * ec_hash_u01(seed + 4u)) * dust_gain * twk * (0.88f + 0.28f * p->audio);
        float rad = (1.01f + 1.16f * ec_hash_u01(seed + 5u)) * px_scale;
        float wm = rb->warm_w;
        ec_stamp_star(w, h, xn * fw, yn * fh, rad, (ec_lerpf(cr, wr, wm) * 0.50f + gr * 0.55f) * lum,
                      (ec_lerpf(cg, wg, wm) * 0.50f + gg * 0.55f) * lum,
                      (ec_lerpf(cb, wb, wm) * 0.50f + gb * 0.55f) * lum, false, out);
    }

    int n_orb = (int)(90.0f * ec_clampf(p->dust * p->orbit_density * p->orbit_intensity, 0.0f, 2.0f));
    for (int i = 0; i < n_orb; ++i) {
        uint32_t seed = (uint32_t)i * 4999u + 31337u;
        float ang = ec_hash_u01(seed + 1u) * EC_TAU + p->orbit_angle * 0.35f;
        float rr = 0.86f + 0.30f * ec_hash_u01(seed + 2u);
        float lum = (0.42f + 0.72f * ec_hash_u01(seed + 3u)) * dust_gain * p->orbit_intensity;
        float rad = (0.72f + 0.85f * ec_hash_u01(seed + 4u)) * px_scale;
        float wm = 0.5f + 0.5f * cosf(ang - p->orbit_angle);
        ec_stamp_star(w, h, p->orbit_cx + cosf(ang) * p->orbit_rx * rr, p->orbit_cy + sinf(ang) * p->orbit_ry * rr, rad,
                      (ec_lerpf(cr, wr, wm) * 0.45f + gr * 0.65f) * lum,
                      (ec_lerpf(cg, wg, wm) * 0.45f + gg * 0.65f) * lum,
                      (ec_lerpf(cb, wb, wm) * 0.45f + gb * 0.65f) * lum, false, out);
    }
}

void gw_soft_aurora(int w, int h, const gw_uniforms *u, uint8_t *out) {
    if (w <= 0 || h <= 0 || u == NULL || out == NULL) {
        return;
    }
    ec_aurora_params p = {0};
    ec_decode_aurora(w, h, u, &p);
    ec_aurora_sky_pass(w, h, &p, out);
    ec_weave(w, h, &p, out);
    ec_aurora_orbit_pass(w, h, &p, out);
    ec_aurora_stars_pass(w, h, &p, out);
}

static inline ec_rgb ec_sample_atlas0_lin(const uint8_t *atlas, float u, float v) {
    float sx = ec_clampf(u, 0.0f, 1.0f) * (float)(GW_ART_SIDE - 1);
    float sy = ec_clampf(v, 0.0f, 1.0f) * (float)(GW_ART_SIDE - 1);
    int x0 = (int)sx, y0 = (int)sy;
    int x1 = x0 + 1 < GW_ART_SIDE ? x0 + 1 : GW_ART_SIDE - 1;
    int y1 = y0 + 1 < GW_ART_SIDE ? y0 + 1 : GW_ART_SIDE - 1;
    float fx = sx - (float)x0, fy = sy - (float)y0;
    const uint8_t *row0 = atlas + (size_t)y0 * (size_t)GW_ART_W * 4u;
    const uint8_t *row1 = atlas + (size_t)y1 * (size_t)GW_ART_W * 4u;
    const uint8_t *p00 = row0 + (size_t)x0 * 4u, *p10 = row0 + (size_t)x1 * 4u;
    const uint8_t *p01 = row1 + (size_t)x0 * 4u, *p11 = row1 + (size_t)x1 * 4u;
    float w00 = (1.0f - fx) * (1.0f - fy), w10 = fx * (1.0f - fy);
    float w01 = (1.0f - fx) * fy, w11 = fx * fy;
    float sr = (float)p00[0] * w00 + (float)p10[0] * w10 + (float)p01[0] * w01 + (float)p11[0] * w11;
    float sg = (float)p00[1] * w00 + (float)p10[1] * w10 + (float)p01[1] * w01 + (float)p11[1] * w11;
    float sb = (float)p00[2] * w00 + (float)p10[2] * w10 + (float)p01[2] * w01 + (float)p11[2] * w11;
    return (ec_rgb){
        .r = ec_srgb_u8_to_lin((uint8_t)ec_clampf(sr + 0.5f, 0.0f, 255.0f)),
        .g = ec_srgb_u8_to_lin((uint8_t)ec_clampf(sg + 0.5f, 0.0f, 255.0f)),
        .b = ec_srgb_u8_to_lin((uint8_t)ec_clampf(sb + 0.5f, 0.0f, 255.0f)),
    };
}

static bool ec_decode_groove(const gw_uniforms *u, const uint8_t *atlas, ec_groove_params *p) {
    float rx = ec_finite(u->params[GW_BACKDROP_SCALE][0], 0.0f);
    float ry = ec_finite(u->params[GW_BACKDROP_SCALE][1], 0.0f);
    float inv_rx = rx > 0.01f ? (1.0f / rx) : 1.0f;
    float inv_ry = ry > 0.01f ? (1.0f / ry) : 1.0f;

    ec_rect art = ec_read_rect(u, GW_MAIN_ART);
    if (!ec_rect_valid(art)) {
        return false;
    }
    p->box_x = art.x * inv_rx;
    p->box_y = art.y * inv_ry;
    p->box_w = art.w * inv_rx;
    p->box_h = art.h * inv_ry;
    p->side = ec_minf(p->box_w, p->box_h);
    if (p->side <= 0.5f) {
        return false;
    }
    p->inv_side = 1.0f / p->side;
    p->sq_x = p->box_x + 0.5f * (p->box_w - p->side);
    p->sq_y = p->box_y + 0.5f * (p->box_h - p->side);
    p->plat_cx = p->sq_x + 0.485f * p->side;
    p->plat_cy = p->sq_y + 0.512f * p->side;

    const float *g0 = u->params[EC_GROOVE_PARAM + 0];
    bool reduced = ec_finite(u->params[GW_FLAGS][2], 0.0f) > 0.5f;
    p->plat_angle = reduced ? 0.0f : ec_finite(g0[0], 0.0f);
    p->ang_vel = ec_finite(g0[1], 0.0f);
    p->needle_lift = ec_clampf(ec_finite(g0[2], 0.0f), 0.0f, 1.0f);
    p->energy = ec_clampf(ec_finite(g0[3], 0.0f), 0.0f, 1.0f);
    p->pos = ec_clampf(ec_finite(u->params[GW_STATE][0], 0.25f), 0.0f, 1.0f);
    p->playing = ec_finite(u->params[GW_STATE][2], 0.0f) > 0.5f;

    bool authored = u->params[137][2] > .5f;
    const float *trim = u->params[GW_MATERIAL];
    p->bevel = authored ? ec_clampf(ec_finite(trim[1], 1), 0, 2) : 1;
    const float *g1 = u->params[EC_GROOVE_PARAM + 1];
    bool g1_zero = !authored && ec_vec4_zero(g1);
    p->brushed = g1_zero ? 1.0f : ec_clampf(ec_finite(g1[0], 1.0f), 0.0f, 2.0f);
    p->groove_def = g1_zero ? 1.0f : ec_clampf(ec_finite(g1[1], 1.0f), 0.0f, 2.0f);
    p->lamp_gain = g1_zero ? 1.0f : ec_clampf(ec_finite(g1[2], 1.0f), 0.0f, 2.0f);
    p->wear = g1_zero ? 1.0f : ec_clampf(ec_finite(g1[3], 1.0f), 0.0f, 2.0f);

    const float *g2 = u->params[EC_GROOVE_PARAM + 2];
    bool g2_zero = ec_vec4_zero(g2);
    p->warm = ec_read_linear_rgb(g2, (ec_rgb){.r = 1.0f, .g = 0.48f, .b = 0.14f});
    p->global_gain = g2_zero ? 1.0f : ec_clampf(ec_finite(g2[3], 1.0f), 0.0f, 3.0f);

    const float *g3 = u->params[EC_GROOVE_PARAM + 3];
    bool g3_zero = ec_vec4_zero(g3);
    p->cool = ec_read_linear_rgb(g3, (ec_rgb){.r = 0.20f, .g = 0.55f, .b = 1.0f});
    p->art_bleed = g3_zero ? 1.0f : ec_clampf(ec_finite(g3[3], 1.0f), 0.0f, 2.0f);

    if (authored) {
        p->art_bleed *= ec_clampf(ec_finite(trim[2], 1), 0, 2);
    }
    const float *g4 = u->params[EC_GROOVE_PARAM + 4];
    bool g4_zero = ec_vec4_zero(g4);
    float yaw = g4_zero ? -0.68f : ec_finite(g4[0], -0.68f);
    float elev = g4_zero ? 0.76f : ec_clampf(ec_finite(g4[1], 0.76f), 0.12f, 1.48f);
    p->rough_mul = g4_zero ? 1.0f : ec_clampf(ec_finite(g4[2], 1.0f), 0.15f, 3.0f);
    p->depth_mul = g4_zero ? 1.0f : ec_clampf(ec_finite(g4[3], 1.0f), 0.0f, 2.5f);

    float ce = cosf(elev);
    p->lx = cosf(yaw) * ce;
    p->ly = sinf(yaw) * ce;
    p->lz = sinf(elev);
    p->d1x = cosf(yaw);
    p->d1y = sinf(yaw);
    p->d2x = cosf(yaw + 1.52f);
    p->d2y = sinf(yaw + 1.52f);

    float bsum = 0.0f;
    for (int i = 0; i < 4; ++i) {
        bsum += ec_clampf(ec_finite(u->params[EC_GROOVE_PARAM + 5][i], 0.0f), 0.0f, 1.0f);
        bsum += ec_clampf(ec_finite(u->params[EC_GROOVE_PARAM + 6][i], 0.0f), 0.0f, 1.0f);
    }
    p->band_energy = bsum * 0.125f;
    p->vu_l = ec_clampf(ec_finite(u->params[EC_GROOVE_PARAM + 7][0], 0.0f), 0.0f, 1.0f);
    p->vu_r = ec_clampf(ec_finite(u->params[EC_GROOVE_PARAM + 7][1], 0.0f), 0.0f, 1.0f);

    if (atlas != NULL) {
        ec_rgb a = ec_sample_atlas0_lin(atlas, 0.30f, 0.30f);
        ec_rgb b = ec_sample_atlas0_lin(atlas, 0.72f, 0.46f);
        ec_rgb c = ec_sample_atlas0_lin(atlas, 0.50f, 0.72f);
        p->art_avg = (ec_rgb){
            .r = (a.r + b.r + c.r) * (1.0f / 3.0f),
            .g = (a.g + b.g + c.g) * (1.0f / 3.0f),
            .b = (a.b + b.b + c.b) * (1.0f / 3.0f),
        };
    } else {
        p->art_avg = (ec_rgb){.r = 0.48f, .g = 0.24f, .b = 0.12f};
    }
    return true;
}

static inline ec_rgb ec_groove_label_fallback(float u, float v) {
    float dx = u - 0.5f, dy = v - 0.5f;
    float r2 = dx * dx + dy * dy;
    ec_rgb paper = {.r = 0.60f, .g = 0.50f, .b = 0.36f};
    ec_rgb band = {.r = 0.56f, .g = 0.15f, .b = 0.07f};
    ec_rgb ink = {.r = 0.05f, .g = 0.04f, .b = 0.04f};
    ec_rgb c = (r2 < 0.34f * 0.34f && dy < 0.02f) ? band : paper;
    if ((r2 > 0.365f * 0.365f && r2 < 0.415f * 0.415f) || (fabsf(dy - 0.14f) < 0.03f && fabsf(dx) < 0.24f)) {
        c = ink;
    }
    return c;
}

/* Precompute 1D radial microgroove modulation in sRGB-proportional Q8 for division-free vinyl inner loop. */
static void ec_build_vinyl_lut(const ec_groove_params *p, ec_vinyl_sample lut[EC_VINYL_LUT_N]) {
    float g_def = p->groove_def * p->depth_mul;
    for (int i = 0; i < EC_VINYL_LUT_N; ++i) {
        float rn = 0.150f + (float)i * (0.275f / (float)(EC_VINYL_LUT_N - 1));
        float g_phase = rn * 240.0f;
        float micro = ec_fast_cos(g_phase) * 0.68f + ec_fast_cos(g_phase * 2.13f + 0.19f) * 0.32f;
        float d1 = (rn - 0.352f) * 185.0f;
        float d2 = (rn - 0.296f) * 185.0f;
        float d3 = (rn - 0.242f) * 185.0f;
        float gap = 1.0f / (1.0f + d1 * d1) + 1.0f / (1.0f + d2 * d2) + 1.0f / (1.0f + d3 * d3);
        float deadwax = 1.0f - ec_smoothstep(0.178f, 0.190f, rn);
        float outer_lip = ec_smoothstep(0.406f, 0.420f, rn);
        float g_mask = (1.0f - deadwax) * (1.0f - 0.78f * ec_minf(gap, 1.0f)) * (1.0f - outer_lip);
        float lbl_sh = rn < 0.162f ? (0.45f + 0.55f * ec_smoothstep(0.155f, 0.162f, rn)) : 1.0f;

        float g_mod = (0.72f + 0.56f * (0.5f + 0.5f * micro * ec_minf(g_def, 1.6f)) * g_mask + 0.28f * deadwax +
                       0.45f * outer_lip) *
                      lbl_sh;
        float srgb_gain = powf(ec_maxf(g_mod, 0.05f), 0.45f);
        float base_s = ec_clampf((5.0f + 5.5f * (0.5f + 0.5f * micro) * g_def * g_mask) * lbl_sh, 0.0f, 24.0f);
        float rim_s = ec_clampf(outer_lip * 58.0f * p->lamp_gain * p->global_gain, 0.0f, 120.0f);
        lut[i] = (ec_vinyl_sample){
            .gain_q8 = (uint16_t)ec_clampf(srgb_gain * 256.0f + 0.5f, 16.0f, 512.0f),
            .base_add = (uint8_t)(base_s + 0.5f),
            .rim_add = (uint8_t)(rim_s + 0.5f),
        };
    }
}

/* Smooth plinth lighting evaluated every 16 px; native 1 px brushed grain applied in integer sRGB. */
static void ec_groove_emit_plinth_span(const ec_groove_params *p, uint8_t *row, const uint8_t *brow, int x0, int x1,
                                       float nx, float inv_box_w, float ny, float vy2, float edge_y, float bevel_ny,
                                       float row_grain, uint32_t row_seed) {
    float g = p->global_gain;
    float brush_s = 0.0085f * p->brushed * p->depth_mul;
    float rg_term = row_grain * 0.80f * brush_s;
    int fine_amp = (int)ec_clampf(4.5f * p->brushed * p->depth_mul, 0.0f, 14.0f);
    float lg = p->lamp_gain;
    float wr = p->warm.r, wg = p->warm.g, wb = p->warm.b;
    float cr = p->cool.r, cg = p->cool.g, cb = p->cool.b;
    float ar = p->art_avg.r, ag = p->art_avg.g, ab = p->art_avg.b;
    float ny_ly = (ny - 0.5f) * p->ly;

    for (int x = x0; x < x1;) {
        int chunk = x1 - x;
        if (chunk > 16) {
            chunk = 16;
        }
        float mx = nx + 0.5f * (float)(chunk - 1) * inv_box_w;
        float edge_x = mx < (1.0f - mx) ? mx : (1.0f - mx);
        if (edge_x < 0.036f || edge_y < 0.028f) {
            chunk = 1;
            mx = nx;
            edge_x = mx < (1.0f - mx) ? mx : (1.0f - mx);
        }

        float vx = mx - 0.5f;
        float r2 = vx * vx + vy2;
        float vig = ec_clampf(1.0f - 0.46f * r2, 0.56f, 1.0f);
        float grad = 0.82f + 0.30f * ec_clampf((vx * p->lx + ny_ly) * 0.8f + 0.5f, 0.0f, 1.0f);
        float base = ec_maxf(0.002f, (0.017f * grad + rg_term) * vig);
        float edge = edge_x < edge_y ? edge_x : edge_y;
        float rim_hi = 0.0f;
        if (edge < 0.024f) {
            float bevel_nx = mx < 0.024f ? -1.0f : (mx > 0.976f ? 1.0f : 0.0f);
            float bevel_w = (1.0f - edge * (1.0f / 0.024f)) * ec_minf(edge * (1.0f / 0.005f), 1.0f);
            float lit = ec_maxf(0.0f, bevel_nx * p->lx + bevel_ny * p->ly + 0.35f * p->lz);
            rim_hi = bevel_w * p->bevel * (0.042f + 0.088f * lit) * lg;
        }
        float bleed = 0.015f * p->art_bleed * ec_maxf(0.0f, 1.0f - r2 * 2.2f);
        float warm_k = (0.008f + 0.012f * ec_maxf(0.0f, mx * p->lx + ny * p->ly)) * lg;
        float cool_k = (0.007f + 0.010f * ec_maxf(0.0f, -mx * p->lx - ny * p->ly + 0.4f)) * lg;
        float dim = edge < 0.004f ? 0.40f * g : g;

        int32_t rq = (int32_t)ec_tm_srgb_q8(
            (base * 0.95f + rim_hi * (0.55f + 0.45f * wr) + wr * warm_k + cr * cool_k + ar * bleed) * dim);
        int32_t gq = (int32_t)ec_tm_srgb_q8(
            (base * 1.00f + rim_hi * (0.55f + 0.45f * wg) + wg * warm_k + cg * cool_k + ag * bleed) * dim);
        int32_t bq = (int32_t)ec_tm_srgb_q8(
            (base * 1.08f + rim_hi * (0.55f + 0.45f * cb) + wb * warm_k + cb * cool_k + ab * bleed) * dim);

        for (int k = 0; k < chunk; ++k, ++x, nx += inv_box_w) {
            uint32_t h = ((uint32_t)x + p->grain_x) * 1664525u ^ row_seed;
            int32_t gr_q8 = (((int32_t)(h & 255u) - 128) * fine_amp) * 2;
            int32_t d = (int32_t)brow[x & 3];
            int32_t rv = (rq + gr_q8 + d) >> 8;
            int32_t gv = (gq + gr_q8 + d) >> 8;
            int32_t bv = (bq + gr_q8 + d) >> 8;
            uint32_t px = ec_pack_rgba((uint32_t)ec_clamp_i(rv, 0, 255), (uint32_t)ec_clamp_i(gv, 0, 255),
                                       (uint32_t)ec_clamp_i(bv, 0, 255));
            memcpy(row + (size_t)x * 4u, &px, 4u);
        }
    }
}

/* Smooth bowtie specular interpolated across 8 px; native 1 px vinyl microgrooves via LUT. */
static void ec_groove_emit_vinyl_span(const ec_groove_params *p, const ec_vinyl_sample lut[EC_VINYL_LUT_N],
                                      uint8_t *row, const uint8_t *brow, int x0, int x1, float dx, float dy, float dy2,
                                      float cos_a, float sin_a) {
    float g = p->global_gain;
    float tight = ec_minf(1.0f / ec_maxf(p->rough_mul, 0.25f), 1.6f);
    float sheen_scale = p->lamp_gain * (0.68f + 0.38f * p->groove_def * p->depth_mul) * (1.0f + 0.08f * p->band_energy);
    float lut_s = (float)(EC_VINYL_LUT_N - 1) / 0.275f;
    float wear_s = 0.0018f * p->wear;
    float d1x = p->d1x, d1y = p->d1y, d2x = p->d2x, d2y = p->d2y;
    float wr = p->warm.r, wg = p->warm.g, wb = p->warm.b;
    float cr = p->cool.r, cg = p->cool.g, cb = p->cool.b;
    float ar = p->art_avg.r, ag = p->art_avg.g, ab = p->art_avg.b;
    float lx = p->lx, ly = p->ly, inv_s = p->inv_side;

    /* Group boundaries belong to the deck, independent of clipped tiles.
       Only the slow specular fan is shared. Each groove retains its radius. */
    for (int x = x0; x < x1;) {
        int skip = (int)(((uint32_t)x + p->grain_x) & 7u);
        int chunk = x1 - x < 8 - skip ? x1 - x : 8 - skip;
        float dx_m = dx + (3.5f - (float)skip) * inv_s;
        float inv_rn = 1.f / ec_maxf(sqrtf(dx_m * dx_m + dy2), 1e-4f);
        float ux = dx_m * inv_rn, uy = dy * inv_rn;
        float rx = ux * cos_a + uy * sin_a;
        float ecc = 0.00050f * rx;

        float t1 = -uy * d1x + ux * d1y;
        float a1 = ec_maxf(0.0f, 1.0f - t1 * t1);
        float a1_4 = (a1 * a1) * (a1 * a1);
        float a1_8 = a1_4 * a1_4;
        float spec1 = a1_8 * (0.28f + 0.72f * a1_8 * tight);

        float t2 = -uy * d2x + ux * d2y;
        float a2 = ec_maxf(0.0f, 1.0f - t2 * t2);
        float a2_4 = (a2 * a2) * (a2 * a2);
        float spec2 = a2_4 * a2_4 * a2_4;

        float spin_mod = (0.90f + 0.10f * rx) * sheen_scale;
        float w_s = spec1 * 0.48f * spin_mod;
        float c_s = spec2 * 0.34f * spin_mod;
        float wear_b = wear_s * (0.5f + 0.5f * rx);
        float bleed = spec1 * 0.020f * p->art_bleed;

        uint32_t sr = ec_tm_srgb_q8((wear_b + wr * w_s + cr * c_s + ar * bleed) * g) >> 8;
        uint32_t sg = ec_tm_srgb_q8((wear_b * 1.03f + wg * w_s + cg * c_s + ag * bleed) * g) >> 8;
        uint32_t sb = ec_tm_srgb_q8((wear_b * 1.12f + wb * w_s + cb * c_s + ab * bleed) * g) >> 8;
        uint32_t rim_f_q8 = (uint32_t)(ec_clampf(ux * lx + uy * ly + 0.30f, 0.0f, 1.25f) * 204.0f);

        for (int k = 0; k < chunk; ++k, ++x, dx += inv_s) {
            float rn = sqrtf(dx * dx + dy2);
            int idx = ec_clamp_i((int)((rn + ecc - 0.150f) * lut_s), 0, EC_VINYL_LUT_N - 1);
            const ec_vinyl_sample *vs = &lut[idx];
            uint32_t gq = vs->gain_q8;
            uint32_t rim = ((uint32_t)vs->rim_add * rim_f_q8) >> 8;
            uint32_t d = (uint32_t)brow[x & 3];
            uint32_t rv = ((sr * gq + d) >> 8) + (uint32_t)vs->base_add + rim;
            uint32_t gv = ((sg * gq + d) >> 8) + (uint32_t)vs->base_add + rim;
            uint32_t bv = ((sb * gq + d) >> 8) + (uint32_t)vs->base_add + 1u + rim;
            uint32_t px = ec_pack_rgba(rv > 255u ? 255u : rv, gv > 255u ? 255u : gv, bv > 255u ? 255u : bv);
            memcpy(row + (size_t)x * 4u, &px, 4u);
        }
    }
}

/* Fast fixed-point bilinear sRGB atlas slot 0 sampling for rotating label + chrome spindle. */
static void ec_groove_emit_center_span(const ec_groove_params *p, const uint8_t *atlas, uint8_t *row,
                                       const uint8_t *brow, int x0, int x1, float dx, float dy, float dy2, float cos_a,
                                       float sin_a) {
    float g_srgb = sqrtf(ec_clampf((0.35f + 0.65f * p->lamp_gain) * p->global_gain, 0.0f, 2.5f));
    float inv_lbl_d = 1.0f / 0.310f;
    float side_m1 = (float)(GW_ART_SIDE - 1);
    float su = (0.5f + (dx * cos_a + dy * sin_a) * inv_lbl_d) * side_m1;
    float sv = (0.5f + (-dx * sin_a + dy * cos_a) * inv_lbl_d) * side_m1;
    int32_t u_q = (int32_t)(su * 65536.0f);
    int32_t v_q = (int32_t)(sv * 65536.0f);
    int32_t du_q = (int32_t)(cos_a * p->inv_side * inv_lbl_d * side_m1 * 65536.0f);
    int32_t dv_q = (int32_t)(-sin_a * p->inv_side * inv_lbl_d * side_m1 * 65536.0f);
    int32_t max_q = (GW_ART_SIDE - 1) << 16;
    float inv_q_side = 1.0f / (side_m1 * 65536.0f);
    float lx = p->lx, ly = p->ly, lz = p->lz;

    for (int x = x0; x < x1; ++x, dx += p->inv_side, u_q += du_q, v_q += dv_q) {
        float r2 = dx * dx + dy2;
        if (r2 > 0.015f * 0.015f) {
            uint32_t sr, sg, sb;
            if (atlas != NULL) {
                int32_t cu = u_q < 0 ? 0 : (u_q > max_q ? max_q : u_q);
                int32_t cv = v_q < 0 ? 0 : (v_q > max_q ? max_q : v_q);
                int ix0 = cu >> 16, iy0 = cv >> 16;
                int ix1 = ix0 + 1 < GW_ART_SIDE ? ix0 + 1 : GW_ART_SIDE - 1;
                int iy1 = iy0 + 1 < GW_ART_SIDE ? iy0 + 1 : GW_ART_SIDE - 1;
                uint32_t fx = (uint32_t)((cu >> 8) & 255), fy = (uint32_t)((cv >> 8) & 255);
                uint32_t ifx = 256u - fx, ify = 256u - fy;
                const uint8_t *r0 = atlas + (size_t)iy0 * (size_t)GW_ART_W * 4u;
                const uint8_t *r1 = atlas + (size_t)iy1 * (size_t)GW_ART_W * 4u;
                const uint8_t *p00 = r0 + (size_t)ix0 * 4u, *p10 = r0 + (size_t)ix1 * 4u;
                const uint8_t *p01 = r1 + (size_t)ix0 * 4u, *p11 = r1 + (size_t)ix1 * 4u;
                uint32_t w00 = ifx * ify, w10 = fx * ify, w01 = ifx * fy, w11 = fx * fy;
                sr = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16;
                sg = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16;
                sb = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16;
            } else {
                ec_rgb fb = ec_groove_label_fallback((float)u_q * inv_q_side, (float)v_q * inv_q_side);
                sr = ec_tm_srgb_q8(fb.r) >> 8;
                sg = ec_tm_srgb_q8(fb.g) >> 8;
                sb = ec_tm_srgb_q8(fb.b) >> 8;
            }
            float rn = sqrtf(r2);
            float n_dot = (dx * lx + dy * ly) / rn;
            float lit = g_srgb * (0.86f + 0.14f * ec_clampf(n_dot + 0.5f, 0.0f, 1.0f));
            if (rn < 0.032f) {
                lit *= 0.62f + 0.38f * ((rn - 0.015f) * (1.0f / 0.017f));
            }
            int32_t press = 0;
            if (fabsf(rn - 0.058f) < 0.008f) {
                float press_u = 1.0f - fabsf(rn - 0.058f) * 125.0f;
                press = (int32_t)(n_dot * press_u * press_u * 26.0f * p->depth_mul);
            }
            int32_t wear = 0;
            if (fabsf(rn - 0.128f) < 0.022f) {
                float wear_u = 1.0f - fabsf(rn - 0.128f) * 45.0f;
                wear = (int32_t)(wear_u * wear_u * 14.0f * p->wear);
            }
            uint32_t lit_q8 = (uint32_t)ec_clampf(lit * 256.0f, 0.0f, 512.0f);
            int32_t rv = (int32_t)((sr * lit_q8 + 128u) >> 8) + press + wear;
            int32_t gv = (int32_t)((sg * lit_q8 + 128u) >> 8) + press + wear;
            int32_t bv = (int32_t)((sb * lit_q8 + 128u) >> 8) + press + ((wear * 3) >> 2);
            uint32_t px = ec_pack_rgba((uint32_t)ec_clamp_i(rv, 0, 255), (uint32_t)ec_clamp_i(gv, 0, 255),
                                       (uint32_t)ec_clamp_i(bv, 0, 255));
            memcpy(row + (size_t)x * 4u, &px, 4u);
        } else {
            float rn = sqrtf(r2);
            float inv_rn = rn > 1e-5f ? (1.0f / rn) : 0.0f;
            float sp_n = sqrtf(ec_maxf(0.0f, 1.0f - r2 * (1.0f / (0.015f * 0.015f))));
            float spec = ec_maxf(0.0f, dx * inv_rn * lx * 0.7f + dy * inv_rn * ly * 0.7f + sp_n * lz);
            float s4 = spec * spec * spec * spec;
            float met = (0.12f + 0.45f * spec + 0.68f * s4) * (0.45f + 0.55f * p->lamp_gain) * p->global_gain;
            uint8_t d = brow[x & 3];
            uint32_t px =
                ec_pack_rgba(ec_tm_srgb_u8(met, d), ec_tm_srgb_u8(met * 1.01f, d), ec_tm_srgb_u8(met * 1.04f, d));
            memcpy(row + (size_t)x * 4u, &px, 4u);
        }
    }
}

static void ec_groove_emit_rim_span(const ec_groove_params *p, uint8_t *row, const uint8_t *brow, int x0, int x1,
                                    float dx, float dy, float dy2, float cos_a, float sin_a) {
    float g = p->global_gain;
    for (int x = x0; x < x1; ++x, dx += p->inv_side) {
        float rn = sqrtf(dx * dx + dy2);
        float inv_rn = rn > 1e-5f ? (1.0f / rn) : 0.0f;
        float ux = dx * inv_rn, uy = dy * inv_rn;
        ec_rgb c;
        if (rn > 0.436f) {
            float t_well = ec_smoothstep(0.436f, 0.450f, rn);
            float well_lit = ec_maxf(0.0f, -ux * p->lx - uy * p->ly) * 0.050f * p->lamp_gain;
            ec_rgb well = {.r = 0.003f + well_lit, .g = 0.0035f + well_lit, .b = 0.0045f + well_lit * 1.1f};
            ec_rgb pl = {.r = 0.017f, .g = 0.018f, .b = 0.020f};
            c = ec_rgb_lerp(well, pl, t_well);
        } else {
            float rrx = ux * cos_a + uy * sin_a;
            float rry = -ux * sin_a + uy * cos_a;
            float turns = ec_fast_atan2_turns(rry, rrx);
            float strobe = ec_fast_cos(turns * 72.0f);
            float band = ec_smoothstep(0.423f, 0.426f, rn) * (1.0f - ec_smoothstep(0.431f, 0.434f, rn));
            float dot = ec_smoothstep(0.32f, 0.70f, strobe) * band;
            float rim_n = ec_maxf(0.0f, ux * p->lx + uy * p->ly + 0.50f);
            float met = (0.045f + 0.135f * rim_n + 0.28f * dot) * (0.45f + 0.55f * p->lamp_gain);
            c = (ec_rgb){
                .r = met * (0.90f + 0.16f * p->warm.r),
                .g = met * 0.95f,
                .b = met * (0.98f + 0.12f * p->cool.b),
            };
        }
        uint8_t d = brow[x & 3];
        uint32_t px = ec_pack_rgba(ec_tm_srgb_u8(c.r * g, d), ec_tm_srgb_u8(c.g * g, d), ec_tm_srgb_u8(c.b * g, d));
        memcpy(row + (size_t)x * 4u, &px, 4u);
    }
}

static void ec_groove_deck_pass(int w, int h, const ec_groove_params *p, const ec_vinyl_sample *vinyl_lut,
                                const uint8_t *atlas, uint8_t *out) {
    int ix0 = ec_clamp_i((int)floorf(p->box_x), 0, w);
    int iy0 = ec_clamp_i((int)floorf(p->box_y), 0, h);
    int ix1 = ec_clamp_i((int)ceilf(p->box_x + p->box_w), 0, w);
    int iy1 = ec_clamp_i((int)ceilf(p->box_y + p->box_h), 0, h);

    float cos_a = cosf(p->plat_angle);
    float sin_a = sinf(p->plat_angle);
    float inv_box_w = 1.0f / ec_maxf(p->box_w, 1.0f);
    float inv_box_h = 1.0f / ec_maxf(p->box_h, 1.0f);

    for (int y = iy0; y < iy1; ++y) {
        float fy = (float)y + 0.5f;
        float ny = (fy - p->box_y) * inv_box_h;
        float vy = ny - 0.5f;
        float vy2 = vy * vy;
        float edge_y = ny < (1.0f - ny) ? ny : (1.0f - ny);
        float bevel_ny = ny < 0.024f ? -1.0f : (ny > 0.976f ? 1.0f : 0.0f);
        float dy = (fy - p->plat_cy) * p->inv_side;
        float dy2 = dy * dy;
        uint32_t gy = (uint32_t)y + p->grain_y;
        float row_grain = (ec_hash_u01(gy * 2654435761u + 17u) - 0.5f) * 1.4f +
                          (ec_hash_u01((gy >> 1) * 1597334677u + 3u) - 0.5f) * 0.6f;
        uint32_t row_seed = ec_hash32(gy * 747796405u + 2891336453u);

        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        const uint8_t *brow = EC_BAYER4[y & 3];

        if (dy2 >= 0.450f * 0.450f) {
            ec_groove_emit_plinth_span(p, row, brow, ix0, ix1, (((float)ix0 + 0.5f) - p->box_x) * inv_box_w, inv_box_w,
                                       ny, vy2, edge_y, bevel_ny, row_grain, row_seed);
            continue;
        }
        float hw_out = sqrtf(0.450f * 0.450f - dy2) * p->side;
        int xo0 = ec_clamp_i((int)floorf(p->plat_cx - hw_out), ix0, ix1);
        int xo1 = ec_clamp_i((int)ceilf(p->plat_cx + hw_out), ix0, ix1);
        if (xo0 > ix0) {
            ec_groove_emit_plinth_span(p, row, brow, ix0, xo0, (((float)ix0 + 0.5f) - p->box_x) * inv_box_w, inv_box_w,
                                       ny, vy2, edge_y, bevel_ny, row_grain, row_seed);
        }
        if (xo1 < ix1) {
            ec_groove_emit_plinth_span(p, row, brow, xo1, ix1, (((float)xo1 + 0.5f) - p->box_x) * inv_box_w, inv_box_w,
                                       ny, vy2, edge_y, bevel_ny, row_grain, row_seed);
        }
        if (dy2 >= 0.420f * 0.420f) {
            ec_groove_emit_rim_span(p, row, brow, xo0, xo1, (((float)xo0 + 0.5f) - p->plat_cx) * p->inv_side, dy, dy2,
                                    cos_a, sin_a);
            continue;
        }
        float hw_vin = sqrtf(0.420f * 0.420f - dy2) * p->side;
        int xv0 = ec_clamp_i((int)floorf(p->plat_cx - hw_vin), xo0, xo1);
        int xv1 = ec_clamp_i((int)ceilf(p->plat_cx + hw_vin), xo0, xo1);
        if (xv0 > xo0) {
            ec_groove_emit_rim_span(p, row, brow, xo0, xv0, (((float)xo0 + 0.5f) - p->plat_cx) * p->inv_side, dy, dy2,
                                    cos_a, sin_a);
        }
        if (xv1 < xo1) {
            ec_groove_emit_rim_span(p, row, brow, xv1, xo1, (((float)xv1 + 0.5f) - p->plat_cx) * p->inv_side, dy, dy2,
                                    cos_a, sin_a);
        }
        if (dy2 >= 0.155f * 0.155f) {
            ec_groove_emit_vinyl_span(p, vinyl_lut, row, brow, xv0, xv1,
                                      (((float)xv0 + 0.5f) - p->plat_cx) * p->inv_side, dy, dy2, cos_a, sin_a);
            continue;
        }
        float hw_lbl = sqrtf(0.155f * 0.155f - dy2) * p->side;
        int xl0 = ec_clamp_i((int)floorf(p->plat_cx - hw_lbl), xv0, xv1);
        int xl1 = ec_clamp_i((int)ceilf(p->plat_cx + hw_lbl), xv0, xv1);
        if (xl0 > xv0) {
            ec_groove_emit_vinyl_span(p, vinyl_lut, row, brow, xv0, xl0,
                                      (((float)xv0 + 0.5f) - p->plat_cx) * p->inv_side, dy, dy2, cos_a, sin_a);
        }
        if (xl1 > xl0) {
            ec_groove_emit_center_span(p, atlas, row, brow, xl0, xl1, (((float)xl0 + 0.5f) - p->plat_cx) * p->inv_side,
                                       dy, dy2, cos_a, sin_a);
        }
        if (xl1 < xv1) {
            ec_groove_emit_vinyl_span(p, vinyl_lut, row, brow, xl1, xv1,
                                      (((float)xl1 + 0.5f) - p->plat_cx) * p->inv_side, dy, dy2, cos_a, sin_a);
        }
    }
}

static void ec_draw_capsule_shadow(int w, int bx0, int by0, int bx1, int by1, float ax, float ay, float bx, float by,
                                   float rad, float soft, float opacity, uint8_t *out) {
    float pad = rad + soft;
    int ix0 = ec_clamp_i((int)floorf(ec_minf(ax, bx) - pad), bx0, bx1);
    int iy0 = ec_clamp_i((int)floorf(ec_minf(ay, by) - pad), by0, by1);
    int ix1 = ec_clamp_i((int)ceilf(ec_maxf(ax, bx) + pad), bx0, bx1);
    int iy1 = ec_clamp_i((int)ceilf(ec_maxf(ay, by) + pad), by0, by1);
    float vx = bx - ax, vy = by - ay;
    float inv_l2 = 1.0f / ec_maxf(vx * vx + vy * vy, 1e-6f);
    float pad2 = pad * pad;

    for (int y = iy0; y < iy1; ++y) {
        float py = (float)y + 0.5f - ay;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ix0; x < ix1; ++x) {
            float px = (float)x + 0.5f - ax;
            float t = ec_clampf((px * vx + py * vy) * inv_l2, 0.0f, 1.0f);
            float dx = px - vx * t, dy = py - vy * t;
            float d2 = dx * dx + dy * dy;
            if (d2 >= pad2) {
                continue;
            }
            float sd = sqrtf(d2) - rad;
            float sa = (1.0f - ec_smoothstep(-rad * 0.4f, soft, sd)) * opacity;
            ec_blend_srgb_px(row + (size_t)x * 4u, 2.0f, 2.0f, 3.0f, sa);
        }
    }
}

static void ec_draw_metal_capsule(int w, int bx0, int by0, int bx1, int by1, float ax, float ay, float bx, float by,
                                  float rad, int style, float lit_g, ec_rgb warm, ec_rgb cool, uint8_t *out) {
    float pad = rad + 1.5f;
    int ix0 = ec_clamp_i((int)floorf(ec_minf(ax, bx) - pad), bx0, bx1);
    int iy0 = ec_clamp_i((int)floorf(ec_minf(ay, by) - pad), by0, by1);
    int ix1 = ec_clamp_i((int)ceilf(ec_maxf(ax, bx) + pad), bx0, bx1);
    int iy1 = ec_clamp_i((int)ceilf(ec_maxf(ay, by) + pad), by0, by1);
    float vx = bx - ax, vy = by - ay;
    float len2 = ec_maxf(vx * vx + vy * vy, 1e-6f);
    float inv_l2 = 1.0f / len2;
    float inv_l = 1.0f / sqrtf(len2);
    float inv_r = 1.0f / ec_maxf(rad, 0.5f);
    float pad2 = pad * pad;

    for (int y = iy0; y < iy1; ++y) {
        float py = (float)y + 0.5f - ay;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        const uint8_t *brow = EC_BAYER4[y & 3];
        for (int x = ix0; x < ix1; ++x) {
            float px = (float)x + 0.5f - ax;
            float t = ec_clampf((px * vx + py * vy) * inv_l2, 0.0f, 1.0f);
            float dx = px - vx * t, dy = py - vy * t;
            float d2 = dx * dx + dy * dy;
            if (d2 >= pad2) {
                continue;
            }
            float dist = sqrtf(d2);
            float cov = 1.0f - ec_smoothstep(rad - 0.9f, rad + 0.6f, dist);
            float side = (-vy * dx + vx * dy) * inv_l;
            float cn = ec_clampf(side * inv_r, -1.0f, 1.0f);
            float nz = sqrtf(ec_maxf(0.0f, 1.0f - cn * cn));
            float m;
            if (style == 0) {
                float hi = ec_maxf(0.0f, nz * 0.85f - cn * 0.45f);
                m = (0.065f + 0.26f * nz + 0.65f * hi * hi * hi * hi) * lit_g;
            } else if (style == 1) {
                float stripe = fabsf(t - 0.25f) < 0.10f ? 1.85f : 1.0f;
                m = (0.032f + 0.22f * nz * nz * stripe) * lit_g;
            } else {
                m = ((fabsf(cn) > 0.72f ? 0.14f : 0.028f) + 0.095f * nz * nz) * lit_g;
            }
            uint8_t d = brow[x & 3];
            ec_blend_srgb_px(row + (size_t)x * 4u, (float)ec_tm_srgb_u8(m * (0.94f + 0.12f * warm.r), d),
                             (float)ec_tm_srgb_u8(m, d), (float)ec_tm_srgb_u8(m * (1.02f + 0.12f * cool.b), d), cov);
        }
    }
}

static void ec_groove_tonearm_pass(int w, int h, const ec_groove_params *p, uint8_t *out) {
    float s = p->side;
    int bx0 = ec_clamp_i((int)floorf(p->box_x), 0, w);
    int by0 = ec_clamp_i((int)floorf(p->box_y), 0, h);
    int bx1 = ec_clamp_i((int)ceilf(p->box_x + p->box_w), 0, w);
    int by1 = ec_clamp_i((int)ceilf(p->box_y + p->box_h), 0, h);

    float px = p->sq_x + 0.870f * s, py = p->sq_y + 0.160f * s;
    float ang = ec_lerpf(ec_lerpf(1.74f, 2.10f, p->pos), 1.43f, ec_smoothstep(0.0f, 1.0f, p->needle_lift));
    float dir_x = cosf(ang), dir_y = sinf(ang);

    float cw_ax = px - dir_x * (0.048f * s), cw_ay = py - dir_y * (0.048f * s);
    float cw_bx = px - dir_x * (0.100f * s), cw_by = py - dir_y * (0.100f * s);
    float elb_x = px + dir_x * (0.390f * s), elb_y = py + dir_y * (0.390f * s);
    float hd_x = cosf(ang + 0.32f), hd_y = sinf(ang + 0.32f);
    float tip_x = elb_x + hd_x * (0.112f * s), tip_y = elb_y + hd_y * (0.112f * s);
    float hs_ax = elb_x + hd_x * (0.050f * s), hs_ay = elb_y + hd_y * (0.050f * s);

    float sh_off = (0.010f + 0.015f * p->needle_lift) * s;
    float sh_dx = -p->lx * sh_off, sh_dy = -p->ly * sh_off + 0.008f * s;
    float sh_soft = ec_maxf(2.0f, (0.012f + 0.012f * p->needle_lift) * s);
    float sh_op = 0.48f - 0.16f * p->needle_lift;
    float tube_r = ec_maxf(1.2f, 0.0110f * s);
    float cw_r = ec_maxf(2.0f, 0.024f * s);
    float hs_r = ec_maxf(1.8f, 0.019f * s);
    float gim_r = ec_maxf(4.0f, 0.074f * s);
    float lit_g = (0.45f + 0.55f * p->lamp_gain) * p->global_gain;

    ec_draw_capsule_shadow(w, bx0, by0, bx1, by1, px + sh_dx, py + sh_dy, elb_x + sh_dx, elb_y + sh_dy, tube_r, sh_soft,
                           sh_op, out);
    ec_draw_capsule_shadow(w, bx0, by0, bx1, by1, elb_x + sh_dx, elb_y + sh_dy, tip_x + sh_dx, tip_y + sh_dy,
                           hs_r * 0.85f, sh_soft, sh_op, out);

    float rest_x = p->sq_x + 0.922f * s, rest_y = p->sq_y + 0.505f * s, rr = 0.022f * s;
    int rx0 = ec_clamp_i((int)floorf(rest_x - rr), bx0, bx1), ry0 = ec_clamp_i((int)floorf(rest_y - rr), by0, by1);
    int rx1 = ec_clamp_i((int)ceilf(rest_x + rr), bx0, bx1), ry1 = ec_clamp_i((int)ceilf(rest_y + rr), by0, by1);
    for (int y = ry0; y < ry1; ++y) {
        float dy = (float)y + 0.5f - rest_y;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        const uint8_t *brow = EC_BAYER4[y & 3];
        for (int x = rx0; x < rx1; ++x) {
            float dx = (float)x + 0.5f - rest_x;
            float d2 = dx * dx + dy * dy;
            if (d2 >= rr * rr) {
                continue;
            }
            float dist = sqrtf(d2);
            float cov = 1.0f - ec_smoothstep(0.016f * s, 0.020f * s, dist);
            float rm = (0.055f + 0.11f * ec_smoothstep(0.018f * s, 0.004f * s, dist)) * lit_g;
            uint8_t d = brow[x & 3];
            ec_blend_srgb_px(row + (size_t)x * 4u, (float)ec_tm_srgb_u8(rm, d), (float)ec_tm_srgb_u8(rm, d),
                             (float)ec_tm_srgb_u8(rm * 1.06f, d), cov);
        }
    }

    int gx0 = ec_clamp_i((int)floorf(px - gim_r - 1.5f), bx0, bx1);
    int gy0 = ec_clamp_i((int)floorf(py - gim_r - 1.5f), by0, by1);
    int gx1 = ec_clamp_i((int)ceilf(px + gim_r + 1.5f), bx0, bx1);
    int gy1 = ec_clamp_i((int)ceilf(py + gim_r + 1.5f), by0, by1);
    float gim_p2 = (gim_r + 1.5f) * (gim_r + 1.5f);
    for (int y = gy0; y < gy1; ++y) {
        float dy = (float)y + 0.5f - py;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        const uint8_t *brow = EC_BAYER4[y & 3];
        for (int x = gx0; x < gx1; ++x) {
            float dx = (float)x + 0.5f - px;
            float d2 = dx * dx + dy * dy;
            if (d2 >= gim_p2) {
                continue;
            }
            float gd = sqrtf(d2);
            float cov = 1.0f - ec_smoothstep(gim_r - 1.0f, gim_r + 0.8f, gd);
            float gr = gd / gim_r;
            float inv_g = gd > 1e-4f ? (1.0f / gd) : 0.0f;
            float nl = ec_maxf(0.0f, dx * inv_g * p->lx + dy * inv_g * p->ly + 0.50f);
            bool ring = fabsf(gr - 0.84f) < 0.065f || fabsf(gr - 0.45f) < 0.075f;
            float base = (gr < 0.32f ? 0.12f : (ring ? 0.16f : 0.022f)) * (0.50f + 0.70f * nl) * lit_g;
            uint8_t d = brow[x & 3];
            ec_blend_srgb_px(row + (size_t)x * 4u, (float)ec_tm_srgb_u8(base * (0.95f + 0.15f * p->warm.r), d),
                             (float)ec_tm_srgb_u8(base * 0.98f, d),
                             (float)ec_tm_srgb_u8(base * (1.02f + 0.10f * p->cool.b), d), cov);
        }
    }

    ec_draw_metal_capsule(w, bx0, by0, bx1, by1, cw_ax, cw_ay, cw_bx, cw_by, cw_r, 1, lit_g, p->warm, p->cool, out);
    ec_draw_metal_capsule(w, bx0, by0, bx1, by1, px, py, elb_x, elb_y, tube_r, 0, lit_g, p->warm, p->cool, out);
    ec_draw_metal_capsule(w, bx0, by0, bx1, by1, elb_x, elb_y, hs_ax, hs_ay, tube_r, 0, lit_g, p->warm, p->cool, out);
    ec_draw_metal_capsule(w, bx0, by0, bx1, by1, hs_ax, hs_ay, tip_x, tip_y, hs_r, 2, lit_g, p->warm, p->cool, out);

    if (p->playing || p->energy > 0.05f) {
        float cue_lim = ec_maxf(6.0f, 0.040f * s);
        float cue_k = (0.35f + 0.65f * p->energy) * (1.0f - 0.70f * p->needle_lift) * p->lamp_gain;
        int cx0 = ec_clamp_i((int)floorf(tip_x - cue_lim), bx0, bx1);
        int cy0 = ec_clamp_i((int)floorf(tip_y - cue_lim), by0, by1);
        int cx1 = ec_clamp_i((int)ceilf(tip_x + cue_lim), bx0, bx1);
        int cy1 = ec_clamp_i((int)ceilf(tip_y + cue_lim), by0, by1);
        float inv_lim = 1.0f / cue_lim;
        for (int y = cy0; y < cy1; ++y) {
            float dy = ((float)y + 0.5f - tip_y) * inv_lim;
            uint8_t *row = out + (size_t)y * (size_t)w * 4u;
            for (int x = cx0; x < cx1; ++x) {
                float dx = ((float)x + 0.5f - tip_x) * inv_lim;
                float d2 = dx * dx + dy * dy;
                if (d2 >= 1.0f) {
                    continue;
                }
                float u = 1.0f - sqrtf(d2);
                float gq = u * u * u * cue_k;
                ec_screen_srgb_px(row + (size_t)x * 4u, 240.0f * p->warm.r * gq, 195.0f * p->warm.g * gq,
                                  140.0f * p->warm.b * gq);
            }
        }
    }
}

static void ec_groove_vu_pass(int w, int h, const ec_groove_params *p, uint8_t *out) {
    float s = p->side;
    int bx0 = ec_clamp_i((int)floorf(p->box_x), 0, w);
    int by0 = ec_clamp_i((int)floorf(p->box_y), 0, h);
    int bx1 = ec_clamp_i((int)ceilf(p->box_x + p->box_w), 0, w);
    int by1 = ec_clamp_i((int)ceilf(p->box_y + p->box_h), 0, h);

    float vx0 = p->sq_x + 0.625f * s, vy0 = p->sq_y + 0.892f * s;
    float vw = 0.330f * s, vh = 0.068f * s;
    int ix0 = ec_clamp_i((int)floorf(vx0 - 2.0f), bx0, bx1);
    int iy0 = ec_clamp_i((int)floorf(vy0 - 2.0f), by0, by1);
    int ix1 = ec_clamp_i((int)ceilf(vx0 + vw + 2.0f), bx0, bx1);
    int iy1 = ec_clamp_i((int)ceilf(vy0 + vh + 2.0f), by0, by1);

    float inv_vw = 1.0f / ec_maxf(vw, 1.0f), inv_vh = 1.0f / ec_maxf(vh, 1.0f);
    float gain = (0.55f + 0.45f * p->lamp_gain) * p->global_gain;
    ec_rgb cyan = {.r = 0.05f + 0.18f * p->cool.r, .g = 0.62f + 0.28f * p->cool.g, .b = 0.85f + 0.15f * p->cool.b};
    ec_rgb amber = {.r = 0.96f * p->warm.r + 0.04f, .g = 0.54f * p->warm.g + 0.14f, .b = 0.10f * p->warm.b + 0.02f};

    for (int y = iy0; y < iy1; ++y) {
        float u_y = (((float)y + 0.5f) - vy0) * inv_vh;
        if (u_y < 0.0f || u_y > 1.0f) {
            continue;
        }
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        const uint8_t *brow = EC_BAYER4[y & 3];
        for (int x = ix0; x < ix1; ++x) {
            float u_x = (((float)x + 0.5f) - vx0) * inv_vw;
            if (u_x < 0.0f || u_x > 1.0f) {
                continue;
            }
            uint8_t d = brow[x & 3];
            bool frame = u_x < 0.025f || u_x > 0.975f || u_y < 0.11f || u_y > 0.89f;
            ec_rgb c = frame ? (ec_rgb){.r = 0.048f, .g = 0.052f, .b = 0.060f}
                             : (ec_rgb){.r = 0.004f, .g = 0.0055f, .b = 0.008f};
            if (!frame) {
                float sx_n = (u_x - 0.045f) / 0.910f;
                int ch = (u_y < 0.50f) ? 0 : 1;
                float cy_n = ch == 0 ? ((u_y - 0.18f) / 0.26f) : ((u_y - 0.56f) / 0.26f);
                if (sx_n >= 0.0f && sx_n <= 1.0f && cy_n >= 0.0f && cy_n <= 1.0f) {
                    float seg_f = sx_n * 14.0f;
                    int seg = (int)seg_f;
                    float sf = seg_f - (float)seg;
                    if (sf > 0.14f && sf < 0.86f) {
                        float level = (ch == 0 ? p->vu_l : p->vu_r) * 14.0f;
                        float lit = ec_clampf(level - (float)seg, 0.0f, 1.0f);
                        ec_rgb seg_col = seg >= 10 ? amber : cyan;
                        float inten = 0.045f + 1.25f * lit * gain;
                        c.r += seg_col.r * inten;
                        c.g += seg_col.g * inten;
                        c.b += seg_col.b * inten;
                    }
                }
            }
            uint32_t px = ec_pack_rgba(ec_tm_srgb_u8(c.r, d), ec_tm_srgb_u8(c.g, d), ec_tm_srgb_u8(c.b, d));
            memcpy(row + (size_t)x * 4u, &px, 4u);
        }
    }

    float lx = p->sq_x + 0.088f * s, ly = p->sq_y + 0.922f * s;
    float lr = ec_maxf(2.0f, 0.015f * s), rad_max = lr * 3.5f;
    int jx0 = ec_clamp_i((int)floorf(lx - rad_max), bx0, bx1);
    int jy0 = ec_clamp_i((int)floorf(ly - rad_max), by0, by1);
    int jx1 = ec_clamp_i((int)ceilf(lx + rad_max), bx0, bx1);
    int jy1 = ec_clamp_i((int)ceilf(ly + rad_max), by0, by1);
    bool spin = p->playing || fabsf(p->ang_vel) > 0.1f;
    ec_rgb led = spin ? amber : cyan;
    float led_i = (spin ? 1.15f : 0.36f) * gain, inv_rm = 1.0f / rad_max;
    for (int y = jy0; y < jy1; ++y) {
        float dy = ((float)y + 0.5f - ly) * inv_rm;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = jx0; x < jx1; ++x) {
            float dx = ((float)x + 0.5f - lx) * inv_rm;
            float d2 = dx * dx + dy * dy;
            if (d2 >= 1.0f) {
                continue;
            }
            float u = 1.0f - sqrtf(d2);
            float e = (u * u * u * 0.45f + u * u * u * u * u * 1.15f) * led_i;
            ec_screen_srgb_px(row + (size_t)x * 4u, led.r * 245.0f * e, led.g * 245.0f * e, led.b * 245.0f * e);
        }
    }
}

/* Adjacent source tiles share a one-pixel gutter for bilinear taps. */
enum { EC_BLOCK = 80, EC_TILE = EC_BLOCK + 1 };

static void ec_groove_passes(int w, int h, const ec_groove_params *p, const ec_vinyl_sample *lut, const uint8_t *atlas,
                             uint8_t *out) {
    ec_groove_deck_pass(w, h, p, lut, atlas, out);
    ec_groove_tonearm_pass(w, h, p, out);
    ec_groove_vu_pass(w, h, p, out);
}

static inline uint32_t ec_bilinear_row(const uint8_t *src, uint32_t t) {
    uint32_t a, b;
    memcpy(&a, src, 4);
    memcpy(&b, src + 4, 4);
    uint32_t rb = ((a & 0x00ff00ffu) * (256 - t) + (b & 0x00ff00ffu) * t + 0x00800080u) >> 8;
    uint32_t ga = ((a >> 8) & 0x00ff00ffu) * (256 - t) + ((b >> 8) & 0x00ff00ffu) * t + 0x00800080u;
    return (rb & 0x00ff00ffu) | (ga & 0xff00ff00u);
}

static inline void ec_groove_sample(const uint8_t *tile, float sx, float sy, uint8_t *dst) {
    int x = ec_clamp_i((int)sx, 0, EC_BLOCK - 1);
    int y = ec_clamp_i((int)sy, 0, EC_BLOCK - 1);
    uint32_t fx = (uint32_t)((sx - (float)x) * 256.0f + 0.5f);
    uint32_t fy = (uint32_t)((sy - (float)y) * 256.0f + 0.5f);
    const uint8_t *a = tile + ((size_t)y * EC_TILE + (size_t)x) * 4;
    uint32_t taps[2] = {ec_bilinear_row(a, fx), ec_bilinear_row(a + EC_TILE * 4, fx)};
    uint32_t color = ec_bilinear_row((const uint8_t *)taps, fy);
    uint8_t c[4];
    memcpy(c, &color, 4);
    if (c[3] == 255) {
        memcpy(dst, c, 4);
    } else if (c[3]) {
        for (int i = 0; i < 3; ++i) {
            dst[i] = (uint8_t)(c[i] + (dst[i] * (255 - c[3]) + 127) / 255);
        }
        dst[3] = 255;
    }
}

static void ec_groove_turn(int w, int h, const ec_groove_params *p, const ec_vinyl_sample *lut, const uint8_t *atlas,
                           float angle, uint8_t *out) {
    uint8_t tile[EC_TILE * EC_TILE * 4];
    float co = cosf(angle), si = sinf(angle);
    float cx = p->box_x + 0.5f * p->box_w;
    float cy = p->box_y + 0.5f * p->box_h;
    float vx = (float)w * 0.5f;
    float vy = (float)h * 0.5f;
    float sx = cx + (co * (vx - cx) + si * (vy - cy));
    float sy = cy + (co * (vy - cy) - si * (vx - cx));
    float rx = fabsf(co) * vx + fabsf(si) * vy + 2.0f;
    float ry = fabsf(si) * vx + fabsf(co) * vy + 2.0f;
    int tx0 = 4 * (int)floorf(0.25f * ec_maxf(p->box_x - 2, sx - rx));
    int ty0 = 4 * (int)floorf(0.25f * ec_maxf(p->box_y - 2, sy - ry));
    float tx1 = ec_minf(p->box_x + p->box_w + 1, sx + rx);
    float ty1 = ec_minf(p->box_y + p->box_h + 1, sy + ry);
    float r = (fabsf(co) + fabsf(si)) * (EC_BLOCK / 2) + 2;
    for (int ty = ty0; ty < ty1; ty += EC_BLOCK) {
        for (int tx = tx0; tx < tx1; tx += EC_BLOCK) {
            float dx = (float)tx + EC_BLOCK / 2 - cx;
            float dy = (float)ty + EC_BLOCK / 2 - cy;
            float mx = cx + (co * dx - si * dy);
            float my = cy + (co * dy + si * dx);
            int x0 = (int)ec_clampf(floorf(mx - r), 0.0f, (float)w);
            int y0 = (int)ec_clampf(floorf(my - r), 0.0f, (float)h);
            int x1 = (int)ec_clampf(ceilf(mx + r), 0.0f, (float)w);
            int y1 = (int)ec_clampf(ceilf(my + r), 0.0f, (float)h);
            if (x0 >= x1 || y0 >= y1) {
                continue;
            }
            ec_groove_params q = *p;
            q.box_x -= tx;
            q.box_y -= ty;
            q.sq_x -= tx;
            q.sq_y -= ty;
            q.plat_cx -= tx;
            q.plat_cy -= ty;
            q.grain_x = (uint32_t)tx;
            q.grain_y = (uint32_t)ty;
            memset(tile, 0, sizeof(tile));
            ec_groove_passes(EC_TILE, EC_TILE, &q, lut, atlas, tile);
            for (int y = y0; y < y1; ++y) {
                uint8_t *row = out + (size_t)y * (size_t)w * 4;
                float v = (float)y + 0.5f - cy;
                for (int x = x0; x < x1; ++x) {
                    float u = (float)x + 0.5f - cx;
                    float ix = cx + (co * u + si * v) - 0.5f;
                    float iy = cy + (co * v - si * u) - 0.5f;
                    if (ix >= tx && iy >= ty && ix < tx + EC_BLOCK && iy < ty + EC_BLOCK) {
                        ec_groove_sample(tile, ix - tx, iy - ty, row + (size_t)x * 4);
                    }
                }
            }
        }
    }
}
void gw_soft_groove(int w, int h, const gw_uniforms *u, const uint8_t *atlas, uint8_t *out) {
    if (w <= 0 || h <= 0 || u == NULL || out == NULL) {
        return;
    }
    ec_groove_params p = {0};
    if (!ec_decode_groove(u, atlas, &p)) {
        return;
    }
    if (!ec_raster_bounds(p.box_x, p.box_y, p.box_w, p.box_h)) {
        return;
    }
    ec_vinyl_sample lut[EC_VINYL_LUT_N];
    ec_build_vinyl_lut(&p, lut);
    float turn = ec_finite(u->params[136][0], 0.0f);
    if (turn != 0.0f) {
        ec_groove_turn(w, h, &p, lut, atlas, turn, out);
    } else {
        ec_groove_passes(w, h, &p, lut, atlas, out);
    }
}
