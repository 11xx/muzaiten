#include "mzt_skin.h"
#include "mzt_layout_dsl.h"
#include "mzt_paths.h"

#include <umber-shell/dsl.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef enum skin_sec {
    SEC_NONE = 0,
    SEC_LIGHT,
    SEC_DARK,
    SEC_GEOMETRY,
    SEC_TYPE,
    SEC_RADIUS,
    SEC_BORDER,
    SEC_SHADOW,
    SEC_MOTION,
} skin_sec;

typedef struct skin_buf {
    char *dst;
    size_t cap;
    size_t len;
    bool overflow;
} skin_buf;

static void sb_printf(skin_buf *b, const char *fmt, ...) {
    if (b->overflow || b->dst == NULL || b->cap == 0U) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->dst + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n < 0 || b->len + (size_t)n >= b->cap) {
        b->overflow = true;
        if (b->cap > 0U) {
            b->len = b->cap - 1U;
            b->dst[b->len] = '\0';
        }
        return;
    }
    b->len += (size_t)n;
}

/* The fewest digits that the reader turns back into the same value. */
static void sb_number(skin_buf *b, const char *name, double value, const char *end) {
    char text[32];
    for (int digits = 6; digits <= FLT_DECIMAL_DIG; ++digits) {
        snprintf(text, sizeof(text), "%.*g", digits, value);
        if ((float)strtod(text, NULL) == (float)value) break;
    }
    sb_printf(b, "%s %s%s", name, text, end);
}

