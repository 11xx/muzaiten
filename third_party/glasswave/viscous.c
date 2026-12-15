#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "viscous.c requires IEEE-754 finite math (disable -ffast-math)"
#endif

#include "viscous.h"

#include <assert.h>
#include <math.h>
#include <stddef.h>

static const double GW_FIXED_DT = 1.0 / 240.0;
static const double GW_STEP_EPS = 1.0e-12;
static const double GW_MAX_ACTIVE_DT = 0.25;
static const double GW_SILENT_FLUSH_DT = 8.0;
static const double GW_BREATH_HZ = 0.14;

static const double GW_TWO_PI = 6.28318530717958647692;
static const float GW_WAVE_SPEED = 0.56f;
static const float GW_VISCOSITY = 0.0038f;
static const float GW_STIFFNESS = 10.5f;
static const float GW_DAMPING = 3.8f;

static const float GW_ENV_FAST_ALPHA = 0.10384f;
static const float GW_ENV_SLOW_ALPHA = 0.01294f;

static const float GW_FLUX_DEADZONE = 0.095f;
static const float GW_FLUX_KNEE = 0.12f;
static const float GW_GAIN_CONTRAST = 12.0f;
static const float GW_GAIN_BREATH = 4.4f;
static const float GW_GAIN_FLUX = 82.0f;

static const float GW_IMPULSE_SIGMA = 0.042f;
static const float GW_IMPULSE_GAIN = 5.2f;
static const float GW_MAX_VEL = 14.0f;
static const float GW_SOFT_KNEE = 0.65f;

static const float GW_REST_DISP_EPS = 1.0e-4f;
static const float GW_REST_VEL_EPS = 2.0e-4f;
static const float GW_REST_ENV_EPS = 1.0e-4f;
static const float GW_DENORM_EPS = 1.0e-12f;

