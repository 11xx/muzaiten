#include "ui_theme.h"

static const mzt_theme THEME_LIGHT = {
    .id = MZT_THEME_LIGHT,
    .is_dark = false,

    /* Exact live-sampled Qt Light Adwaita palette (QT_CLASSIC_REFSPEC.md Section 1) */
    .window_base         = MZT_RGBA(246, 245, 244, 255), /* #f6f5f4 chrome_bg */
    .popup_bg            = MZT_RGBA(249, 248, 247, 255), /* #f9f8f7 popup_bg */
    .surface_content     = MZT_RGBA(255, 255, 255, 255), /* #ffffff surface_base */
    .row_alt             = MZT_RGBA(245, 245, 245, 255), /* #f5f5f5 surface_alt */
    .table_header_bg     = MZT_RGBA(241, 239, 238, 255), /* #f1efee table_header_bg */
    .recessed_dark       = MZT_RGBA(241, 239, 238, 255), /* #f1efee */
    .status_bg           = MZT_RGBA(246, 245, 244, 255), /* #f6f5f4 */
    .chrome_elev         = MZT_RGBA(246, 245, 244, 255), /* #f6f5f4 */
    .surface_mid         = MZT_RGBA(249, 248, 247, 255), /* #f9f8f7 */
    .tab_active_bg       = MZT_RGBA(218, 229, 242, 255), /* #dae5f2 nav_active_pill */
    .tab_active_border   = MZT_RGBA(198, 214, 235, 255),
    .tab_active_text     = MZT_RGBA(36, 36, 36, 255),    /* #242424 */
    .input_bg            = MZT_RGBA(255, 255, 255, 255), /* #ffffff */

    .btn_normal          = MZT_RGBA(240, 239, 238, 255),
    .btn_hover           = MZT_RGBA(36, 36, 36, 18),     /* WindowText @ 0.07 */
    .btn_pressed         = MZT_RGBA(36, 36, 36, 34),
    .btn_border          = MZT_RGBA(205, 203, 200, 255),
    .seek_fill           = MZT_RGBA(110, 165, 233, 255), /* #6ea5e9 seek_fill */
    .slider_trough       = MZT_RGBA(218, 218, 218, 255), /* #dadada seek_trough */
    .slider_trough_rim   = MZT_RGBA(196, 196, 197, 255), /* #c4c4c5 */
    .slider_knob         = MZT_RGBA(252, 252, 252, 255),
    .slider_knob_border  = MZT_RGBA(182, 182, 184, 255),

    .accent              = MZT_RGBA(53, 132, 228, 255),  /* #3584e4 */
    .accent_hover        = MZT_RGBA(74, 147, 236, 255),
    .accent_pressed      = MZT_RGBA(40, 112, 200, 255),
    .accent_inactive     = MZT_RGBA(53, 132, 228, 36),
    .row_hover           = MZT_RGBA(0, 0, 0, 13),        /* neutral ink wash (non-blue) */
    .row_selected        = MZT_RGBA(198, 223, 252, 255), /* #c6dffc crisp blue selection */
    .row_playing         = MZT_RGBA(219, 244, 232, 255), /* #dbf4e8 emerald playing wash */
    .row_playing_text    = MZT_RGBA(20, 92, 58, 255),    /* #145c3a deep emerald */
    .row_playing_secondary = MZT_RGBA(38, 56, 78, 255),
    .album_card_selected = MZT_RGBA(226, 238, 251, 255), /* #e2eefb album_selected_bg */

    .text_primary        = MZT_RGBA(36, 36, 36, 255),    /* #242424 */
    .text_on_accent      = MZT_RGBA(255, 255, 255, 255), /* #ffffff */
    .text_secondary      = MZT_RGBA(94, 92, 100, 255),   /* #5e5c64 */
    .text_muted          = MZT_RGBA(138, 138, 138, 255), /* #8a8a8a */
    /* Guaranteed >= 6.5:1 contrast on #c6dffc selection tint (fixes Qt Search card defect) */
    .text_on_sel_secondary = MZT_RGBA(38, 56, 78, 255),  /* #26384e */

    .hairline_dark       = MZT_RGBA(220, 218, 216, 255), /* #dcdad8 separator */
    .hairline_light      = MZT_RGBA(255, 255, 255, 180),
    .border_subtle       = MZT_RGBA(222, 221, 218, 255), /* #deddda */
    .scroll_thumb        = MZT_RGBA(0, 0, 0, 52),
    .scroll_hover        = MZT_RGBA(0, 0, 0, 96),

    .star_filled         = MZT_RGBA(51, 51, 51, 255),    /* #333333 */
    .star_empty          = MZT_RGBA(36, 36, 36, 48),     /* #242424 @ alpha 48 */
    .folder_blue         = MZT_RGBA(53, 132, 228, 255),  /* #3584e4 */

    .ok_green            = MZT_RGBA(63, 160, 95, 255),   /* #3fa05f status_good */
    .ok_bg               = MZT_RGBA(224, 245, 234, 255),
    .ok_text             = MZT_RGBA(26, 98, 64, 255),
    .status_warn         = MZT_RGBA(201, 138, 43, 255),  /* #c98a2b status_warn */
    .err_red             = MZT_RGBA(198, 75, 75, 255),   /* #c64b4b status_bad */
    .err_bg              = MZT_RGBA(252, 232, 232, 255),
    .err_text            = MZT_RGBA(144, 34, 34, 255),
    .info_bg             = MZT_RGBA(226, 238, 252, 255),
    .info_text           = MZT_RGBA(28, 82, 152, 255),

    .sheet_scrim         = MZT_RGBA(0, 0, 0, 72),
    .shadow_soft         = MZT_RGBA(0, 0, 0, 48),
    .placeholder_bg      = MZT_RGBA(245, 245, 245, 255),
    .placeholder_disc    = MZT_RGBA(212, 212, 212, 255),
};

