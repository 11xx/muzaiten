#ifndef SUHUSH_PREFIX_H
#define SUHUSH_PREFIX_H

#ifndef SUHUSH_PREFIX
#ifdef GISHUR_BASE_PREFIX
#define SUHUSH_PREFIX GISHUR_BASE_PREFIX
#else
#define SUHUSH_PREFIX suhush_
#endif
#endif

#define SUHUSH_CAT_RAW(a, b) a##b
#define SUHUSH_CAT(a, b) SUHUSH_CAT_RAW(a, b)
#define SUHUSH_SYM(name) SUHUSH_CAT(SUHUSH_PREFIX, name)

#ifndef SUHUSH_API
#define SUHUSH_API
#endif

#ifdef __cplusplus
#define SUHUSH_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define SUHUSH_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#endif
