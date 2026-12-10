#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "gishur requires IEEE-754 floating-point arithmetic; disable -ffast-math"
#endif

#ifndef GISHUR_BASE_PREFIX
#define GISHUR_BASE_PREFIX gishur_base_
#endif

#include "suhush/suhush.c"
#include "src/gishur.c"
#include "src/gishur_cache.c"
#include "src/gishur_hit.c"
#include "src/gishur_solve.c"
#include "src/gishur_tracks.c"
