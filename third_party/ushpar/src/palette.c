#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error "palette.c requires IEEE-754 arithmetic without -ffast-math"
#endif

#include <ushpar/palette.h>

#include <math.h>
#include <stddef.h>
#include <stdint.h>

enum {
    PAL_MAX_SAMPLES = 2025,
    PAL_HUE_BINS = 36,
    PAL_MAX_PEAKS = 6,
    PAL_GAMUT_STEPS = 16,
};

static const float PAL_PI = 3.14159265358979323846f;
static const float PAL_TAU = 6.28318530717958647692f;
static const float PAL_DEG = 0.01745329251994329577f;
static const float PAL_WARM_POLE = 52.0f * 0.01745329251994329577f;
static const float PAL_MONO_CHROMA = 0.011f;

/* IEC 61966-2-1 exact sRGB-to-linear lookup table for 8-bit channel values. */
static const float PAL_SRGB_LUT[256] = {
    0.00000000f, 0.00030353f, 0.00060705f, 0.00091058f, 0.00121411f, 0.00151763f, 0.00182116f, 0.00212469f, 0.00242822f,
    0.00273174f, 0.00303527f, 0.00334654f, 0.00367651f, 0.00402472f, 0.00439144f, 0.00477695f, 0.00518152f, 0.00560539f,
    0.00604883f, 0.00651209f, 0.00699541f, 0.00749903f, 0.00802319f, 0.00856813f, 0.00913406f, 0.00972122f, 0.01032982f,
    0.01096009f, 0.01161225f, 0.01228649f, 0.01298303f, 0.01370208f, 0.01444384f, 0.01520851f, 0.01599629f, 0.01680738f,
    0.01764195f, 0.01850022f, 0.01938236f, 0.02028856f, 0.02121901f, 0.02217388f, 0.02315337f, 0.02415763f, 0.02518686f,
    0.02624122f, 0.02732089f, 0.02842604f, 0.02955683f, 0.03071344f, 0.03189603f, 0.03310477f, 0.03433981f, 0.03560131f,
    0.03688945f, 0.03820437f, 0.03954624f, 0.04091520f, 0.04231141f, 0.04373503f, 0.04518620f, 0.04666509f, 0.04817182f,
    0.04970657f, 0.05126946f, 0.05286065f, 0.05448028f, 0.05612849f, 0.05780543f, 0.05951124f, 0.06124605f, 0.06301002f,
    0.06480327f, 0.06662594f, 0.06847817f, 0.07036010f, 0.07227185f, 0.07421357f, 0.07618538f, 0.07818742f, 0.08021982f,
    0.08228271f, 0.08437621f, 0.08650046f, 0.08865559f, 0.09084171f, 0.09305896f, 0.09530747f, 0.09758735f, 0.09989873f,
    0.10224173f, 0.10461648f, 0.10702310f, 0.10946171f, 0.11193243f, 0.11443537f, 0.11697067f, 0.11953843f, 0.12213877f,
    0.12477182f, 0.12743768f, 0.13013648f, 0.13286832f, 0.13563333f, 0.13843162f, 0.14126329f, 0.14412847f, 0.14702727f,
    0.14995979f, 0.15292615f, 0.15592646f, 0.15896084f, 0.16202938f, 0.16513219f, 0.16826940f, 0.17144110f, 0.17464740f,
    0.17788842f, 0.18116424f, 0.18447499f, 0.18782077f, 0.19120168f, 0.19461783f, 0.19806932f, 0.20155625f, 0.20507874f,
    0.20863687f, 0.21223076f, 0.21586050f, 0.21952620f, 0.22322796f, 0.22696587f, 0.23074005f, 0.23455058f, 0.23839757f,
    0.24228112f, 0.24620133f, 0.25015828f, 0.25415209f, 0.25818285f, 0.26225066f, 0.26635560f, 0.27049779f, 0.27467731f,
    0.27889426f, 0.28314874f, 0.28744084f, 0.29177065f, 0.29613827f, 0.30054379f, 0.30498731f, 0.30946892f, 0.31398871f,
    0.31854678f, 0.32314321f, 0.32777810f, 0.33245154f, 0.33716362f, 0.34191442f, 0.34670406f, 0.35153260f, 0.35640014f,
    0.36130678f, 0.36625260f, 0.37123768f, 0.37626212f, 0.38132601f, 0.38642943f, 0.39157248f, 0.39675523f, 0.40197778f,
    0.40724021f, 0.41254261f, 0.41788507f, 0.42326767f, 0.42869050f, 0.43415364f, 0.43965717f, 0.44520119f, 0.45078578f,
    0.45641102f, 0.46207700f, 0.46778380f, 0.47353150f, 0.47932018f, 0.48514994f, 0.49102085f, 0.49693300f, 0.50288646f,
    0.50888132f, 0.51491767f, 0.52099557f, 0.52711513f, 0.53327640f, 0.53947949f, 0.54572446f, 0.55201140f, 0.55834039f,
    0.56471151f, 0.57112483f, 0.57758044f, 0.58407842f, 0.59061884f, 0.59720179f, 0.60382734f, 0.61049557f, 0.61720656f,
    0.62396039f, 0.63075714f, 0.63759687f, 0.64447968f, 0.65140564f, 0.65837482f, 0.66538730f, 0.67244316f, 0.67954247f,
    0.68668531f, 0.69387176f, 0.70110189f, 0.70837578f, 0.71569350f, 0.72305513f, 0.73046074f, 0.73791041f, 0.74540421f,
    0.75294222f, 0.76052450f, 0.76815115f, 0.77582222f, 0.78353779f, 0.79129794f, 0.79910274f, 0.80695226f, 0.81484657f,
    0.82278575f, 0.83076988f, 0.83879901f, 0.84687323f, 0.85499261f, 0.86315721f, 0.87136712f, 0.87962240f, 0.88792312f,
    0.89626935f, 0.90466117f, 0.91309865f, 0.92158186f, 0.93011086f, 0.93868573f, 0.94730654f, 0.95597335f, 0.96468625f,
    0.97344529f, 0.98225055f, 0.99110210f, 1.00000000f,
};

