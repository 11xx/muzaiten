#ifndef MUZAITEN_MZT_SKIN_H
#define MUZAITEN_MZT_SKIN_H

#include "ui_theme.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct mzt_skin_geometry {
    float menu_height;
    float player_height;
    float nav_height;
    float header_height;
    float splitter_grip;
} mzt_skin_geometry;

typedef struct mzt_skin_type {
    float body_size;
    float small_size;
    float mono_size;
    float caption_size;
} mzt_skin_type;

typedef struct mzt_skin_radius {
    float control_r;
    float card_r;
    float sheet_r;
} mzt_skin_radius;

typedef struct mzt_skin_border {
    float hairline_w;
    float focus_w;
} mzt_skin_border;

typedef struct mzt_skin_shadow {
    float popup_blur;
    float sheet_blur;
} mzt_skin_shadow;

typedef struct mzt_skin_motion {
    double scroll_friction;
    double scroll_stop_sec;
} mzt_skin_motion;

typedef struct mzt_skin {
    char name[64];
    mzt_theme light;
    mzt_theme dark;
    mzt_skin_geometry geometry;
    mzt_skin_type type;
    mzt_skin_radius radius;
    mzt_skin_border border;
    mzt_skin_shadow shadow;
    mzt_skin_motion motion;
} mzt_skin;

/* Initializes skin with built-in Classic Light/Dark and metric defaults. */
void mzt_skin_init_defaults(mzt_skin *skin);

/* Mahaf-style [section] + whitespace-separated `key prop val` parser.
 * Rejects '=' assignments with explicit line error. Overlays onto *skin. */
bool mzt_skin_parse(mzt_skin *skin, const char *src, size_t len,
                    const char *source_name, char *err, size_t err_cap);

/* Loads skin defaults and overlays a .skin file if present. */
bool mzt_skin_load_file(mzt_skin *skin, const char *path, char *err, size_t err_cap);

/* Formats the skin in clean Mahaf-style .skin notation (no '='). */
size_t mzt_skin_format(const mzt_skin *skin, char *out, size_t cap);

/* Atomically saves the skin file to disk. */
bool mzt_skin_save_file(const mzt_skin *skin, const char *path, char *err, size_t err_cap);

/* Parses #RRGGBB or #RRGGBBAA into MZT_RGBA(r,g,b,a). */
bool mzt_skin_parse_hex(const char *s, uint32_t *out_rgba);

/* Discovers built-in "classic" plus .skin files under <config_dir>/skins (sorted, deduplicated). */
size_t mzt_skin_list_available(const char *config_dir, char (*out_names)[64], size_t max_names);

#endif
