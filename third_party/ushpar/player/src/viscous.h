#ifndef GW_VISCOUS_H
#define GW_VISCOUS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Damped viscous 1D wave solver for 256 glass fins over normalized x in [0, 1].
 *
 * Standing rules:
 * - Zero-initializing a gw_viscous struct (`= {0}`) yields the exact resting state
 *   produced by gw_viscous_reset. No heap allocation or teardown is required.
 * - All borrowed pointers are valid only for the duration of the call.
 * - Passing NULL for `s` is a safe no-op (gw_viscous_sample returns 0.0f;
 *   gw_viscous_rest returns true).
 * - Positions `x` and impulse `strength` are clamped to [0, 1]; non-finite inputs
 *   are ignored or treated as zero.
 * - Displacements returned by gw_viscous_sample are signed values in [-1, 1]
 *   centered about zero, decaying to exact 0.0f after silence.
 * - Instances carry no shared mutable state; distinct instances are thread-safe.
 */

enum {
    GW_VISCOUS_NODES = 256,
    GW_VISCOUS_BANDS = 32,
};

typedef struct gw_viscous {
    float disp[GW_VISCOUS_NODES];
    float vel[GW_VISCOUS_NODES];
    float env_fast[GW_VISCOUS_BANDS];
    float env_slow[GW_VISCOUS_BANDS];
    double accum;
    double phase;
    bool active;
} gw_viscous;

/* Flushes all wave, envelope, and time state to exact zero rest (e.g. on seek). */
void gw_viscous_reset(gw_viscous *s);

/* Advances the solver by `dt` seconds. NULL `bands` denotes silence; values are 0..1, low on left. */
void gw_viscous_step(gw_viscous *s, double dt, const float bands[GW_VISCOUS_BANDS]);

/* Injects a smooth traveling impulse centered at normalized `x` in [0, 1] with `strength` in [0, 1]. */
void gw_viscous_impulse(gw_viscous *s, float x, float strength);

/* Samples signed displacement in [-1, 1] at normalized position `x` in [0, 1]. */
float gw_viscous_sample(const gw_viscous *s, float x);

/* Returns true when the wave and all envelopes have settled to exact zero. */
bool gw_viscous_rest(const gw_viscous *s);

#ifdef __cplusplus
}
#endif

#endif