static const mzt_theme THEME_DARK = {
    .id = MZT_THEME_DARK,
    .is_dark = true,

    /* Neutral charcoal dark palette anchored on #242424 */
    .window_base         = MZT_RGBA(36, 36, 36, 255),    /* #242424 chrome_bg */
    .popup_bg            = MZT_RGBA(46, 46, 46, 255),    /* #2e2e2e popup_bg */
    .surface_content     = MZT_RGBA(36, 36, 36, 255),    /* #242424 surface_base */
    .row_alt             = MZT_RGBA(43, 43, 43, 255),    /* #2b2b2b surface_alt */
    .table_header_bg     = MZT_RGBA(41, 41, 41, 255),    /* #292929 table_header_bg */
    .recessed_dark       = MZT_RGBA(31, 31, 31, 255),    /* #1f1f1f */
    .status_bg           = MZT_RGBA(36, 36, 36, 255),    /* #242424 */
    .chrome_elev         = MZT_RGBA(38, 38, 38, 255),    /* #262626 */
    .surface_mid         = MZT_RGBA(44, 44, 44, 255),    /* #2c2c2c */
    .tab_active_bg       = MZT_RGBA(38, 60, 90, 255),    /* #263c5a nav_active_pill */
    .tab_active_border   = MZT_RGBA(53, 132, 228, 72),
    .tab_active_text     = MZT_RGBA(235, 235, 235, 255),
    .input_bg            = MZT_RGBA(30, 30, 30, 255),    /* #1e1e1e */

    .btn_normal          = MZT_RGBA(51, 51, 51, 255),    /* #333333 */
    .btn_hover           = MZT_RGBA(61, 61, 61, 255),    /* #3d3d3d */
    .btn_pressed         = MZT_RGBA(74, 74, 74, 255),    /* #4a4a4a */
    .btn_border          = MZT_RGBA(69, 69, 69, 255),    /* #454545 */
    .seek_fill           = MZT_RGBA(53, 132, 228, 255),  /* #3584e4 */
    .slider_trough       = MZT_RGBA(58, 58, 58, 255),    /* #3a3a3a */
    .slider_trough_rim   = MZT_RGBA(46, 46, 46, 255),    /* #2e2e2e */
    .slider_knob         = MZT_RGBA(228, 228, 228, 255), /* #e4e4e4 */
    .slider_knob_border  = MZT_RGBA(24, 24, 24, 255),    /* #181818 */

    .accent              = MZT_RGBA(53, 132, 228, 255),  /* #3584e4 */
    .accent_hover        = MZT_RGBA(74, 147, 236, 255),
    .accent_pressed      = MZT_RGBA(40, 112, 200, 255),
    .accent_inactive     = MZT_RGBA(53, 132, 228, 38),
    .row_hover           = MZT_RGBA(255, 255, 255, 14),  /* neutral light wash (non-blue) */
    .row_selected        = MZT_RGBA(44, 78, 122, 255),   /* #2c4e7a crisp slate-blue selection */
    .row_playing         = MZT_RGBA(27, 62, 49, 255),    /* #1b3e31 deep emerald playing wash */
    .row_playing_text    = MZT_RGBA(130, 238, 174, 255), /* #82eeae bright mint-emerald */
    .row_playing_secondary = MZT_RGBA(227, 227, 227, 255),
    .album_card_selected = MZT_RGBA(39, 62, 92, 255),    /* #273e5c album_selected_bg */

    .text_primary        = MZT_RGBA(235, 235, 235, 255), /* #ebebeb */
    .text_on_accent      = MZT_RGBA(255, 255, 255, 255),
    .text_secondary      = MZT_RGBA(181, 181, 181, 255), /* #b5b5b5 */
    .text_muted          = MZT_RGBA(128, 128, 128, 255), /* #808080 */
    /* Guaranteed >= 7.0:1 contrast on #2c4e7a selection tint */
    .text_on_sel_secondary = MZT_RGBA(214, 228, 246, 255),

    .hairline_dark       = MZT_RGBA(30, 30, 30, 255),    /* #1e1e1e separator */
    .hairline_light      = MZT_RGBA(255, 255, 255, 26),
    .border_subtle       = MZT_RGBA(56, 56, 56, 255),    /* #383838 */
    .scroll_thumb        = MZT_RGBA(255, 255, 255, 56),
    .scroll_hover        = MZT_RGBA(255, 255, 255, 97),

    .star_filled         = MZT_RGBA(235, 235, 235, 255), /* #ebebeb */
    .star_empty          = MZT_RGBA(255, 255, 255, 42),  /* #ffffff @ alpha 42 */
    .folder_blue         = MZT_RGBA(98, 160, 234, 255),

    .ok_green            = MZT_RGBA(63, 160, 95, 255),   /* #3fa05f */
    .ok_bg               = MZT_RGBA(36, 56, 46, 255),
    .ok_text             = MZT_RGBA(212, 248, 228, 255),
    .status_warn         = MZT_RGBA(201, 138, 43, 255),  /* #c98a2b */
    .err_red             = MZT_RGBA(198, 75, 75, 255),   /* #c64b4b */
    .err_bg              = MZT_RGBA(64, 38, 40, 255),
    .err_text            = MZT_RGBA(246, 206, 208, 255),
    .info_bg             = MZT_RGBA(38, 52, 70, 255),
    .info_text           = MZT_RGBA(206, 226, 250, 255),

    .sheet_scrim         = MZT_RGBA(0, 0, 0, 128),
    .shadow_soft         = MZT_RGBA(0, 0, 0, 145),
    .placeholder_bg      = MZT_RGBA(32, 32, 32, 255),
    .placeholder_disc    = MZT_RGBA(68, 68, 68, 255),
};

const mzt_theme *mzt_theme_get(mzt_theme_id id) {
    return id == MZT_THEME_DARK ? &THEME_DARK : &THEME_LIGHT;
}