typedef struct oklab {
    float l;
    float a;
    float b;
} oklab;

typedef struct hue_bin {
    float sal_w;
    float area_w;
    float sum_l;
    float sum_a;
    float sum_b;
    float sum_c;
} hue_bin;

typedef struct hue_peak {
    float hue;
    float chroma;
    float lightness;
    float strength;
    float area_share;
    float warmth;
} hue_peak;

typedef struct role_choice {
    float h_warm;
    float h_cool;
    float c_warm_src;
    float c_cool_src;
    float l_warm_src;
    float l_cool_src;
    float warm_scale;
    float cool_scale;
} role_choice;

typedef struct image_stats {
    float total_alpha;
    float total_w;
    float sum_l;
    float sum_l2;
    float sum_a;
    float sum_b;
    float sum_c;
    float sum_c2;
    float dark_cw;
    float dark_ca;
    float dark_cb;
    float bright_cw;
    float bright_ca;
    float bright_cb;
    hue_bin bins[PAL_HUE_BINS];
} image_stats;

static float clampf(float x, float lo, float hi) {
    if (x < lo) {
        return lo;
    }
    if (x > hi) {
        return hi;
    }
    return x;
}

static float smoothstepf(float edge0, float edge1, float x) {
    float t = clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static float wrap_angle(float rad) {
    float r = fmodf(rad, PAL_TAU);
    if (r < 0.0f) {
        r += PAL_TAU;
    }
    return r;
}

static float signed_angle_diff(float from, float to) {
    float d = fmodf(to - from + PAL_PI, PAL_TAU);
    if (d < 0.0f) {
        d += PAL_TAU;
    }
    return d - PAL_PI;
}

static float lerp_angle(float a, float b, float t) {
    return wrap_angle(a + signed_angle_diff(a, b) * t);
}

static float hue_warmth(float hue) {
    return cosf(hue - PAL_WARM_POLE);
}

static oklab rgb_to_oklab(float r, float g, float b) {
    float l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
    float m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
    float s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;
    float l_ = cbrtf(fmaxf(l, 0.0f));
    float m_ = cbrtf(fmaxf(m, 0.0f));
    float s_ = cbrtf(fmaxf(s, 0.0f));
    oklab out = {
        .l = 0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_,
        .a = 1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_,
        .b = 0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_,
    };
    return out;
}

static void oklab_to_rgb_raw(float l_in, float a, float b, float rgb[3]) {
    float l_ = l_in + 0.3963377774f * a + 0.2158037573f * b;
    float m_ = l_in - 0.1055613458f * a - 0.0638541728f * b;
    float s_ = l_in - 0.0894841775f * a - 1.2914855480f * b;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    rgb[0] = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    rgb[1] = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    rgb[2] = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
}

static bool rgb_in_gamut(const float rgb[3]) {
    return rgb[0] >= 0.0f && rgb[0] <= 1.0f && rgb[1] >= 0.0f && rgb[1] <= 1.0f && rgb[2] >= 0.0f && rgb[2] <= 1.0f;
}

/* Hue- and lightness-preserving binary search to linear sRGB gamut boundary. */
static void oklch_to_linear_rgb(float l_in, float c_in, float hue, float out[3]) {
    float l = clampf(l_in, 0.0f, 1.0f);
    float c = fmaxf(c_in, 0.0f);
    float ca = cosf(hue);
    float sb = sinf(hue);

    float rgb[3];
    oklab_to_rgb_raw(l, c * ca, c * sb, rgb);
    if (!rgb_in_gamut(rgb)) {
        float lo = 0.0f;
        float hi = c;
        for (int i = 0; i < PAL_GAMUT_STEPS; i++) {
            float mid = 0.5f * (lo + hi);
            oklab_to_rgb_raw(l, mid * ca, mid * sb, rgb);
            if (rgb_in_gamut(rgb)) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        oklab_to_rgb_raw(l, lo * ca, lo * sb, rgb);
    }

    out[0] = clampf(rgb[0], 0.0f, 1.0f);
    out[1] = clampf(rgb[1], 0.0f, 1.0f);
    out[2] = clampf(rgb[2], 0.0f, 1.0f);
}

static float lift_chroma(float c_src, float color_blend) {
    float lifted = 0.022f + 0.205f * (c_src / (c_src + 0.068f));
    return 0.011f + (lifted - 0.011f) * color_blend;
}

static void compute_sample_grid(int width, int height, int *out_gx, int *out_gy) {
    uint64_t total = (uint64_t)width * (uint64_t)height;
    if (total <= (uint64_t)PAL_MAX_SAMPLES) {
        *out_gx = width;
        *out_gy = height;
        return;
    }

    double scale = sqrt((double)PAL_MAX_SAMPLES / (double)total);
    int gx = (int)floor((double)width * scale + 0.5);
    int gy = (int)floor((double)height * scale + 0.5);
    if (gx < 1) {
        gx = 1;
    }
    if (gy < 1) {
        gy = 1;
    }
    if (gx > width) {
        gx = width;
    }
    if (gy > height) {
        gy = height;
    }
    if (gx == 1) {
        gy = height < PAL_MAX_SAMPLES ? height : PAL_MAX_SAMPLES;
    } else if (gy == 1) {
        gx = width < PAL_MAX_SAMPLES ? width : PAL_MAX_SAMPLES;
    }
    while ((uint64_t)gx * (uint64_t)gy > (uint64_t)PAL_MAX_SAMPLES) {
        if (gx >= gy && gx > 1) {
            gx--;
        } else if (gy > 1) {
            gy--;
        } else {
            break;
        }
    }
    *out_gx = gx;
    *out_gy = gy;
}

static void accumulate_hue(image_stats *st, oklab lab, float c, float w) {
    float h = wrap_angle(atan2f(lab.b, lab.a));
    float d = lab.l - 0.56f;
    float l_gate = 0.28f + 0.72f / (1.0f + d * d * 7.5f);
    float c_half = sqrtf(c);
    float c_quarter = sqrtf(c_half);
    float w_area = w * c_half * c_quarter * l_gate;
    float w_sal = w * c * c_quarter * l_gate;

    float pos = h * ((float)PAL_HUE_BINS / PAL_TAU);
    int b0 = (int)floorf(pos) % PAL_HUE_BINS;
    if (b0 < 0) {
        b0 += PAL_HUE_BINS;
    }
    int b1 = (b0 + 1) % PAL_HUE_BINS;
    float frac = pos - floorf(pos);

    int idx[2] = {b0, b1};
    float split[2] = {1.0f - frac, frac};
    for (int k = 0; k < 2; k++) {
        hue_bin *bin = &st->bins[idx[k]];
        float ws = w_sal * split[k];
        float wa = w_area * split[k];
        bin->sal_w += ws;
        bin->area_w += wa;
        bin->sum_l += ws * lab.l;
        bin->sum_a += ws * lab.a;
        bin->sum_b += ws * lab.b;
        bin->sum_c += ws * c;
    }
}

static void sample_image(const uint8_t *rgba, int width, int height, size_t stride, int gx, int gy, image_stats *st) {
    for (int iy = 0; iy < gy; iy++) {
        size_t sy = (size_t)(((uint64_t)iy * 2u + 1u) * (uint64_t)height / ((uint64_t)gy * 2u));
        float ny = gy > 1 ? (2.0f * (float)iy / (float)(gy - 1) - 1.0f) : 0.0f;
        const uint8_t *row = rgba + sy * stride;

        for (int ix = 0; ix < gx; ix++) {
            size_t sx = (size_t)(((uint64_t)ix * 2u + 1u) * (uint64_t)width / ((uint64_t)gx * 2u));
            const uint8_t *px = row + sx * 4u;
            uint8_t a8 = px[3];
            if (a8 == 0) {
                continue;
            }

            float alpha = (float)a8 * (1.0f / 255.0f);
            float nx = gx > 1 ? (2.0f * (float)ix / (float)(gx - 1) - 1.0f) : 0.0f;
            float spatial = 0.72f + 0.28f * (1.0f - 0.5f * (nx * nx + ny * ny));
            float w = alpha * spatial;

            oklab lab = rgb_to_oklab(PAL_SRGB_LUT[px[0]], PAL_SRGB_LUT[px[1]], PAL_SRGB_LUT[px[2]]);
            float c = sqrtf(lab.a * lab.a + lab.b * lab.b);

            st->total_alpha += alpha;
            st->total_w += w;
            st->sum_l += w * lab.l;
            st->sum_l2 += w * lab.l * lab.l;
            st->sum_a += w * lab.a;
            st->sum_b += w * lab.b;
            st->sum_c += w * c;
            st->sum_c2 += w * c * c;

            float wd = w * (1.0f - smoothstepf(0.14f, 0.52f, lab.l)) * (0.04f + c);
            st->dark_cw += wd;
            st->dark_ca += wd * lab.a;
            st->dark_cb += wd * lab.b;

            float wb = w * smoothstepf(0.46f, 0.84f, lab.l) * (0.04f + c);
            st->bright_cw += wb;
            st->bright_ca += wb * lab.a;
            st->bright_cb += wb * lab.b;

            if (c > 0.004f) {
                accumulate_hue(st, lab, c, w);
            }
        }
    }
}

static void smooth_histogram(const image_stats *st, float smooth_sal[PAL_HUE_BINS], float smooth_area[PAL_HUE_BINS],
                             float *out_total_sal, float *out_total_area, float *out_max_sal) {
    static const float kernel[5] = {0.10f, 0.22f, 0.36f, 0.22f, 0.10f};
    float total_sal = 0.0f;
    float total_area = 0.0f;
    float max_sal = 0.0f;

    for (int i = 0; i < PAL_HUE_BINS; i++) {
        float s = 0.0f;
        float a = 0.0f;
        for (int k = -2; k <= 2; k++) {
            int j = (i + k + PAL_HUE_BINS) % PAL_HUE_BINS;
            s += st->bins[j].sal_w * kernel[k + 2];
            a += st->bins[j].area_w * kernel[k + 2];
        }
        smooth_sal[i] = s;
        smooth_area[i] = a;
        total_sal += st->bins[i].sal_w;
        total_area += st->bins[i].area_w;
        if (s > max_sal) {
            max_sal = s;
        }
    }
    *out_total_sal = total_sal;
    *out_total_area = total_area;
    *out_max_sal = max_sal;
}

static size_t extract_peaks(const image_stats *st, hue_peak peaks[PAL_MAX_PEAKS], float *out_total_sal) {
    float smooth_sal[PAL_HUE_BINS];
    float smooth_area[PAL_HUE_BINS];
    float total_sal = 0.0f;
    float total_area = 0.0f;
    float max_sal = 0.0f;
    smooth_histogram(st, smooth_sal, smooth_area, &total_sal, &total_area, &max_sal);
    *out_total_sal = total_sal;
    if (total_sal <= 1e-6f || max_sal <= 1e-6f) {
        return 0;
    }

    bool used[PAL_HUE_BINS] = {false};
    size_t count = 0;
    while (count < PAL_MAX_PEAKS) {
        int best = -1;
        float best_val = 0.0f;
        for (int i = 0; i < PAL_HUE_BINS; i++) {
            if (used[i]) {
                continue;
            }
            int prev = (i + PAL_HUE_BINS - 1) % PAL_HUE_BINS;
            int next = (i + 1) % PAL_HUE_BINS;
            if (smooth_sal[i] >= smooth_sal[prev] && smooth_sal[i] >= smooth_sal[next] && smooth_sal[i] > best_val) {
                best = i;
                best_val = smooth_sal[i];
            }
        }
        if (best < 0 || best_val < 0.04f * max_sal) {
            break;
        }
        for (int k = -2; k <= 2; k++) {
            used[(best + k + PAL_HUE_BINS) % PAL_HUE_BINS] = true;
        }

        float sw = 0.0f;
        float sa = 0.0f;
        float sb = 0.0f;
        float sl = 0.0f;
        float sc = 0.0f;
        for (int k = -1; k <= 1; k++) {
            int j = (best + k + PAL_HUE_BINS) % PAL_HUE_BINS;
            sw += st->bins[j].sal_w;
            sa += st->bins[j].sum_a;
            sb += st->bins[j].sum_b;
            sl += st->bins[j].sum_l;
            sc += st->bins[j].sum_c;
        }
        if (sw <= 1e-6f) {
            continue;
        }

        float h = wrap_angle(atan2f(sb, sa));
        peaks[count++] = (hue_peak){
            .hue = h,
            .chroma = sc / sw,
            .lightness = sl / sw,
            .strength = best_val / total_sal,
            .area_share = total_area > 1e-6f ? smooth_area[best] / total_area : 0.0f,
            .warmth = hue_warmth(h),
        };
    }
    return count;
}

static float derive_companion_hue(float base_hue, bool derive_cool) {
    float deg = base_hue / PAL_DEG;
    if (derive_cool) {
        float shift = (84.0f + 18.0f * fmaxf(0.0f, hue_warmth(base_hue))) * PAL_DEG;
        float sign = (deg >= 82.0f && deg <= 148.0f) ? 1.0f : -1.0f;
        return wrap_angle(base_hue + sign * shift);
    }

    float shift = (82.0f + 18.0f * fmaxf(0.0f, -hue_warmth(base_hue))) * PAL_DEG;
    float sign = (deg > 142.0f && deg < 198.0f) ? -1.0f : 1.0f;
    return wrap_angle(base_hue + sign * shift);
}

static bool pick_peak_pair(const hue_peak peaks[PAL_MAX_PEAKS], size_t count, size_t *out_warm, size_t *out_cool) {
    float best_score = -1.0f;
    size_t best_w = 0;
    size_t best_c = 0;
    float primary_str = peaks[0].strength;

    for (size_t i = 0; i < count; i++) {
        for (size_t j = i + 1; j < count; j++) {
            float dh = fabsf(signed_angle_diff(peaks[i].hue, peaks[j].hue));
            if (dh < 34.0f * PAL_DEG) {
                continue;
            }
            float min_str = fminf(peaks[i].strength, peaks[j].strength);
            float min_area = fminf(peaks[i].area_share, peaks[j].area_share);
            if (min_str < 0.08f * primary_str && min_area < 0.06f) {
                continue;
            }

            size_t wi = i;
            size_t ci = j;
            if (peaks[j].warmth > peaks[i].warmth + 1e-4f ||
                (fabsf(peaks[j].warmth - peaks[i].warmth) <= 1e-4f && peaks[j].lightness > peaks[i].lightness)) {
                wi = j;
                ci = i;
            }

            float sep_diff = (dh - 102.0f * PAL_DEG) / (68.0f * PAL_DEG);
            float sep_score = 0.55f + 0.45f / (1.0f + sep_diff * sep_diff);
            float polarity = clampf((peaks[wi].warmth - peaks[ci].warmth) * 0.5f, 0.0f, 1.0f);
            float split_bonus = (peaks[wi].warmth > 0.0f && peaks[ci].warmth < 0.0f) ? 1.25f : 1.0f;
            float presence =
                sqrtf(peaks[wi].strength * peaks[ci].strength) + 0.45f * (peaks[wi].strength + peaks[ci].strength);
            float dom_bonus = (wi == 0 || ci == 0) ? 1.20f : 0.90f;
            float score = presence * sep_score * (0.70f + 0.55f * polarity) * split_bonus * dom_bonus;

            if (score > best_score) {
                best_score = score;
                best_w = wi;
                best_c = ci;
            }
        }
    }

    if (best_score < 0.0f) {
        return false;
    }
    *out_warm = best_w;
    *out_cool = best_c;
    return true;
}

static role_choice select_warm_cool(const hue_peak peaks[PAL_MAX_PEAKS], size_t peak_count) {
    size_t wi = 0;
    size_t ci = 0;
    if (peak_count >= 2 && pick_peak_pair(peaks, peak_count, &wi, &ci)) {
        role_choice ch = {
            .h_warm = peaks[wi].hue,
            .h_cool = peaks[ci].hue,
            .c_warm_src = peaks[wi].chroma,
            .c_cool_src = peaks[ci].chroma,
            .l_warm_src = peaks[wi].lightness,
            .l_cool_src = peaks[ci].lightness,
            .warm_scale = 1.0f,
            .cool_scale = 1.0f,
        };
        float d = signed_angle_diff(ch.h_warm, ch.h_cool);
        float ad = fabsf(d);
        if (peaks[wi].warmth > 0.45f && peaks[ci].warmth > 0.45f && ad < 62.0f * PAL_DEG) {
            float push = fminf((62.0f * PAL_DEG - ad) * 0.45f, 16.0f * PAL_DEG);
            ch.h_cool = wrap_angle(ch.h_cool - push);
        } else if (peaks[wi].warmth < -0.45f && peaks[ci].warmth < -0.45f && ad < 58.0f * PAL_DEG) {
            float push = fminf((58.0f * PAL_DEG - ad) * 0.40f, 14.0f * PAL_DEG);
            ch.h_warm = wrap_angle(ch.h_warm + (d >= 0.0f ? -push : push));
        }
        return ch;
    }

    hue_peak p0 = peaks[0];
    if (p0.warmth >= 0.0f) {
        return (role_choice){
            .h_warm = p0.hue,
            .h_cool = derive_companion_hue(p0.hue, true),
            .c_warm_src = p0.chroma,
            .c_cool_src = p0.chroma,
            .l_warm_src = p0.lightness,
            .l_cool_src = p0.lightness,
            .warm_scale = 1.0f,
            .cool_scale = 0.86f,
        };
    }

    return (role_choice){
        .h_warm = derive_companion_hue(p0.hue, false),
        .h_cool = p0.hue,
        .c_warm_src = p0.chroma,
        .c_cool_src = p0.chroma,
        .l_warm_src = p0.lightness,
        .l_cool_src = p0.lightness,
        .warm_scale = 0.86f,
        .cool_scale = 1.0f,
    };
}

static usp_palette build_monochrome_palette(float mean_l, float l_std, float mean_a, float mean_b, float coverage,
                                            float chroma_norm) {
    float key = clampf((mean_l - 0.14f) / 0.72f, 0.0f, 1.0f);
    float dyn = clampf(l_std / 0.30f, 0.0f, 1.0f);
    float tint_c = sqrtf(mean_a * mean_a + mean_b * mean_b);
    float h_warm = 66.0f * PAL_DEG;
    float h_cool = 256.0f * PAL_DEG;
    float tint_bias = 0.0f;

    if (tint_c > 0.002f) {
        float h_tint = wrap_angle(atan2f(mean_b, mean_a));
        tint_bias = clampf((tint_c - 0.002f) / 0.009f, 0.0f, 1.0f);
        if (hue_warmth(h_tint) >= 0.0f) {
            h_warm = lerp_angle(h_warm, h_tint, 0.75f * tint_bias);
            h_cool = lerp_angle(h_cool, wrap_angle(h_tint - 125.0f * PAL_DEG), 0.45f * tint_bias);
        } else {
            h_cool = lerp_angle(h_cool, h_tint, 0.75f * tint_bias);
            h_warm = lerp_angle(h_warm, wrap_angle(h_tint + 125.0f * PAL_DEG), 0.45f * tint_bias);
        }
    }

    float c_scale = 0.75f + 0.50f * tint_bias;
    usp_palette pal = {
        .chroma = chroma_norm,
        .warmth = tint_c > 0.002f ? hue_warmth(atan2f(mean_b, mean_a)) * tint_bias * 0.35f : 0.0f,
        .luminance = clampf(mean_l, 0.0f, 1.0f),
        .coverage = clampf(coverage, 0.0f, 1.0f),
        .monochrome = true,
    };

    oklch_to_linear_rgb(0.252f + 0.048f * key, 0.010f * c_scale, h_cool, pal.dusk);
    oklch_to_linear_rgb(0.575f + 0.068f * key, 0.012f * c_scale, h_cool, pal.cool);
    oklch_to_linear_rgb(0.675f + 0.072f * key + 0.018f * dyn, 0.011f * c_scale, h_warm, pal.warm);
    oklch_to_linear_rgb(0.912f + 0.036f * key + 0.010f * dyn, 0.008f * c_scale, h_warm, pal.glint);
    return pal;
}

static float compute_artwork_warmth(const image_stats *st, float total_sal) {
    if (total_sal <= 1e-6f) {
        return 0.0f;
    }
    float w_sum = 0.0f;
    for (int i = 0; i < PAL_HUE_BINS; i++) {
        float bh = ((float)i + 0.5f) * (PAL_TAU / (float)PAL_HUE_BINS);
        w_sum += st->bins[i].sal_w * hue_warmth(bh);
    }
    return clampf(w_sum / total_sal, -1.0f, 1.0f);
}

static usp_palette build_chromatic_palette(const image_stats *st, const hue_peak peaks[PAL_MAX_PEAKS],
                                           size_t peak_count, float total_sal, float mean_l, float l_std, float rms_c,
                                           float coverage) {
    float key = clampf((mean_l - 0.14f) / 0.72f, 0.0f, 1.0f);
    float dyn = clampf(l_std / 0.30f, 0.0f, 1.0f);
    float color_blend = smoothstepf(0.008f, 0.022f, rms_c);
    role_choice ch = select_warm_cool(peaks, peak_count);

    float c_warm = lift_chroma(ch.c_warm_src, color_blend) * ch.warm_scale;
    float c_cool = lift_chroma(ch.c_cool_src, color_blend) * ch.cool_scale;
    float l_warm = clampf(0.68f + 0.08f * (ch.l_warm_src - 0.55f) + 0.045f * key, 0.65f, 0.80f);
    float l_cool = clampf(0.575f + 0.085f * (ch.l_cool_src - 0.50f) + 0.050f * key, 0.555f, 0.71f);

    float h_dusk = lerp_angle(ch.h_cool, ch.h_warm, 0.16f);
    if (st->dark_cw > 1e-5f) {
        float da = st->dark_ca / st->dark_cw;
        float db = st->dark_cb / st->dark_cw;
        float dc = sqrtf(da * da + db * db);
        if (dc > 0.014f) {
            h_dusk = lerp_angle(h_dusk, wrap_angle(atan2f(db, da)), 0.55f * smoothstepf(0.014f, 0.065f, dc));
        }
    }
    float l_dusk = clampf(0.252f + 0.052f * key, 0.250f, 0.308f);
    float c_dusk = clampf(0.42f * c_cool, 0.012f, 0.084f) * (0.25f + 0.75f * color_blend);

    float art_warmth = compute_artwork_warmth(st, total_sal);
    float h_glint = art_warmth < -0.35f ? lerp_angle(ch.h_warm, ch.h_cool, 0.38f) : ch.h_warm;
    if (st->bright_cw > 1e-5f) {
        float ba = st->bright_ca / st->bright_cw;
        float bb = st->bright_cb / st->bright_cw;
        float bc = sqrtf(ba * ba + bb * bb);
        if (bc > 0.014f) {
            h_glint = lerp_angle(h_glint, wrap_angle(atan2f(bb, ba)), 0.45f * smoothstepf(0.014f, 0.070f, bc));
        }
    }
    float l_glint = clampf(0.916f + 0.032f * key + 0.012f * dyn, 0.905f, 0.958f);
    float c_glint = clampf(0.24f * fmaxf(c_warm, c_cool), 0.012f, 0.058f) * (0.25f + 0.75f * color_blend);

    usp_palette pal = {
        .chroma = clampf(rms_c / 0.22f, 0.0f, 1.0f),
        .warmth = art_warmth,
        .luminance = clampf(mean_l, 0.0f, 1.0f),
        .coverage = clampf(coverage, 0.0f, 1.0f),
        .monochrome = false,
    };

    oklch_to_linear_rgb(l_dusk, c_dusk, h_dusk, pal.dusk);
    oklch_to_linear_rgb(l_warm, c_warm, ch.h_warm, pal.warm);
    oklch_to_linear_rgb(l_cool, c_cool, ch.h_cool, pal.cool);
    oklch_to_linear_rgb(l_glint, c_glint, h_glint, pal.glint);
    return pal;
}

usp_palette usp_palette_default(void) {
    return build_monochrome_palette(0.32f, 0.18f, 0.0f, 0.0f, 0.0f, 0.0f);
}

bool usp_palette_from_rgba(const uint8_t *rgba, int width, int height, size_t stride, usp_palette *out) {
    if (rgba == NULL || out == NULL || width <= 0 || height <= 0) {
        return false;
    }
    if ((size_t)width > SIZE_MAX / 4u) {
        return false;
    }
    size_t row_bytes = (size_t)width * 4u;
    size_t eff_stride = stride == 0 ? row_bytes : stride;
    if (eff_stride < row_bytes) {
        return false;
    }
    if (height > 1 && (size_t)(height - 1) > (SIZE_MAX - row_bytes) / eff_stride) {
        return false;
    }

    int gx = 0;
    int gy = 0;
    compute_sample_grid(width, height, &gx, &gy);

    image_stats st = {0};
    sample_image(rgba, width, height, eff_stride, gx, gy, &st);

    if (st.total_w <= 1e-6f) {
        *out = usp_palette_default();
        return true;
    }

    float inv_w = 1.0f / st.total_w;
    float mean_l = st.sum_l * inv_w;
    float var_l = fmaxf(0.0f, st.sum_l2 * inv_w - mean_l * mean_l);
    float l_std = sqrtf(var_l);
    float mean_a = st.sum_a * inv_w;
    float mean_b = st.sum_b * inv_w;
    float rms_c = sqrtf(fmaxf(0.0f, st.sum_c2 * inv_w));
    float coverage = st.total_alpha / (float)((uint64_t)gx * (uint64_t)gy);
    float chroma_norm = clampf(rms_c / 0.22f, 0.0f, 1.0f);

    if (rms_c < PAL_MONO_CHROMA) {
        *out = build_monochrome_palette(mean_l, l_std, mean_a, mean_b, coverage, chroma_norm);
        return true;
    }

    hue_peak peaks[PAL_MAX_PEAKS];
    float total_sal = 0.0f;
    size_t peak_count = extract_peaks(&st, peaks, &total_sal);
    if (peak_count == 0) {
        *out = build_monochrome_palette(mean_l, l_std, mean_a, mean_b, coverage, chroma_norm);
        return true;
    }

    *out = build_chromatic_palette(&st, peaks, peak_count, total_sal, mean_l, l_std, rms_c, coverage);
    return true;
}