static void set_skin_err(char *err, size_t cap, const char *src_name, int line_no, const char *fmt, ...) {
    if (err == NULL || cap == 0U) return;
    const char *sn = (src_name != NULL && src_name[0] != '\0') ? src_name : "<skin>";
    char body[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    snprintf(err, cap, "%s:%d: %s", sn, line_no, body);
}

static bool skin_color(ush_text_view text, uint32_t *rgba) {
    return (text.len == 7U || text.len == 9U) && text.data[0] == '#' &&
           ush_dsl_parse_color(text, rgba, NULL);
}

bool mzt_skin_parse_hex(const char *s, uint32_t *out_rgba) {
    return s != NULL && out_rgba != NULL && skin_color(ush_text_view_make(s, strlen(s)), out_rgba);
}

static void fmt_hex(uint32_t rgba, char out[10]) {
    uint32_t r = rgba & 0xFFU;
    uint32_t g = (rgba >> 8) & 0xFFU;
    uint32_t b = (rgba >> 16) & 0xFFU;
    uint32_t a = (rgba >> 24) & 0xFFU;
    if (a == 255U) {
        snprintf(out, 10U, "#%02x%02x%02x", r, g, b);
    } else {
        snprintf(out, 10U, "#%02x%02x%02x%02x", r, g, b, a);
    }
}

void mzt_skin_init_defaults(mzt_skin *skin) {
    if (skin == NULL) return;
    memset(skin, 0, sizeof(*skin));
    snprintf(skin->name, sizeof(skin->name), "classic");
    skin->light = *mzt_theme_get(MZT_THEME_LIGHT);
    skin->dark = *mzt_theme_get(MZT_THEME_DARK);

    skin->geometry = (mzt_skin_geometry){
        .menu_height = 22.0f,
        .player_height = 62.0f,
        .nav_height = 34.0f,
        .header_height = 22.0f,
        .splitter_grip = 6.0f,
    };
    skin->type = (mzt_skin_type){
        .body_size = 12.0f,
        .small_size = 11.5f,
        .mono_size = 11.0f,
        .caption_size = 10.5f,
    };
    skin->radius = (mzt_skin_radius){
        .control_r = 4.0f,
        .card_r = 6.0f,
        .sheet_r = 8.0f,
    };
    skin->border = (mzt_skin_border){
        .hairline_w = 1.0f,
        .focus_w = 1.5f,
    };
    skin->shadow = (mzt_skin_shadow){
        .popup_blur = 14.0f,
        .sheet_blur = 18.0f,
    };
    skin->motion = (mzt_skin_motion){
        .scroll_friction = 10.0,
        .scroll_stop_sec = 0.30,
    };
}

/* Some tokens stand for several colors that are not all alike in the built-in themes.
 * The others follow only when the token changes the main one, so an unchanged value
 * keeps the look of the theme. */
static bool apply_theme_token(mzt_theme *th, const char *key, const char *prop, uint32_t col) {
    if (strcasecmp(key, "accent") == 0 && (strcasecmp(prop, "bg") == 0 || strcasecmp(prop, "fg") == 0)) {
        if (th->accent != col) th->accent_hover = th->accent_pressed = th->folder_blue = col;
        th->accent = col;
        return true;
    }
    if (strcasecmp(key, "chrome") == 0 && strcasecmp(prop, "bg") == 0) {
        if (th->window_base != col) th->status_bg = th->chrome_elev = col;
        th->window_base = col;
        return true;
    }
    if (strcasecmp(key, "popup") == 0 && strcasecmp(prop, "bg") == 0) {
        if (th->popup_bg != col) th->surface_mid = col;
        th->popup_bg = col;
        return true;
    }
    if (strcasecmp(key, "surface") == 0 && strcasecmp(prop, "bg") == 0) {
        if (th->surface_content != col) th->input_bg = col;
        th->surface_content = col;
        return true;
    }
    if (strcasecmp(key, "header") == 0 && strcasecmp(prop, "bg") == 0) {
        if (th->table_header_bg != col) th->recessed_dark = col;
        th->table_header_bg = col;
        return true;
    }
    if (strcasecmp(key, "row") == 0 && strcasecmp(prop, "alt") == 0) {
        th->row_alt = col;
        return true;
    }
    if (strcasecmp(key, "row") == 0 && strcasecmp(prop, "hover") == 0) {
        th->row_hover = col;
        return true;
    }
    if (strcasecmp(key, "row") == 0 && strcasecmp(prop, "selected") == 0) {
        if (th->row_selected != col) th->album_card_selected = col;
        th->row_selected = col;
        return true;
    }
    if (strcasecmp(key, "row") == 0 && strcasecmp(prop, "playing") == 0) {
        th->row_playing = col;
        return true;
    }
    if (strcasecmp(key, "seek") == 0 && strcasecmp(prop, "fill") == 0) {
        th->seek_fill = col;
        return true;
    }
    if (strcasecmp(key, "seek") == 0 && strcasecmp(prop, "trough") == 0) {
        th->slider_trough = col;
        return true;
    }
    if (strcasecmp(key, "tab") == 0 && strcasecmp(prop, "active") == 0) {
        th->tab_active_bg = col;
        return true;
    }
    if (strcasecmp(key, "text") == 0 && strcasecmp(prop, "primary") == 0) {
        if (th->text_primary != col) th->tab_active_text = col;
        th->text_primary = col;
        return true;
    }
    if (strcasecmp(key, "text") == 0 && strcasecmp(prop, "secondary") == 0) {
        th->text_secondary = col;
        return true;
    }
    if (strcasecmp(key, "text") == 0 && strcasecmp(prop, "muted") == 0) {
        th->text_muted = col;
        return true;
    }
    if (strcasecmp(key, "hairline") == 0 && strcasecmp(prop, "dark") == 0) {
        th->hairline_dark = col;
        return true;
    }
    if (strcasecmp(key, "border") == 0 && strcasecmp(prop, "subtle") == 0) {
        th->border_subtle = col;
        return true;
    }
    if (strcasecmp(key, "star") == 0 && strcasecmp(prop, "filled") == 0) {
        th->star_filled = col;
        return true;
    }
    if (strcasecmp(key, "star") == 0 && strcasecmp(prop, "empty") == 0) {
        th->star_empty = col;
        return true;
    }
    return false;
}

static bool parse_f(const char *s, float *out) {
    if (s == NULL || s[0] == '\0' || out == NULL) return false;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || !isfinite(v)) return false;
    *out = (float)v;
    return true;
}

