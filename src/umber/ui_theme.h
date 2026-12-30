#ifndef MUZAITEN_UI_THEME_H
#define MUZAITEN_UI_THEME_H

#include "layout_config.h"

#include <gishur.h>
#include <umber.h>

#include <stdbool.h>
#include <stdint.h>

#define MZT_RGBA(r, g, b, a) \
    ((uint32_t)(r) | ((uint32_t)(g) << 8) | ((uint32_t)(b) << 16) | ((uint32_t)(a) << 24))

typedef struct mzt_theme {
    mzt_theme_id id;
    bool is_dark;

    /* Neutral Adwaita / charcoal surfaces */
    uint32_t window_base;       /* chrome_bg: #f6f5f4 light / #242424 dark */
    uint32_t popup_bg;          /* popup_bg:  #f9f8f7 light / #2e2e2e dark */
    uint32_t surface_content;   /* surface_base: #ffffff / #242424 */
    uint32_t row_alt;           /* surface_alt:  #f5f5f5 / #2b2b2b */
    uint32_t table_header_bg;   /* table_header_bg: #f1efee / #292929 */
    uint32_t recessed_dark;     /* recessed surface: #f1efee / #1f1f1f */
    uint32_t status_bg;
    uint32_t chrome_elev;
    uint32_t surface_mid;
    uint32_t tab_active_bg;     /* nav_active_pill: #dae5f2 / #263c5a */
    uint32_t tab_active_border;
    uint32_t tab_active_text;
    uint32_t input_bg;

    uint32_t btn_normal;
    uint32_t btn_hover;
    uint32_t btn_pressed;
    uint32_t btn_border;
    uint32_t seek_fill;         /* #6ea5e9 light / #3584e4 dark */
    uint32_t slider_trough;     /* #dadada light / #3e3e42 dark */
    uint32_t slider_trough_rim; /* #c4c4c5 light / #323236 dark */
    uint32_t slider_knob;
    uint32_t slider_knob_border;

    uint32_t accent;            /* #3584e4 */
    uint32_t accent_hover;
    uint32_t accent_pressed;
    uint32_t accent_inactive;
    uint32_t row_hover;
    uint32_t row_selected;
    uint32_t row_playing;
    uint32_t row_playing_text;
    uint32_t row_playing_secondary;
    uint32_t album_card_selected; /* #e2eefb light / #273e5c dark */

    uint32_t text_primary;      /* #242424 / #ebebeb */
    uint32_t text_on_accent;    /* #ffffff */
    uint32_t text_secondary;    /* #5e5c64 / #b5b5b5 */
    uint32_t text_muted;        /* #6c6c6c / #9c9c9c, at least 4.5:1 on every surface */
    uint32_t text_on_sel_secondary; /* >= 4.5:1 readability on row_selected */

    uint32_t hairline_dark;     /* separator: #dcdad8 / #1e1e1e */
    uint32_t hairline_light;
    uint32_t border_subtle;     /* #deddda / #3e3e42 */
    uint32_t scroll_thumb;
    uint32_t scroll_hover;

    uint32_t star_filled;       /* #333333 light / #cccccc dark */
    uint32_t star_empty;        /* #242424@110 light / #ebebeb@110 dark */
    uint32_t folder_blue;       /* #3584e4 */

    uint32_t ok_green;          /* status_good: #3fa05f */
    uint32_t ok_bg;
    uint32_t ok_text;
    uint32_t status_warn;       /* status_warn: #c98a2b */
    uint32_t err_red;           /* status_bad: #c64b4b */
    uint32_t err_bg;
    uint32_t err_text;
    uint32_t info_bg;
    uint32_t info_text;

    uint32_t sheet_scrim;
    uint32_t shadow_soft;
    uint32_t placeholder_bg;
    uint32_t placeholder_disc;
} mzt_theme;

/* Match the paint order of the selection and playback backgrounds. */
static inline uint32_t mzt_row_detail(const mzt_theme *theme, bool selected, bool playing, uint32_t normal) {
    if (selected) return theme->text_on_sel_secondary;
    return playing ? theme->row_playing_secondary : normal;
}

const mzt_theme *mzt_theme_get(mzt_theme_id id);

#endif
