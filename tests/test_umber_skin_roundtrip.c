#include "mzt_skin.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "skin round trip line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

#define COLOR(name) {#name, offsetof(mzt_theme, name)}
static const struct {
    const char *name;
    size_t offset;
} colors[] = {
    COLOR(accent), COLOR(accent_hover), COLOR(accent_pressed), COLOR(folder_blue),
    COLOR(window_base), COLOR(status_bg), COLOR(chrome_elev), COLOR(popup_bg), COLOR(surface_mid),
    COLOR(surface_content), COLOR(input_bg), COLOR(table_header_bg), COLOR(recessed_dark),
    COLOR(row_alt), COLOR(row_hover), COLOR(row_selected), COLOR(album_card_selected), COLOR(row_playing),
    COLOR(seek_fill), COLOR(slider_trough), COLOR(tab_active_bg), COLOR(text_primary), COLOR(tab_active_text),
    COLOR(text_secondary), COLOR(text_muted), COLOR(hairline_dark), COLOR(border_subtle),
    COLOR(star_filled), COLOR(star_empty),
};

static int differences(const char *label, const mzt_theme *want, const mzt_theme *got) {
    int count = 0;
    for (size_t i = 0U; i < sizeof(colors) / sizeof(colors[0]); ++i) {
        uint32_t a, b;
        memcpy(&a, (const char *)want + colors[i].offset, sizeof(a));
        memcpy(&b, (const char *)got + colors[i].offset, sizeof(b));
        if (a == b) continue;
        fprintf(stderr, "%s %s changed from %08x to %08x\n", label, colors[i].name, a, b);
        ++count;
    }
    return count;
}

/* What the window has after saving a skin and starting again. */
static mzt_skin reload(const mzt_skin *skin) {
    char text[8192], err[256] = "";
    size_t len = mzt_skin_format(skin, text, sizeof(text));
    CHECK(len > 0U);
    mzt_skin loaded;
    mzt_skin_init_defaults(&loaded);
    if (!mzt_skin_parse(&loaded, text, len, "saved.skin", err, sizeof(err))) {
        fprintf(stderr, "a saved skin cannot be read: %s\n", err);
        abort();
    }
    return loaded;
}

int main(void) {
    mzt_skin skin;
    mzt_skin_init_defaults(&skin);
    mzt_skin loaded = reload(&skin);
    int changed = differences("light", &skin.light, &loaded.light) + differences("dark", &skin.dark, &loaded.dark);
    CHECK(changed == 0);
    CHECK(memcmp(&skin.geometry, &loaded.geometry, sizeof(skin.geometry)) == 0);
    CHECK(memcmp(&skin.type, &loaded.type, sizeof(skin.type)) == 0);
    CHECK((float)loaded.motion.scroll_friction == (float)skin.motion.scroll_friction);
    CHECK((float)loaded.motion.scroll_stop_sec == (float)skin.motion.scroll_stop_sec);

    /* A new value still colors everything that the token stands for. */
    char err[256] = "";
    static const char edit[] = "[dark]\naccent bg #aa5500\nrow selected #2a4468\nsurface bg #101418\n"
                               "[geometry]\nplayer height 62.5\n[type]\nbody size 12.25\n"
                               "[motion]\nscroll friction 0.14\nscroll stop 0.125\n";
    CHECK(mzt_skin_parse(&skin, edit, sizeof(edit) - 1U, "own.skin", err, sizeof(err)));
    CHECK(skin.dark.accent_hover == skin.dark.accent && skin.dark.folder_blue == skin.dark.accent);
    CHECK(skin.dark.album_card_selected == skin.dark.row_selected && skin.dark.input_bg == skin.dark.surface_content);
    loaded = reload(&skin);
    CHECK(differences("own dark", &skin.dark, &loaded.dark) == 0);
    CHECK(loaded.geometry.player_height == 62.5f && loaded.type.body_size == 12.25f);
    CHECK(loaded.motion.scroll_friction == skin.motion.scroll_friction);
    CHECK(loaded.motion.scroll_stop_sec == 0.125);

    /* Values right above the lower limits stay above them. */
    static const char low[] = "[motion]\nscroll friction 0.1000001\nscroll stop 0.01000001\n";
    CHECK(mzt_skin_parse(&skin, low, sizeof(low) - 1U, "own.skin", err, sizeof(err)));
    loaded = reload(&skin);
    CHECK(loaded.motion.scroll_friction == skin.motion.scroll_friction);
    CHECK(loaded.motion.scroll_stop_sec == skin.motion.scroll_stop_sec);
    return 0;
}
