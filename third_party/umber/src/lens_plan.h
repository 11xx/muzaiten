/* Pure zero-dependency lens backdrop planner shared by core.c and the public estimator API. */
#ifndef UMBER_LENS_PLAN_H
#define UMBER_LENS_PLAN_H

#include "umber.h"

umber_lens_turn umber_lens_turn_from_angle(float degrees, float cx, float cy);
void umber_lens_turned_bounds_f64(const umber_lens_turn *t, double x0, double y0, double x1, double y1, double out[4]);
bool umber_lens_take_is_copy_only(const umber_lens *lens, bool legacy_sizing, uint32_t faults);
bool umber_lens_take_has_rim_blur(const umber_lens *lens, float rim_softness, bool legacy_sizing, uint32_t faults);
bool umber_lens_take_needs_blur(const umber_lens *lens, float rim_softness, bool legacy_sizing, uint32_t faults);
uint64_t umber_lens_plan_geometry(float x, float y, float w, float h, const float radii[4], const umber_lens *lens,
                                  const umber_lens_turn *turned, float bulge, float rim_softness, bool legacy_sizing,
                                  bool mitred, uint32_t faults, umber_glass glass, uint32_t max_w, uint32_t max_h,
                                  umber_lens_estimate *out);

#endif
