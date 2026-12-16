#include "gw_program.h"
#include <stdatomic.h>

typedef void (*load_program)(gw_program *);
#ifdef GW_SINGLE_STYLE
void gw_load_single(gw_program *);
#else
void gw_load_glasswave(gw_program *);
void gw_load_sleeve(gw_program *);
void gw_load_groove(gw_program *);
void gw_load_aurora(gw_program *);
#endif

const gw_program *gw_builtin(gw_style style) {
#ifdef GW_SINGLE_STYLE
    if (style != GW_SINGLE_STYLE) {
        return NULL;
    }
    static const load_program load[] = {gw_load_single};
    size_t slot = 0;
#else
    size_t slot = style;
    static const load_program load[] = {gw_load_glasswave, gw_load_sleeve, gw_load_groove, gw_load_aurora};
    _Static_assert(sizeof load / sizeof load[0] == GW_STYLES, "Each built-in has one compiled program");
    if ((unsigned)style >= GW_STYLES) {
        return NULL;
    }

#endif
    /* Immutable after publication. A preview worker may be the first reader of
       a design. Its unused siblings occupy no initialized file pages. */
    static gw_program plans[sizeof load / sizeof load[0]];
    static atomic_int state[sizeof load / sizeof load[0]];
    enum { COLD, LOADING, READY };
    if (atomic_load_explicit(&state[slot], memory_order_acquire) != READY) {
        int expected = COLD;
        if (atomic_compare_exchange_strong(&state[slot], &expected, LOADING)) {
            load[slot](&plans[slot]);
            atomic_store_explicit(&state[slot], READY, memory_order_release);
        } else {
            while (atomic_load_explicit(&state[slot], memory_order_acquire) != READY) {
            }
        }
    }
    return &plans[slot];
}