bool mzt_skin_parse(mzt_skin *skin, const char *src, size_t len,
                    const char *source_name, char *err, size_t err_cap) {
    if (skin == NULL || src == NULL) {
        set_skin_err(err, err_cap, source_name, 0, "null skin input");
        return false;
    }

    mzt_skin out = *skin;
    skin_sec sec = SEC_NONE;
    size_t pos = 0U;
    int line_no = 0;
    ush_dsl_doc *doc = NULL;

    while (pos < len) {
        ush_dsl_doc_close(doc);
        doc = NULL;
        line_no++;
        size_t start = pos;
        while (pos < len && src[pos] != '\n') pos++;
        size_t end = pos;
        if (pos < len && src[pos] == '\n') pos++;
        if (end > start && src[end - 1U] == '\r') end--;

        while (start < end && isspace((unsigned char)src[start])) start++;
        if (start >= end || src[start] == '#') continue;

        /* Strip trailing comments (only when preceded by whitespace so #RRGGBB stays intact!). */
        size_t cend = end;
        for (size_t k = start + 1U; k < end; ++k) {
            if (src[k] == '#' && isspace((unsigned char)src[k - 1U])) {
                size_t color_end = k + 1U;
                while (color_end < end && !isspace((unsigned char)src[color_end])) color_end++;
                uint32_t ignored;
                if (skin_color(ush_text_view_make(src + k, color_end - k), &ignored)) continue;
                cend = k;
                break;
            }
        }
        while (cend > start && isspace((unsigned char)src[cend - 1U])) cend--;
        if (cend <= start) continue;

        size_t clen = cend - start;
        if (clen >= 512U) {
            set_skin_err(err, err_cap, source_name, line_no, "line too long");
            goto fail;
        }
        char buf[512];
        memcpy(buf, src + start, clen);
        buf[clen] = '\0';

        /* Mahaf skin format forbids '=' assignments. */
        if (strchr(buf, '=') != NULL) {
            set_skin_err(err, err_cap, source_name, line_no,
                         "skin format uses whitespace-separated 'key prop val', not '='");
            goto fail;
        }

        bool header = buf[0] == '[';
        size_t parse_len = strlen(buf);
        if (header) {
            if (buf[clen - 1U] != ']') {
                set_skin_err(err, err_cap, source_name, line_no, "unterminated section header");
                goto fail;
            }
            if (parse_len < clen - 1U) buf[parse_len++] = ']';
        } else {
            /* Skin records accept all whitespace separators. */
            for (size_t i = 0U; i < parse_len; i++) {
                if (isspace((unsigned char)buf[i])) buf[i] = ' ';
            }
        }

        ush_dsl_parse_opts opts = ush_dsl_opts_skin();
        ush_dsl_error dsl_err = {0};
        if (ush_dsl_parse(buf, parse_len, &opts, &doc, &dsl_err) != USH_OK) {
            set_skin_err(err, err_cap, source_name, line_no, "%s",
                         dsl_err.message[0] ? dsl_err.message : "could not parse skin directive");
            goto fail;
        }
        if (header) {
            const ush_dsl_section *section = ush_dsl_section_at(doc, 0U);
            const char *sname = section->name;
            if (strlen(sname) + 2U != parse_len) {
                set_skin_err(err, err_cap, source_name, line_no, "unknown skin section '%.*s'",
                             (int)parse_len, buf);
                goto fail;
            }
            if (strcasecmp(sname, "light") == 0) sec = SEC_LIGHT;
            else if (strcasecmp(sname, "dark") == 0) sec = SEC_DARK;
            else if (strcasecmp(sname, "geometry") == 0) sec = SEC_GEOMETRY;
            else if (strcasecmp(sname, "type") == 0) sec = SEC_TYPE;
            else if (strcasecmp(sname, "radius") == 0) sec = SEC_RADIUS;
            else if (strcasecmp(sname, "border") == 0) sec = SEC_BORDER;
            else if (strcasecmp(sname, "shadow") == 0) sec = SEC_SHADOW;
            else if (strcasecmp(sname, "motion") == 0) sec = SEC_MOTION;
            else {
                set_skin_err(err, err_cap, source_name, line_no, "unknown skin section '[%s]'", sname);
                goto fail;
            }
            continue;
        }

        if (sec == SEC_NONE) {
            set_skin_err(err, err_cap, source_name, line_no, "token outside any [section]");
            goto fail;
        }

        const ush_dsl_entry *entry = ush_dsl_entry_at(doc, 0U);
        size_t count = entry != NULL ? entry->token_count : 0U;
        if (count != 3U) {
            set_skin_err(err, err_cap, source_name, line_no,
                         "expected 'key prop val' (got %zu tokens)", count);
            goto fail;
        }
        const ush_dsl_token *tokens = entry->tokens;
        if (tokens[0].kind == USH_DSL_VAL_STRING || tokens[1].kind == USH_DSL_VAL_STRING ||
            tokens[2].kind == USH_DSL_VAL_STRING) {
            set_skin_err(err, err_cap, source_name, line_no, "quoted skin tokens are forbidden");
            goto fail;
        }

        const char *k = tokens[0].text;
        const char *pr = tokens[1].text;
        const char *v = tokens[2].text;

        if (sec == SEC_LIGHT || sec == SEC_DARK) {
            if (tokens[2].kind != USH_DSL_VAL_COLOR || v[0] != '#' ||
                (tokens[2].len != 7U && tokens[2].len != 9U)) {
                set_skin_err(err, err_cap, source_name, line_no, "invalid hex color '%s'", v);
                goto fail;
            }
            mzt_theme *th = (sec == SEC_LIGHT) ? &out.light : &out.dark;
            if (!apply_theme_token(th, k, pr, tokens[2].rgba)) {
                set_skin_err(err, err_cap, source_name, line_no, "unknown theme token '%s %s'", k, pr);
                goto fail;
            }
        } else {
            float fv = 0.0f;
            if (tokens[2].kind == USH_DSL_VAL_NUMBER && tokens[2].unit == USH_DSL_UNIT_NONE) {
                fv = (float)tokens[2].number;
            } else if (!parse_f(v, &fv)) {
                set_skin_err(err, err_cap, source_name, line_no, "invalid numeric value '%s'", v);
                goto fail;
            }
            if (!isfinite(fv)) {
                set_skin_err(err, err_cap, source_name, line_no, "non-finite numeric value '%s'", v);
                goto fail;
            }
            if (sec == SEC_GEOMETRY) {
                if (strcasecmp(k, "menu") == 0 && strcasecmp(pr, "height") == 0) {
                    if (fv < 12.0f || fv > 128.0f) { set_skin_err(err, err_cap, source_name, line_no, "out-of-range menu height '%s'", v); goto fail; }
                    out.geometry.menu_height = fv;
                } else if (strcasecmp(k, "player") == 0 && strcasecmp(pr, "height") == 0) {
                    if (fv < 24.0f || fv > 256.0f) { set_skin_err(err, err_cap, source_name, line_no, "out-of-range player height '%s'", v); goto fail; }
                    out.geometry.player_height = fv;
                } else if (strcasecmp(k, "nav") == 0 && strcasecmp(pr, "height") == 0) {
                    if (fv < 16.0f || fv > 128.0f) { set_skin_err(err, err_cap, source_name, line_no, "out-of-range nav height '%s'", v); goto fail; }
                    out.geometry.nav_height = fv;
                } else if (strcasecmp(k, "header") == 0 && strcasecmp(pr, "height") == 0) {
                    if (fv < 12.0f || fv > 128.0f) { set_skin_err(err, err_cap, source_name, line_no, "out-of-range header height '%s'", v); goto fail; }
                    out.geometry.header_height = fv;
                } else if (strcasecmp(k, "splitter") == 0 && strcasecmp(pr, "grip") == 0) {
                    if (fv < 1.0f || fv > 32.0f) { set_skin_err(err, err_cap, source_name, line_no, "out-of-range splitter grip '%s'", v); goto fail; }
                    out.geometry.splitter_grip = fv;
                } else {
                    set_skin_err(err, err_cap, source_name, line_no, "unknown [geometry] token '%s %s'", k, pr);
                    goto fail;
                }
            } else if (sec == SEC_TYPE) {
                if (fv < 6.0f || fv > 64.0f) {
                    set_skin_err(err, err_cap, source_name, line_no, "out-of-range [type] value '%s'", v);
                    goto fail;
                }
                if (strcasecmp(k, "body") == 0 && strcasecmp(pr, "size") == 0) out.type.body_size = fv;
                else if (strcasecmp(k, "small") == 0 && strcasecmp(pr, "size") == 0) out.type.small_size = fv;
                else if (strcasecmp(k, "mono") == 0 && strcasecmp(pr, "size") == 0) out.type.mono_size = fv;
                else if (strcasecmp(k, "caption") == 0 && strcasecmp(pr, "size") == 0) out.type.caption_size = fv;
                else {
                    set_skin_err(err, err_cap, source_name, line_no, "unknown [type] token '%s %s'", k, pr);
                    goto fail;
                }
            } else if (sec == SEC_RADIUS) {
                if (fv < 0.0f || fv > 64.0f) {
                    set_skin_err(err, err_cap, source_name, line_no, "out-of-range [radius] value '%s'", v);
                    goto fail;
                }
                if (strcasecmp(k, "control") == 0 && strcasecmp(pr, "r") == 0) out.radius.control_r = fv;
                else if (strcasecmp(k, "card") == 0 && strcasecmp(pr, "r") == 0) out.radius.card_r = fv;
                else if (strcasecmp(k, "sheet") == 0 && strcasecmp(pr, "r") == 0) out.radius.sheet_r = fv;
                else {
                    set_skin_err(err, err_cap, source_name, line_no, "unknown [radius] token '%s %s'", k, pr);
                    goto fail;
                }
            } else if (sec == SEC_BORDER) {
                if (fv < 0.0f || fv > 16.0f) {
                    set_skin_err(err, err_cap, source_name, line_no, "out-of-range [border] value '%s'", v);
                    goto fail;
                }
                if (strcasecmp(k, "hairline") == 0 && strcasecmp(pr, "w") == 0) out.border.hairline_w = fv;
                else if (strcasecmp(k, "focus") == 0 && strcasecmp(pr, "w") == 0) out.border.focus_w = fv;
                else {
                    set_skin_err(err, err_cap, source_name, line_no, "unknown [border] token '%s %s'", k, pr);
                    goto fail;
                }
            } else if (sec == SEC_SHADOW) {
                if (fv < 0.0f || fv > 128.0f) {
                    set_skin_err(err, err_cap, source_name, line_no, "out-of-range [shadow] value '%s'", v);
                    goto fail;
                }
                if (strcasecmp(k, "popup") == 0 && strcasecmp(pr, "blur") == 0) out.shadow.popup_blur = fv;
                else if (strcasecmp(k, "sheet") == 0 && strcasecmp(pr, "blur") == 0) out.shadow.sheet_blur = fv;
                else {
                    set_skin_err(err, err_cap, source_name, line_no, "unknown [shadow] token '%s %s'", k, pr);
                    goto fail;
                }
            } else if (sec == SEC_MOTION) {
                if (strcasecmp(k, "scroll") == 0 && strcasecmp(pr, "friction") == 0 && fv > 0.1f && fv <= 1000.0f) {
                    out.motion.scroll_friction = (double)fv;
                } else if (strcasecmp(k, "scroll") == 0 && strcasecmp(pr, "stop") == 0 && fv > 0.01f && fv <= 10.0f) {
                    out.motion.scroll_stop_sec = (double)fv;
                } else {
                    set_skin_err(err, err_cap, source_name, line_no, "unknown [motion] token '%s %s'", k, pr);
                    goto fail;
                }
            }
        }
    }

    ush_dsl_doc_close(doc);
    *skin = out;
    return true;

fail:
    ush_dsl_doc_close(doc);
    return false;
}

