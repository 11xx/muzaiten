#ifndef GW_TIMELINE_H
#define GW_TIMELINE_H

#include <float.h>
#include <math.h>
#include <stddef.h>

#include "glasswave.h"
#include "viscous.h"

enum {
    GW_TIMELINE_STRIDE = 16,
    GW_TIMELINE_CAPACITY = 320 * GW_TIMELINE_STRIDE,
};

typedef struct gw_motion_sample {
    double clock, step;
    float bands[GW_BANDS];
} gw_motion_sample;

typedef struct gw_timeline {
    gw_viscous checkpoints[GW_TIMELINE_CAPACITY / GW_TIMELINE_STRIDE];
    gw_motion_sample samples[GW_TIMELINE_CAPACITY];
    size_t first, count, selected;
} gw_timeline;

_Static_assert(sizeof(gw_timeline) <= 2 * 1024 * 1024, "motion history budget");

static void gw_timeline_clear(gw_timeline *t) {
    t->first = 0;
    t->count = 0;
}

static void gw_timeline_record(gw_timeline *t, const gw_viscous *before, double clock, double step,
                               const float *bands) {
    /* Evict whole runs so every retained input has its original checkpoint. */
    while (t->count >= GW_TIMELINE_STRIDE &&
           (t->count == GW_TIMELINE_CAPACITY || t->samples[t->first + GW_TIMELINE_STRIDE - 1].clock < clock - 10)) {
        t->first = (t->first + GW_TIMELINE_STRIDE) % GW_TIMELINE_CAPACITY;
        t->count -= GW_TIMELINE_STRIDE;
    }
    size_t i = (t->first + t->count) % GW_TIMELINE_CAPACITY;
    if (i % GW_TIMELINE_STRIDE == 0) {
        t->checkpoints[i / GW_TIMELINE_STRIDE] = *before;
    }
    gw_motion_sample *s = &t->samples[i];
    s->clock = clock;
    s->step = step;
    for (size_t j = 0; j < GW_BANDS; ++j) {
        float x = bands ? bands[j] : 0;
        s->bands[j] = isfinite(x) ? fminf(1, fmaxf(0, x)) : 0;
    }
    t->selected = i;
    ++t->count;
}

static void gw_timeline_restore(gw_timeline *t, double clock, gw_viscous *pose) {
    if (!t->count) {
        return;
    }
    /* Round trips through decimal step sizes can land just short of the recorded time. */
    size_t newest = (t->first + t->count - 1) % GW_TIMELINE_CAPACITY;
    clock = fmax(clock, t->samples[newest].clock - 10);
    clock += 8 * DBL_EPSILON * fmax(1, clock);
    size_t lo = 0, hi = t->count;
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (t->samples[(t->first + mid) % GW_TIMELINE_CAPACITY].clock <= clock) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    t->selected = (t->first + lo) % GW_TIMELINE_CAPACITY;
    size_t run = t->selected / GW_TIMELINE_STRIDE;
    *pose = t->checkpoints[run];
    for (size_t i = run * GW_TIMELINE_STRIDE; i <= t->selected; ++i) {
        const gw_motion_sample *s = &t->samples[i];
        gw_viscous_step(pose, s->step, s->bands);
    }
}

#endif
