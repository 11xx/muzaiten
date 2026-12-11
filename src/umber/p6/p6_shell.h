#ifndef P6_SHELL_H
#define P6_SHELL_H

#include "p6_controls.h"

#include <umber-shell/controls.h>

static inline p6_status p6_shell_status(ush_status status) {
    switch (status) {
    case USH_OK: return P6_OK;
    case USH_ERR_INVALID_ARG: return P6_ERR_INVALID_ARG;
    case USH_ERR_NO_MEMORY:
    case USH_ERR_OVERFLOW:
    case USH_ERR_CAPACITY: return P6_ERR_NO_CAPACITY;
    case USH_ERR_SYNTAX: return P6_ERR_INVALID_UTF8;
    case USH_ERR_DENIED: return P6_ERR_PROTECTED;
    case USH_ERR_IO:
    case USH_ERR_TIMEOUT:
    case USH_ERR_BUSY:
    case USH_ERR_UNAVAILABLE: return P6_ERR_IO;
    }
    return P6_ERR_INVALID_ARG;
}

static inline ush_key_event p6_shell_key(p6_key_event event) {
    static const ush_key keys[] = {
        [P6_KEY_NONE] = USH_KEY_NONE,
        [P6_KEY_BACKSPACE] = USH_KEY_BACKSPACE,
        [P6_KEY_DELETE] = USH_KEY_DELETE,
        [P6_KEY_LEFT] = USH_KEY_LEFT,
        [P6_KEY_RIGHT] = USH_KEY_RIGHT,
        [P6_KEY_UP] = USH_KEY_UP,
        [P6_KEY_DOWN] = USH_KEY_DOWN,
        [P6_KEY_HOME] = USH_KEY_HOME,
        [P6_KEY_END] = USH_KEY_END,
        [P6_KEY_ENTER] = USH_KEY_ENTER,
        [P6_KEY_SPACE] = USH_KEY_SPACE,
        [P6_KEY_ESCAPE] = USH_KEY_ESCAPE,
        [P6_KEY_TAB] = USH_KEY_TAB,
        [P6_KEY_A] = USH_KEY_A,
        [P6_KEY_C] = USH_KEY_C,
        [P6_KEY_X] = USH_KEY_X,
        [P6_KEY_V] = USH_KEY_V,
        [P6_KEY_PLUS] = USH_KEY_PLUS,
        [P6_KEY_MINUS] = USH_KEY_MINUS,
    };
    size_t index = (size_t)event.key;
    static_assert(P6_MOD_SHIFT == USH_MOD_SHIFT && P6_MOD_CTRL == USH_MOD_CTRL &&
                  P6_MOD_ALT == USH_MOD_ALT && P6_MOD_SUPER == USH_MOD_SUPER,
                  "Control modifier masks must match");
    return (ush_key_event){index < sizeof keys / sizeof *keys ? keys[index] : USH_KEY_NONE, event.mods};
}

static inline ush_rect p6_shell_rect(p6_rect rect) {
    return (ush_rect){rect.x, rect.y, rect.width, rect.height};
}

#endif