static void emit_theme_sec(skin_buf *b, const char *sec_name, const mzt_theme *th) {
    char hex[10];
    sb_printf(b, "[%s]\n", sec_name);
    fmt_hex(th->accent, hex);          sb_printf(b, "accent bg %s\n", hex);
    fmt_hex(th->window_base, hex);     sb_printf(b, "chrome bg %s\n", hex);
    fmt_hex(th->popup_bg, hex);        sb_printf(b, "popup bg %s\n", hex);
    fmt_hex(th->surface_content, hex); sb_printf(b, "surface bg %s\n", hex);
    fmt_hex(th->table_header_bg, hex); sb_printf(b, "header bg %s\n", hex);
    fmt_hex(th->row_alt, hex);         sb_printf(b, "row alt %s\n", hex);
    fmt_hex(th->row_hover, hex);       sb_printf(b, "row hover %s\n", hex);
    fmt_hex(th->row_selected, hex);    sb_printf(b, "row selected %s\n", hex);
    fmt_hex(th->row_playing, hex);     sb_printf(b, "row playing %s\n", hex);
    fmt_hex(th->seek_fill, hex);       sb_printf(b, "seek fill %s\n", hex);
    fmt_hex(th->slider_trough, hex);   sb_printf(b, "seek trough %s\n", hex);
    fmt_hex(th->tab_active_bg, hex);   sb_printf(b, "tab active %s\n", hex);
    fmt_hex(th->text_primary, hex);    sb_printf(b, "text primary %s\n", hex);
    fmt_hex(th->text_secondary, hex);  sb_printf(b, "text secondary %s\n", hex);
    fmt_hex(th->text_muted, hex);      sb_printf(b, "text muted %s\n", hex);
    fmt_hex(th->hairline_dark, hex);   sb_printf(b, "hairline dark %s\n", hex);
    fmt_hex(th->border_subtle, hex);   sb_printf(b, "border subtle %s\n", hex);
    fmt_hex(th->star_filled, hex);     sb_printf(b, "star filled %s\n", hex);
    fmt_hex(th->star_empty, hex);      sb_printf(b, "star empty %s\n\n", hex);
}