static float clampf(float v, float lo, float hi) {
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static float sanitize_unit(float v) {
    if (!isfinite(v) || v <= 0.0f) {
        return 0.0f;
    }
    if (v >= 1.0f) {
        return 1.0f;
    }
    return v;
}

static float soft_limit(float v) {
    float mag = fabsf(v);
    if (mag <= GW_SOFT_KNEE) {
        return v;
    }
    float span = 1.0f - GW_SOFT_KNEE;
    float excess = (mag - GW_SOFT_KNEE) / span;
    float limited = GW_SOFT_KNEE + span * tanhf(excess);
    return (v < 0.0f) ? -limited : limited;
}

static float band_weight(size_t idx) {
    float t = (float)idx / (float)(GW_VISCOUS_BANDS - 1);
    return 1.0f - 0.38f * t * (0.45f + 0.55f * t);
}

static void smooth_bands_5tap(const float in[GW_VISCOUS_BANDS], float out[GW_VISCOUS_BANDS]) {
    for (size_t i = 0; i < GW_VISCOUS_BANDS; ++i) {
        size_t im2 = (i >= 2) ? (i - 2) : 0;
        size_t im1 = (i >= 1) ? (i - 1) : 0;
        size_t ip1 = (i + 1 < GW_VISCOUS_BANDS) ? (i + 1) : (GW_VISCOUS_BANDS - 1);
        size_t ip2 = (i + 2 < GW_VISCOUS_BANDS) ? (i + 2) : (GW_VISCOUS_BANDS - 1);
        out[i] = (in[im2] + 4.0f * in[im1] + 6.0f * in[i] + 4.0f * in[ip1] + in[ip2]) * 0.0625f;
    }
}

static float catmull_rom(float p0, float p1, float p2, float p3, float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    float a = 2.0f * p1;
    float b = p2 - p0;
    float c = 2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3;
    float d = -p0 + 3.0f * p1 - 3.0f * p2 + p3;
    return 0.5f * (a + b * t + c * t2 + d * t3);
}

static float sample_band_curve(const float curve[GW_VISCOUS_BANDS], float u) {
    size_t idx = (size_t)u;
    if (idx >= GW_VISCOUS_BANDS - 1) {
        return curve[GW_VISCOUS_BANDS - 1];
    }
    float frac = u - (float)idx;
    size_t i0 = (idx > 0) ? (idx - 1) : 0;
    size_t i1 = idx;
    size_t i2 = idx + 1;
    size_t i3 = (idx + 2 < GW_VISCOUS_BANDS) ? (idx + 2) : (GW_VISCOUS_BANDS - 1);
    return catmull_rom(curve[i0], curve[i1], curve[i2], curve[i3], frac);
}

static float update_envelopes(gw_viscous *s, const float raw[GW_VISCOUS_BANDS], float bed_smooth[GW_VISCOUS_BANDS],
                              float flux_smooth[GW_VISCOUS_BANDS]) {
    float fast_weighted[GW_VISCOUS_BANDS];
    float slow_weighted[GW_VISCOUS_BANDS];
    float fast_smooth[GW_VISCOUS_BANDS];
    float max_env = 0.0f;

    for (size_t b = 0; b < GW_VISCOUS_BANDS; ++b) {
        float x = raw[b];
        float ef = s->env_fast[b] + GW_ENV_FAST_ALPHA * (x - s->env_fast[b]);
        float es = s->env_slow[b] + GW_ENV_SLOW_ALPHA * (x - s->env_slow[b]);
        s->env_fast[b] = (ef > GW_DENORM_EPS) ? ef : 0.0f;
        s->env_slow[b] = (es > GW_DENORM_EPS) ? es : 0.0f;

        if (s->env_fast[b] > max_env) {
            max_env = s->env_fast[b];
        }
        if (s->env_slow[b] > max_env) {
            max_env = s->env_slow[b];
        }

        float w = band_weight(b);
        fast_weighted[b] = w * s->env_fast[b];
        slow_weighted[b] = w * s->env_slow[b];
    }

    smooth_bands_5tap(fast_weighted, fast_smooth);
    smooth_bands_5tap(slow_weighted, bed_smooth);

    for (size_t b = 0; b < GW_VISCOUS_BANDS; ++b) {
        float excess = (fast_smooth[b] - bed_smooth[b]) - GW_FLUX_DEADZONE;
        flux_smooth[b] = (excess > 0.0f) ? (excess * excess / (excess + GW_FLUX_KNEE)) : 0.0f;
    }

    return max_env;
}

static void build_force(gw_viscous *s, const float bed_curve[GW_VISCOUS_BANDS],
                        const float flux_curve[GW_VISCOUS_BANDS], float force[GW_VISCOUS_NODES]) {
    float bed_nodes[GW_VISCOUS_NODES];
    float flux_nodes[GW_VISCOUS_NODES];
    float bed_sum = 0.0f;
    float flux_sum = 0.0f;
    float inv_nm1 = 1.0f / (float)(GW_VISCOUS_NODES - 1);
    float band_scale = (float)(GW_VISCOUS_BANDS - 1) * inv_nm1;

    for (size_t i = 0; i < GW_VISCOUS_NODES; ++i) {
        float u = (float)i * band_scale;
        float b = sample_band_curve(bed_curve, u);
        float f = sample_band_curve(flux_curve, u);
        bed_nodes[i] = (b > 0.0f) ? b : 0.0f;
        flux_nodes[i] = (f > 0.0f) ? f : 0.0f;
        bed_sum += bed_nodes[i];
        flux_sum += flux_nodes[i];
    }

    float inv_n = 1.0f / (float)GW_VISCOUS_NODES;
    float bed_mean = bed_sum * inv_n;
    float flux_mean = flux_sum * inv_n;
    if (bed_mean > GW_DENORM_EPS) {
        s->phase += GW_FIXED_DT * GW_BREATH_HZ;
        if (s->phase >= 1.0) {
            s->phase -= 1.0;
        }
    }

    const double dtheta = GW_TWO_PI / (double)(GW_VISCOUS_NODES - 1);
    const double c1_step = cos(dtheta);
    const double s1_step = sin(dtheta);
    const double c2_step = cos(2.0 * dtheta);
    const double s2_step = sin(2.0 * dtheta);

    double c1 = cos(GW_TWO_PI * 2.0 * s->phase);
    double s1 = sin(GW_TWO_PI * 2.0 * s->phase);
    double c2 = cos(-GW_TWO_PI * s->phase);
    double s2 = sin(-GW_TWO_PI * s->phase);

    for (size_t i = 0; i < GW_VISCOUS_NODES; ++i) {
        float breath_wave = (float)(0.65 * s2 + 0.35 * s1);
        float f_contrast = GW_GAIN_CONTRAST * (bed_nodes[i] - bed_mean);
        float f_breath = GW_GAIN_BREATH * bed_mean * breath_wave;
        float f_flux = GW_GAIN_FLUX * (flux_nodes[i] - 0.25f * flux_mean);
        force[i] = f_contrast + f_breath + f_flux;

        double nc1 = c1 * c1_step - s1 * s1_step;
        double ns1 = s1 * c1_step + c1 * s1_step;
        double nc2 = c2 * c2_step - s2 * s2_step;
        double ns2 = s2 * c2_step + c2 * s2_step;
        c1 = nc1;
        s1 = ns1;
        c2 = nc2;
        s2 = ns2;
    }
}

static void solve_implicit_wave(gw_viscous *s, const float force[GW_VISCOUS_NODES], float *out_max_disp,
                                float *out_max_vel) {
    const float h = (float)GW_FIXED_DT;
    const float nm1 = (float)(GW_VISCOUS_NODES - 1);
    const float inv_dx2 = nm1 * nm1;
    const float c2_dx2 = GW_WAVE_SPEED * GW_WAVE_SPEED * inv_dx2;
    const float alpha = 1.0f + h * GW_DAMPING + h * h * GW_STIFFNESS;
    const float beta = h * (GW_VISCOSITY + h * GW_WAVE_SPEED * GW_WAVE_SPEED) * inv_dx2;
    const float bc_damp = h * GW_WAVE_SPEED * nm1;
    const float diag_mid = alpha + 2.0f * beta;
    const float diag_edge = alpha + beta + bc_damp;

    float rhs[GW_VISCOUS_NODES];
    float q[GW_VISCOUS_NODES];

    for (size_t i = 0; i < GW_VISCOUS_NODES; ++i) {
        float lap;
        if (i == 0) {
            lap = s->disp[1] - s->disp[0];
        } else if (i == GW_VISCOUS_NODES - 1) {
            lap = s->disp[GW_VISCOUS_NODES - 2] - s->disp[GW_VISCOUS_NODES - 1];
        } else {
            lap = s->disp[i - 1] - 2.0f * s->disp[i] + s->disp[i + 1];
        }
        rhs[i] = s->vel[i] + h * (c2_dx2 * lap - GW_STIFFNESS * s->disp[i] + force[i]);
    }

    float inv_piv = 1.0f / diag_edge;
    q[0] = beta * inv_piv;
    rhs[0] *= inv_piv;

    for (size_t i = 1; i < GW_VISCOUS_NODES; ++i) {
        float diag = (i == GW_VISCOUS_NODES - 1) ? diag_edge : diag_mid;
        inv_piv = 1.0f / (diag - beta * q[i - 1]);
        q[i] = beta * inv_piv;
        rhs[i] = (rhs[i] + beta * rhs[i - 1]) * inv_piv;
    }

    float max_d = 0.0f;
    float max_v = 0.0f;
    s->vel[GW_VISCOUS_NODES - 1] = clampf(rhs[GW_VISCOUS_NODES - 1], -GW_MAX_VEL, GW_MAX_VEL);
    for (size_t i = GW_VISCOUS_NODES - 1; i-- > 0;) {
        float v = rhs[i] + q[i] * s->vel[i + 1];
        s->vel[i] = clampf(v, -GW_MAX_VEL, GW_MAX_VEL);
    }

    for (size_t i = 0; i < GW_VISCOUS_NODES; ++i) {
        float v = (fabsf(s->vel[i]) > GW_DENORM_EPS) ? s->vel[i] : 0.0f;
        float d = s->disp[i] + h * v;
        d = (fabsf(d) > GW_DENORM_EPS) ? d : 0.0f;
        s->vel[i] = v;
        s->disp[i] = d;
        float ad = fabsf(d);
        float av = fabsf(v);
        if (ad > max_d) {
            max_d = ad;
        }
        if (av > max_v) {
            max_v = av;
        }
    }

    *out_max_disp = max_d;
    *out_max_vel = max_v;
}

static bool step_substep(gw_viscous *s, const float raw[GW_VISCOUS_BANDS], bool silent_input) {
    assert(s != NULL);

    float bed_smooth[GW_VISCOUS_BANDS];
    float flux_smooth[GW_VISCOUS_BANDS];
    float force[GW_VISCOUS_NODES];
    float max_env = update_envelopes(s, raw, bed_smooth, flux_smooth);

    build_force(s, bed_smooth, flux_smooth, force);

    float max_disp = 0.0f;
    float max_vel = 0.0f;
    solve_implicit_wave(s, force, &max_disp, &max_vel);

    if (silent_input && max_disp < GW_REST_DISP_EPS && max_vel < GW_REST_VEL_EPS && max_env < GW_REST_ENV_EPS) {
        gw_viscous_reset(s);
        return false;
    }
    return true;
}

void gw_viscous_reset(gw_viscous *s) {
    if (s == NULL) {
        return;
    }
    *s = (gw_viscous){0};
}

void gw_viscous_step(gw_viscous *s, double dt, const float bands[GW_VISCOUS_BANDS]) {
    if (s == NULL || !isfinite(dt) || dt <= 0.0) {
        return;
    }

    float raw[GW_VISCOUS_BANDS] = {0};
    bool silent_input = true;
    if (bands != NULL) {
        for (size_t b = 0; b < GW_VISCOUS_BANDS; ++b) {
            float v = sanitize_unit(bands[b]);
            raw[b] = v;
            if (v > 0.0f) {
                silent_input = false;
            }
        }
    }

    if (!s->active && silent_input) {
        return;
    }

    if (silent_input && dt >= GW_SILENT_FLUSH_DT) {
        gw_viscous_reset(s);
        return;
    }

    if (!silent_input) {
        s->active = true;
        if (dt > GW_MAX_ACTIVE_DT) {
            dt = GW_MAX_ACTIVE_DT;
        }
    }

    s->accum += dt;
    while (s->accum + GW_STEP_EPS >= GW_FIXED_DT) {
        s->accum -= GW_FIXED_DT;
        if (s->accum < 0.0) {
            s->accum = 0.0;
        }
        if (!step_substep(s, raw, silent_input)) {
            return;
        }
    }
}

void gw_viscous_impulse(gw_viscous *s, float x, float strength) {
    if (s == NULL || !isfinite(x) || !isfinite(strength)) {
        return;
    }
    float amp = sanitize_unit(strength);
    if (amp <= 0.0f) {
        return;
    }

    float center = clampf(x, 0.0f, 1.0f);
    float inv_nm1 = 1.0f / (float)(GW_VISCOUS_NODES - 1);
    float inv_2sigma2 = 0.5f / (GW_IMPULSE_SIGMA * GW_IMPULSE_SIGMA);
    float peak = GW_IMPULSE_GAIN * amp;

    for (size_t i = 0; i < GW_VISCOUS_NODES; ++i) {
        float pos = (float)i * inv_nm1;
        float dx = pos - center;
        float dv = peak * expf(-dx * dx * inv_2sigma2);
        if (dv > GW_DENORM_EPS) {
            s->vel[i] = clampf(s->vel[i] + dv, -GW_MAX_VEL, GW_MAX_VEL);
        }
    }
    s->active = true;
}

float gw_viscous_sample(const gw_viscous *s, float x) {
    if (s == NULL || !s->active || !isfinite(x)) {
        return 0.0f;
    }

    float pos = clampf(x, 0.0f, 1.0f);
    float u = pos * (float)(GW_VISCOUS_NODES - 1);
    size_t idx = (size_t)u;
    float rem = (float)s->accum;

    if (idx >= GW_VISCOUS_NODES - 1) {
        float edge = s->disp[GW_VISCOUS_NODES - 1] + rem * s->vel[GW_VISCOUS_NODES - 1];
        return clampf(soft_limit(edge), -1.0f, 1.0f);
    }

    float frac = u - (float)idx;
    size_t i0 = (idx > 0) ? (idx - 1) : 0;
    size_t i1 = idx;
    size_t i2 = idx + 1;
    size_t i3 = (idx + 2 < GW_VISCOUS_NODES) ? (idx + 2) : (GW_VISCOUS_NODES - 1);

    float p0 = s->disp[i0] + rem * s->vel[i0];
    float p1 = s->disp[i1] + rem * s->vel[i1];
    float p2 = s->disp[i2] + rem * s->vel[i2];
    float p3 = s->disp[i3] + rem * s->vel[i3];

    float val = catmull_rom(p0, p1, p2, p3, frac);
    return clampf(soft_limit(val), -1.0f, 1.0f);
}

bool gw_viscous_rest(const gw_viscous *s) {
    return (s == NULL) || !s->active;
}
