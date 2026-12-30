/* Every key that Keyboard settings can show must survive a save and a reload. */
#include "mzt_keybinds.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static int check(SDL_Keycode key, SDL_Keymod mod) {
    const mzt_key_seq seq = {.count = 1U, .key = {key}, .mod = {mzt_kb_norm_mod(key, mod)}};
    char name[64];
    mzt_kb_format_seq(&seq, name, sizeof(name));

    mzt_keybinds saved, loaded;
    mzt_keybinds_init_defaults(&saved);
    mzt_kb_set_action_override(&saved, MZT_KB_SCOPE_QUEUE, "clear_queue", &seq, 1);
    char *text = NULL;
    size_t len = 0U;
    char error[256] = "";
    assert(mzt_keybinds_format_dsl(&saved, &text, &len));
    assert(mzt_keybinds_parse_dsl(&loaded, text, len, error, sizeof(error)));
    free(text);
    mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
    const int count = mzt_kb_effective_keys(&loaded, MZT_KB_SCOPE_QUEUE, "clear_queue",
                                            keys, MZT_KB_MAX_KEYS_PER_ACTION);
    if (count == 1 && mzt_kb_seq_equals(&keys[0], &seq)) return 0;
    fprintf(stderr, "%s is lost after a reload\n", name);
    return 1;
}

int main(void) {
    int lost = 0;
    for (int i = 0; i < 12; ++i) {
        lost += check(SDLK_F1 + (SDL_Keycode)i, SDL_KMOD_NONE);
        lost += check(SDLK_F13 + (SDL_Keycode)i, SDL_KMOD_NONE);
        lost += check(SDLK_F13 + (SDL_Keycode)i, SDL_KMOD_CTRL);
    }
    /* Printable keys, including the letters of Latin layouts. */
    for (SDL_Keycode key = '!'; key < 0x250; ++key) {
        if ((key >= 'A' && key <= 'Z') || (key >= 0x7F && key < 0xA1)) continue;
        lost += check(key, SDL_KMOD_NONE);
    }
    mzt_key_seq out;
    assert(!mzt_kb_parse_seq("F0", &out) && !mzt_kb_parse_seq("F25", &out));
    if (lost != 0) return 1;
    puts("Key name checks passed");
    return 0;
}