size_t mzt_skin_format(const mzt_skin *skin, char *out, size_t cap) {
    if (skin == NULL || out == NULL || cap == 0U) return 0U;
    out[0] = '\0';
    skin_buf b = {out, cap, 0U, false};

    sb_printf(&b, "# Muzaiten skin\n\n");
    emit_theme_sec(&b, "light", &skin->light);
    emit_theme_sec(&b, "dark", &skin->dark);

    sb_printf(&b, "[geometry]\n");
    sb_number(&b, "menu height", skin->geometry.menu_height, "\n");
    sb_number(&b, "player height", skin->geometry.player_height, "\n");
    sb_number(&b, "nav height", skin->geometry.nav_height, "\n");
    sb_number(&b, "header height", skin->geometry.header_height, "\n");
    sb_number(&b, "splitter grip", skin->geometry.splitter_grip, "\n\n");

    sb_printf(&b, "[type]\n");
    sb_number(&b, "body size", skin->type.body_size, "\n");
    sb_number(&b, "small size", skin->type.small_size, "\n");
    sb_number(&b, "mono size", skin->type.mono_size, "\n");
    sb_number(&b, "caption size", skin->type.caption_size, "\n\n");

    sb_printf(&b, "[radius]\n");
    sb_number(&b, "control r", skin->radius.control_r, "\n");
    sb_number(&b, "card r", skin->radius.card_r, "\n");
    sb_number(&b, "sheet r", skin->radius.sheet_r, "\n\n");

    sb_printf(&b, "[border]\n");
    sb_number(&b, "hairline w", skin->border.hairline_w, "\n");
    sb_number(&b, "focus w", skin->border.focus_w, "\n\n");

    sb_printf(&b, "[shadow]\n");
    sb_number(&b, "popup blur", skin->shadow.popup_blur, "\n");
    sb_number(&b, "sheet blur", skin->shadow.sheet_blur, "\n\n");

    sb_printf(&b, "[motion]\n");
    sb_number(&b, "scroll friction", skin->motion.scroll_friction, "\n");
    sb_number(&b, "scroll stop", skin->motion.scroll_stop_sec, "\n");

    return b.overflow ? 0U : b.len;
}

bool mzt_skin_load_file(mzt_skin *skin, const char *path, char *err, size_t err_cap) {
    if (skin == NULL || path == NULL || path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid skin path");
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 131072L) {
        fclose(fp);
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid skin file size");
        return false;
    }
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1U);
    if (buf == NULL) {
        fclose(fp);
        return false;
    }
    size_t rd = fread(buf, 1U, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = '\0';

    bool ok = mzt_skin_parse(skin, buf, rd, path, err, err_cap);
    free(buf);
    return ok;
}

bool mzt_skin_save_file(const mzt_skin *skin, const char *path, char *err, size_t err_cap) {
    if (skin == NULL || path == NULL || path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid skin path");
        return false;
    }
    char buf[8192];
    size_t len = mzt_skin_format(skin, buf, sizeof(buf));
    if (len == 0U || len >= sizeof(buf)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "skin buffer overflow");
        return false;
    }
    return mzt_atomic_write_file(path, buf, len, err, err_cap);
}

static int cmp_skin_name_ci(const void *a, const void *b) {
    return strcasecmp((const char *)a, (const char *)b);
}

size_t mzt_skin_list_available(const char *config_dir, char (*out_names)[64], size_t max_names) {
    if (out_names == NULL || max_names == 0U) return 0U;
    size_t count = 0U;
    snprintf(out_names[count++], 64U, "classic");
    if (config_dir == NULL || config_dir[0] == '\0' || count >= max_names) return count;

    char dir_path[PATH_MAX];
    snprintf(dir_path, sizeof(dir_path), "%s/skins", config_dir);
    DIR *dp = opendir(dir_path);
    if (dp == NULL) return count;

    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL && count < max_names) {
        const char *fn = de->d_name;
        if (fn[0] == '.') continue;
        size_t flen = strlen(fn);
        if (flen <= 5U || strcasecmp(fn + flen - 5U, ".skin") != 0) continue;
        size_t stem_len = flen - 5U;
        if (stem_len == 0U || stem_len >= 64U) continue;
        char stem[64];
        memcpy(stem, fn, stem_len);
        stem[stem_len] = '\0';
        if (!mzt_paths_is_safe_name(stem)) continue;
        bool dup = false;
        for (size_t i = 0U; i < count; ++i) {
            if (strcasecmp(out_names[i], stem) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            snprintf(out_names[count++], 64U, "%s", stem);
        }
    }
    closedir(dp);

    if (count > 2U) {
        qsort(out_names + 1U, count - 1U, sizeof(out_names[0]), cmp_skin_name_ci);
    }
    return count;
}
