#include "mzt_layout_dsl.h"
#include "mzt_paths.h"

#include <umber-shell/dsl.h>

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

typedef enum dsl_ctx_kind {
    CTX_ROOT = 0,
    CTX_LAYOUT,
    CTX_CHROME,
    CTX_PLAYER_BAR,
    CTX_TABS,
    CTX_TAB_LIBRARY,
    CTX_TAB_OTHER,
    CTX_SPLIT_H,
    CTX_SPLIT_V,
    CTX_PANEL_TRACKS,
    CTX_PANEL_OTHER,
    CTX_COLUMNS,
    CTX_LEAF,
} dsl_ctx_kind;

typedef struct dsl_buf {
    char *dst;
    size_t cap;
    size_t len;
    bool overflow;
} dsl_buf;

/* Indexed by mzt_files_layout. */
static const char *const files_layout_names[] = {"places", "columns", "covers"};

static void db_printf(dsl_buf *b, const char *fmt, ...) {
    if (b->overflow || b->dst == NULL || b->cap == 0U) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->dst + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->overflow = true;
        return;
    }
    if (b->len + (size_t)n >= b->cap) {
        b->overflow = true;
        b->len = b->cap - 1U;
        b->dst[b->len] = '\0';
        return;
    }
    b->len += (size_t)n;
}

static const char *yesno(bool v) {
    return v ? "yes" : "no";
}

static bool parse_bool_tok(const char *s, bool *out) {
    return s != NULL && ush_dsl_parse_bool(ush_text_view_make(s, strlen(s)), out);
}

static bool parse_int_tok(const char *s, int *out) {
    if (s == NULL || s[0] == '\0' || out == NULL) return false;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < INT_MIN || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

static bool parse_float_tok(const char *s, float *out) {
    if (s == NULL || s[0] == '\0' || out == NULL) return false;
    double v = 0.0;
    ush_dsl_unit unit;
    if (ush_dsl_parse_number(ush_text_view_make(s, strlen(s)), &v, &unit)) {
        if (unit != USH_DSL_UNIT_NONE) return false;
    } else {
        /* Preserve finite strtod inputs such as hex floats and underflow. */
        char *end = NULL;
        v = strtod(s, &end);
        if (end == s || *end != '\0' || !isfinite(v)) return false;
    }
    if (v > FLT_MAX || v < -FLT_MAX) return false;
    *out = (float)v;
    return true;
}

static int parse_csv_floats(const char *s, float *out, int max_n) {
    if (s == NULL || out == NULL || max_n <= 0) return 0;
    int count = 0;
    const char *p = s;
    while (*p != '\0' && count < max_n) {
        const char *comma = strchr(p, ',');
        char tok[32];
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        if (len == 0U || len >= sizeof(tok)) return -1;
        memcpy(tok, p, len);
        tok[len] = '\0';
        float v = 0.0f;
        if (!parse_float_tok(tok, &v)) return -1;
        out[count++] = v;
        if (comma == NULL) break;
        p = comma + 1;
    }
    return count;
}

static int parse_csv_ints(const char *s, int *out, int max_n) {
    if (s == NULL || out == NULL || max_n <= 0) return 0;
    int count = 0;
    const char *p = s;
    while (*p != '\0' && count < max_n) {
        const char *comma = strchr(p, ',');
        char tok[32];
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        if (len == 0U || len >= sizeof(tok)) return -1;
        memcpy(tok, p, len);
        tok[len] = '\0';
        int v = 0;
        if (!parse_int_tok(tok, &v)) return -1;
        out[count++] = v;
        if (comma == NULL) break;
        p = comma + 1;
    }
    return count;
}

static const char *const ti_meta_keys[MZT_TI_META_COUNT] = {
    "format", "duration", "size", "bitrate", "sampleRate", "bitDepth", "channels", "codec",
};

static void ti_read_meta_order(const char *list, int order[MZT_TI_META_COUNT]) {
    int incoming[MZT_TI_META_COUNT];
    unsigned seen = 0U;
    for (int i = 0; i < MZT_TI_META_COUNT; ++i) {
        const char *comma = strchr(list, ',');
        if ((comma == NULL) != (i == MZT_TI_META_COUNT - 1)) return;
        const size_t length = comma != NULL ? (size_t)(comma - list) : strlen(list);
        int key = 0;
        while (key < MZT_TI_META_COUNT &&
               (strlen(ti_meta_keys[key]) != length || strncmp(list, ti_meta_keys[key], length) != 0)) ++key;
        if (key == MZT_TI_META_COUNT || (seen & (1U << (unsigned)key))) return;
        incoming[i] = key;
        seen |= 1U << (unsigned)key;
        list = comma != NULL ? comma + 1 : list + length;
    }
    memcpy(order, incoming, sizeof(incoming));
}

static const char *const playlist_subtitles[MZT_PL_SUBTITLE_COUNT] = {
    "classic", "modified", "created", "comment", "none"
};

static void text_to_tok(const char *sep, char *encoded) {
    static const char hex[] = "0123456789abcdef";
    memcpy(encoded, "hex:", 4U);
    size_t out = 4U;
    for (size_t i = 0U; sep[i]; ++i) {
        const unsigned char byte = (unsigned char)sep[i];
        encoded[out++] = hex[byte >> 4U];
        encoded[out++] = hex[byte & 0x0fU];
    }
    encoded[out] = '\0';
}

static int ti_hex_value(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    return -1;
}

static void text_from_tok(char *separator, size_t cap, const char *tok) {
    if (strncmp(tok, "hex:", 4U) == 0) {
        tok += 4;
        const size_t len = strlen(tok);
        if (len % 2U || len / 2U >= cap) return;
        for (size_t i = 0; i < len; i += 2U) {
            const int hi = ti_hex_value(tok[i]);
            const int lo = ti_hex_value(tok[i + 1U]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) return;
        }
        for (size_t i = 0; i < len; i += 2U)
            separator[i / 2U] = (char)(ti_hex_value(tok[i]) * 16 + ti_hex_value(tok[i + 1U]));
        separator[len / 2U] = '\0';
    } else {
        const char *legacy = " · ";
        if (strcasecmp(tok, "pipe") == 0) legacy = " | ";
        else if (strcasecmp(tok, "dash") == 0) legacy = " - ";
        else if (strcasecmp(tok, "space") == 0) legacy = "  ";
        (void)snprintf(separator, cap, "%s", legacy);
    }
}

static int clamp_i(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void set_err(char *err, size_t err_cap, const char *src_name, int line_no, const char *fmt, ...) {
    if (err == NULL || err_cap == 0U) return;
    const char *sn = (src_name != NULL && src_name[0] != '\0') ? src_name : "<layout>";
    char body[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    snprintf(err, err_cap, "%s:%d: %s", sn, line_no, body);
}

static bool contains_forbidden_syntax(const char *s, size_t len) {
    for (size_t i = 0U; i < len; ++i) {
        char c = s[i];
        if (c == '{' || c == '}' || c == '(' || c == ')' || c == '[' || c == ']' ||
            c == ';' || c == '&' || c == '|' || c == '?' || c == '!' || c == '$') {
            return true;
        }
        if (c == '=' && i + 1U < len && s[i + 1U] == '=') {
            return true;
        }
    }
    return false;
}

static int layout_tokens(char *line, char *tokens[], size_t cap) {
    char lex[2048];
    size_t len = strlen(line);
    /* Only ASCII spaces delimit layout words. Quotes are literal bytes. */
    for (size_t i = 0U; i < len; i++) {
        unsigned char c = (unsigned char)line[i];
        lex[i] = (c == '"' || (c != ' ' && isspace(c))) ? '_' : (char)c;
    }

    const ush_dsl_parse_opts opts = {0};
    ush_dsl_doc *doc = NULL;
    if (ush_dsl_parse(lex, len, &opts, &doc, NULL) != USH_OK) return -1;
    const ush_dsl_entry *entry = ush_dsl_entry_at(doc, 0U);
    int count = -1;
    if (entry != NULL && entry->token_count <= cap) {
        count = (int)entry->token_count;
        char *word = line;
        for (int i = 0; i < count; i++) {
            word += strspn(word, " ");
            tokens[i] = word;
            word += entry->tokens[i].len;
            if (*word != '\0') *word++ = '\0';
        }
    }
    ush_dsl_doc_close(doc);
    return count;
}

static void ccopy(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1U;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Non-library tables use named blocks. Library tracks also accept the
 * established nested columns block under panel tracks. */
static const struct {
    const char *name;
    size_t offset;
} other_tables[] = {
    {"queue", offsetof(mzt_layout_config, queue_cols)},
    {"playlists", offsetof(mzt_layout_config, playlist_cols)},
    {"files", offsetof(mzt_layout_config, files_cols)},
    {"history", offsetof(mzt_layout_config, history_cols)},
    {"extensions", offsetof(mzt_layout_config, ext_track_cols)},
};

static bool parse_drop_order(mzt_col_table *table, char *keys) {
    table->drop_order_count = 0;
    while (keys != NULL && *keys != '\0') {
        char *next = strchr(keys, ',');
        if (next != NULL) *next = '\0';
        if (table->drop_order_count == MZT_MAX_TABLE_COLS ||
            !mzt_col_kind_from_key(keys, NULL, NULL, NULL, NULL)) return false;
        const char *key = strcmp(keys, "art") == 0 ? "cover" : keys;
        ccopy(table->drop_order[table->drop_order_count++], sizeof(table->drop_order[0]), key);
        if (next == NULL) break;
        keys = next + 1;
    }
    return true;
}

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool parse_path(char *out, size_t cap, const char *text) {
    size_t n = 0;
    while (*text != '\0') {
        unsigned char c = (unsigned char)*text++;
        if (c == '%') {
            if (text[0] == '\0' || text[1] == '\0') return false;
            int hi = hex_digit((unsigned char)text[0]);
            int lo = hex_digit((unsigned char)text[1]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) return false;
            c = (unsigned char)(hi * 16 + lo);
            text += 2;
        }
        if (n + 1U >= cap) return false;
        out[n++] = (char)c;
    }
    out[n] = '\0';
    return true;
}

bool mzt_layout_dsl_parse(mzt_layout_config *cfg, const char *src, size_t len,
                          const char *source_name, char *err, size_t err_cap) {
    if (cfg == NULL || src == NULL) {
        set_err(err, err_cap, source_name, 0, "null layout input");
        return false;
    }

    mzt_layout_config out;
    mzt_layout_apply_preset(&out, MZT_PRESET_CLASSIC);

    dsl_ctx_kind stack[16];
    memset(stack, 0, sizeof(stack));
    stack[0] = CTX_ROOT;
    int prev_level = -1;
    bool saw_layout = false;

    bool saw_tabs = false;
    bool tab_seen[MZT_NAV_TAB_COUNT] = {false};
    mzt_view parsed_tab_order[MZT_NAV_TAB_COUNT];
    int parsed_tab_count = 0;

    mzt_col_table *columns = NULL;
    mzt_col_table column_defaults;
    bool saw_column = false;
    bool explicit_art_mode = false;

    size_t pos = 0U;
    int line_no = 0;

    while (pos < len) {
        line_no++;
        size_t line_start = pos;
        while (pos < len && src[pos] != '\n') pos++;
        size_t line_end = pos;
        if (pos < len && src[pos] == '\n') pos++;
        if (line_end > line_start && src[line_end - 1U] == '\r') line_end--;

        /* Count leading indentation and reject tabs. */
        size_t i = line_start;
        int spaces = 0;
        while (i < line_end) {
            if (src[i] == ' ') {
                spaces++;
                i++;
            } else if (src[i] == '\t') {
                set_err(err, err_cap, source_name, line_no, "tabs are not allowed in indentation");
                return false;
            } else {
                break;
            }
        }

        /* Skip blank lines and comment-only lines. */
        if (i >= line_end || src[i] == '#') {
            continue;
        }

        /* Strip trailing inline comment starting with ' #' or leading '#' and trailing whitespace. */
        size_t content_end = line_end;
        for (size_t k = i; k < line_end; ++k) {
            if (src[k] == '\t') {
                set_err(err, err_cap, source_name, line_no, "tabs are not allowed in layout directives");
                return false;
            }
            if (src[k] == '#' && k > i && src[k - 1U] == ' ') {
                content_end = k;
                break;
            }
        }
        while (content_end > i && src[content_end - 1U] == ' ') {
            content_end--;
        }

        if ((spaces % 2) != 0) {
            set_err(err, err_cap, source_name, line_no,
                    "odd indentation (%d spaces): must be a multiple of 2 spaces", spaces);
            return false;
        }
        int level = spaces / 2;
        if (level >= 15) {
            set_err(err, err_cap, source_name, line_no, "nesting depth exceeds limit");
            return false;
        }
        if (prev_level < 0) {
            if (level != 0) {
                set_err(err, err_cap, source_name, line_no, "first directive must start at column 0");
                return false;
            }
        } else if (level > prev_level + 1) {
            set_err(err, err_cap, source_name, line_no,
                    "indentation jumped more than 1 level (%d -> %d)", prev_level, level);
            return false;
        }

        size_t clen = content_end - i;
        if (clen >= 2048U) {
            set_err(err, err_cap, source_name, line_no, "line too long");
            return false;
        }
        if (contains_forbidden_syntax(src + i, clen)) {
            set_err(err, err_cap, source_name, line_no,
                    "non-declarative syntax (braces, parens, or operators) is forbidden");
            return false;
        }

        char line_buf[2048];
        memcpy(line_buf, src + i, clen);
        line_buf[clen] = '\0';

        char *toks[32];
        int ntok = layout_tokens(line_buf, toks, sizeof(toks) / sizeof(toks[0]));
        if (ntok <= 0) {
            set_err(err, err_cap, source_name, line_no, "too many tokens on line");
            return false;
        }

        dsl_ctx_kind parent_ctx = (level == 0) ? CTX_ROOT : stack[level];
        dsl_ctx_kind this_ctx = parent_ctx;
        const char *kw = toks[0];

        if (level == 0) {
            if (strcmp(kw, "layout") != 0) {
                set_err(err, err_cap, source_name, line_no,
                        "expected root 'layout' directive, got '%s'", kw);
                return false;
            }
            saw_layout = true;
            /* Apply preset first so explicit attributes on the same line or children override it. */
            for (int t = 1; t < ntok; ++t) {
                char *eq = strchr(toks[t], '=');
                if (eq != NULL && (size_t)(eq - toks[t]) == 6U && strncmp(toks[t], "preset", 6U) == 0) {
                    mzt_preset pr;
                    if (!mzt_preset_from_name(eq + 1, &pr)) {
                        set_err(err, err_cap, source_name, line_no, "unknown preset '%s'", eq + 1);
                        return false;
                    }
                    mzt_layout_apply_preset(&out, pr);
                }
            }
            for (int t = 1; t < ntok; ++t) {
                char *eq = strchr(toks[t], '=');
                if (eq == NULL) {
                    set_err(err, err_cap, source_name, line_no, "expected key=value attribute, got '%s'", toks[t]);
                    return false;
                }
                *eq = '\0';
                const char *k = toks[t];
                const char *v = eq + 1;
                if (strcmp(k, "version") == 0) {
                    int ver = 1;
                    if (!parse_int_tok(v, &ver) || ver < 1) {
                        set_err(err, err_cap, source_name, line_no, "invalid version '%s'", v);
                        return false;
                    }
                    out.version = ver;
                } else if (strcmp(k, "preset") == 0) {
                    /* Already handled above. */
                } else if (strcmp(k, "theme") == 0) {
                    if (!mzt_theme_from_name(v, &out.theme)) {
                        set_err(err, err_cap, source_name, line_no, "unknown theme '%s'", v);
                        return false;
                    }
                } else if (strcmp(k, "skin") == 0) {
                    /* A percent sign that starts no escape belongs to the name. */
                    char decoded[sizeof(out.skin_name)];
                    const char *name = parse_path(decoded, sizeof(decoded), v) ? decoded : v;
                    if (!mzt_paths_is_safe_name(name)) {
                        set_err(err, err_cap, source_name, line_no, "invalid skin name '%s'", v);
                        return false;
                    }
                    ccopy(out.skin_name, sizeof(out.skin_name), name);
                } else if (strcmp(k, "default-view") == 0) {
                    if (!mzt_view_from_name(v, &out.default_view)) {
                        set_err(err, err_cap, source_name, line_no, "unknown default-view '%s'", v);
                        return false;
                    }
                } else if (strcmp(k, "status-bar") == 0) {
                    if (!parse_bool_tok(v, &out.show_status_bar)) {
                        set_err(err, err_cap, source_name, line_no, "invalid status-bar '%s'", v);
                        return false;
                    }
                } else if (strcmp(k, "art-resolution") == 0) {
                    int res = 512;
                    if (!parse_int_tok(v, &res)) {
                        set_err(err, err_cap, source_name, line_no, "invalid art-resolution '%s'", v);
                        return false;
                    }
                    out.album_art_resolution = clamp_i(res, 128, 4096);
                } else {
                    set_err(err, err_cap, source_name, line_no, "unknown layout attribute '%s'", k);
                    return false;
                }
            }
            this_ctx = CTX_LAYOUT;
        } else if (parent_ctx == CTX_LAYOUT) {
            if (strcmp(kw, "columns") == 0 && ntok == 2) {
                columns = NULL;
                for (size_t k = 0U; k < sizeof(other_tables) / sizeof(other_tables[0]); ++k) {
                    if (strcmp(toks[1], other_tables[k].name) == 0) {
                        columns = (mzt_col_table *)((char *)&out + other_tables[k].offset);
                        break;
                    }
                }
                if (columns == NULL) {
                    set_err(err, err_cap, source_name, line_no, "unknown column table '%s'", toks[1]);
                    return false;
                }
                column_defaults = *columns;
                saw_column = false;
                this_ctx = CTX_COLUMNS;
            } else if (strcmp(kw, "files-start-dir") == 0 && ntok == 2) {
                if (!parse_path(out.files_start_dir, sizeof(out.files_start_dir), toks[1])) {
                    set_err(err, err_cap, source_name, line_no, "invalid files-start-dir");
                    return false;
                }
                this_ctx = CTX_LEAF;
            } else if (strcmp(kw, "chrome") == 0) {
                this_ctx = CTX_CHROME;
            } else if (strcmp(kw, "tabs") == 0) {
                saw_tabs = true;
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq == NULL) {
                        set_err(err, err_cap, source_name, line_no, "invalid tabs attribute '%s'", toks[t]);
                        return false;
                    }
                    *eq = '\0';
                    const char *k = toks[t];
                    const char *v = eq + 1;
                    if (strcmp(k, "position") == 0) {
                        ccopy(out.tabs_position, sizeof(out.tabs_position), v);
                    } else if (strcmp(k, "width") == 0) {
                        float w = 186.0f;
                        if (!parse_float_tok(v, &w)) {
                            set_err(err, err_cap, source_name, line_no, "invalid tabs width '%s'", v);
                            return false;
                        }
                        if (w >= 80.0f && w <= 420.0f) out.tabs_width = w;
                    } else if (strcmp(k, "visible") == 0) {
                        if (!parse_bool_tok(v, &out.show_nav_bar)) {
                            set_err(err, err_cap, source_name, line_no, "invalid tabs visible '%s'", v);
                            return false;
                        }
                    } else {
                        set_err(err, err_cap, source_name, line_no, "unknown tabs attribute '%s'", k);
                        return false;
                    }
                }
                this_ctx = CTX_TABS;
            } else {
                set_err(err, err_cap, source_name, line_no, "unexpected directive '%s' under layout", kw);
                return false;
            }
        } else if (parent_ctx == CTX_CHROME) {
            if (strcmp(kw, "menu-bar") == 0) {
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq == NULL) continue;
                    *eq = '\0';
                    if (strcmp(toks[t], "visible") == 0) {
                        if (!parse_bool_tok(eq + 1, &out.show_menu_bar)) {
                            set_err(err, err_cap, source_name, line_no, "invalid menu-bar visible '%s'", eq + 1);
                            return false;
                        }
                    } else if (strcmp(toks[t], "compact") == 0) {
                        if (!parse_bool_tok(eq + 1, &out.compact_menu)) {
                            set_err(err, err_cap, source_name, line_no, "invalid menu-bar compact '%s'", eq + 1);
                            return false;
                        }
                    }
                }
                this_ctx = CTX_CHROME;
            } else if (strcmp(kw, "player-bar") == 0) {
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq == NULL) continue;
                    *eq = '\0';
                    if (strcmp(toks[t], "dock") == 0) {
                        if (strcasecmp(eq + 1, "bottom") == 0) out.player_bar_bottom = true;
                        else if (strcasecmp(eq + 1, "top") == 0) out.player_bar_bottom = false;
                        else {
                            set_err(err, err_cap, source_name, line_no, "invalid player-bar dock '%s'", eq + 1);
                            return false;
                        }
                    } else if (strcmp(toks[t], "height") == 0) {
                        float h = 62.0f;
                        if (!parse_float_tok(eq + 1, &h)) {
                            set_err(err, err_cap, source_name, line_no, "invalid player-bar height '%s'", eq + 1);
                            return false;
                        }
                        if (h >= 44.0f && h <= 120.0f) out.player_bar_height = h;
                    }
                }
                this_ctx = CTX_PLAYER_BAR;
            } else if (strcmp(kw, "status-bar") == 0) {
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq != NULL && strncmp(toks[t], "visible=", 8U) == 0) {
                        (void)parse_bool_tok(eq + 1, &out.show_status_bar);
                    }
                }
                this_ctx = CTX_CHROME;
            } else {
                set_err(err, err_cap, source_name, line_no, "unexpected directive '%s' under chrome", kw);
                return false;
            }
        } else if (parent_ctx == CTX_PLAYER_BAR) {
            if (strcmp(kw, "cover") == 0) {
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq != NULL && strncmp(toks[t], "size=", 5U) == 0) {
                        float sz = 50.0f;
                        if (parse_float_tok(eq + 1, &sz) && sz >= 24.0f && sz <= 96.0f) {
                            out.player_cover_size = sz;
                        }
                    }
                }
            } else if (strcmp(kw, "controls") == 0 || strcmp(kw, "track-info") == 0) {
                /* Declarative player-bar slots accepted as valid. */
            } else if (strcmp(kw, "rating") == 0) {
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq == NULL) continue;
                    *eq = '\0';
                    if (strcmp(toks[t], "stars") == 0) {
                        int st = 5;
                        if (parse_int_tok(eq + 1, &st)) out.rating_stars = clamp_i(st, 1, 10);
                    } else if (strcmp(toks[t], "half") == 0) {
                        (void)parse_bool_tok(eq + 1, &out.rating_half);
                    }
                }
            } else if (strcmp(kw, "preference") == 0) {
                for (int t = 1; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq != NULL && strncmp(toks[t], "split=", 6U) == 0) {
                        (void)parse_bool_tok(eq + 1, &out.preference_split);
                    }
                }
            } else if (strcmp(kw, "volume") == 0) {
                if (ntok >= 2) {
                    ccopy(out.volume_mode, sizeof(out.volume_mode), toks[1]);
                }
            } else {
                set_err(err, err_cap, source_name, line_no, "unexpected directive '%s' under player-bar", kw);
                return false;
            }
            this_ctx = CTX_PLAYER_BAR;
        } else if (parent_ctx == CTX_TABS) {
            if (strcmp(kw, "tab") != 0 || ntok < 2) {
                set_err(err, err_cap, source_name, line_no, "expected 'tab <name>' under tabs");
                return false;
            }
            mzt_view tv;
            if (!mzt_view_from_name(toks[1], &tv) || (int)tv < 0 || (int)tv >= MZT_NAV_TAB_COUNT) {
                set_err(err, err_cap, source_name, line_no, "unknown tab '%s'", toks[1]);
                return false;
            }
            if (!tab_seen[(int)tv] && parsed_tab_count < MZT_NAV_TAB_COUNT) {
                tab_seen[(int)tv] = true;
                parsed_tab_order[parsed_tab_count++] = tv;
            }
            for (int t = 2; t < ntok; ++t) {
                char *eq = strchr(toks[t], '=');
                if (eq == NULL) {
                    set_err(err, err_cap, source_name, line_no, "expected key=value on tab '%s'", toks[1]);
                    return false;
                }
                *eq = '\0';
                const char *k = toks[t];
                const char *v = eq + 1;
                if (strcmp(k, "icon") == 0) {
                    ccopy(out.tab_icons[(int)tv], sizeof(out.tab_icons[(int)tv]), v);
                } else if (strcmp(k, "visible") == 0) {
                    if (!parse_bool_tok(v, &out.tab_visible[(int)tv])) {
                        set_err(err, err_cap, source_name, line_no, "invalid tab visible '%s'", v);
                        return false;
                    }
                } else if (tv == MZT_VIEW_LIBRARY && strcmp(k, "mode") == 0) {
                    if (strcasecmp(v, "explorer") == 0) out.library_explorer_mode = true;
                    else if (strcasecmp(v, "panels") == 0) out.library_explorer_mode = false;
                    else {
                        set_err(err, err_cap, source_name, line_no, "invalid library mode '%s'", v);
                        return false;
                    }
                } else if (tv == MZT_VIEW_LIBRARY && strcmp(k, "panel-order") == 0) {
                    int vals[4];
                    if (parse_csv_ints(v, vals, 4) == 4) {
                        bool seen_p[4] = {false, false, false, false};
                        bool valid = true;
                        for (int pi = 0; pi < 4; ++pi) {
                            if (vals[pi] < 0 || vals[pi] > 3 || seen_p[vals[pi]]) { valid = false; break; }
                            seen_p[vals[pi]] = true;
                        }
                        if (valid) {
                            for (int pi = 0; pi < 4; ++pi) out.panel_order[pi] = vals[pi];
                        }
                    }
                } else if (tv == MZT_VIEW_QUEUE && strcmp(k, "row-height") == 0) {
                    int rh = 20;
                    if (parse_int_tok(v, &rh)) out.queue_row_height = clamp_i(rh, 18, 48);
                } else if (tv == MZT_VIEW_PLAYLISTS && strcmp(k, "split") == 0) {
                    float sp[2];
                    if (parse_csv_floats(v, sp, 2) == 2) {
                        out.playlists_split_sizes[0] = sp[0];
                        out.playlists_split_sizes[1] = sp[1];
                    }
                } else if (tv == MZT_VIEW_PLAYLISTS && strcmp(k, "subtitle") == 0) {
                    int mode = 0;
                    while (mode < MZT_PL_SUBTITLE_COUNT && strcmp(v, playlist_subtitles[mode])) ++mode;
                    if (mode == MZT_PL_SUBTITLE_COUNT) {
                        set_err(err, err_cap, source_name, line_no, "invalid playlist subtitle");
                        return false;
                    }
                    out.playlist_subtitle = (mzt_playlist_subtitle)mode;
                } else if (tv == MZT_VIEW_PLAYLISTS && strcmp(k, "date-format") == 0) {
                    char pattern[MZT_PL_PATTERN_CAP];
                    out.playlist_date_format[0] = '\0';
                    if (strncmp(v, "hex:", 4U) == 0)
                        text_from_tok(out.playlist_date_format, sizeof(out.playlist_date_format), v);
                    else if (strlen(v) < sizeof(out.playlist_date_format))
                        strcpy(out.playlist_date_format, v);
                    if (!mzt_playlist_date_pattern(out.playlist_date_format, pattern)) {
                        set_err(err, err_cap, source_name, line_no, "invalid playlist date format");
                        return false;
                    }
                } else if (tv == MZT_VIEW_PLAYLISTS && strcmp(k, "list-row-height") == 0) {
                    int rh = 18;
                    if (parse_int_tok(v, &rh)) out.playlists_list_row_height = clamp_i(rh, 18, 48);
                } else if (tv == MZT_VIEW_PLAYLISTS && strcmp(k, "row-height") == 0) {
                    int rh = 20;
                    if (parse_int_tok(v, &rh)) out.playlists_row_height = clamp_i(rh, 18, 48);
                } else if (tv == MZT_VIEW_SEARCH && strcmp(k, "row-pad") == 0) {
                    int rp = 16;
                    if (parse_int_tok(v, &rp)) out.search_row_pad = clamp_i(rp, 6, 40);
                } else if (tv == MZT_VIEW_FILES && strcmp(k, "mode") == 0) {
                    if (strcasecmp(v, "system") == 0 || strcasecmp(v, "freeroam") == 0) out.files_system_mode = true;
                    else if (strcasecmp(v, "library") == 0) out.files_system_mode = false;
                    else {
                        set_err(err, err_cap, source_name, line_no, "invalid files mode '%s'", v);
                        return false;
                    }
                } else if (tv == MZT_VIEW_FILES && strcmp(k, "row-height") == 0) {
                    int rh = 18;
                    if (parse_int_tok(v, &rh)) out.files_row_height = clamp_i(rh, 16, 40);
                } else if (tv == MZT_VIEW_FILES && strcmp(k, "layout") == 0) {
                    int layout = 0;
                    while (layout < 3 && strcasecmp(v, files_layout_names[layout]) != 0) ++layout;
                    if (layout == 3) {
                        set_err(err, err_cap, source_name, line_no, "invalid files layout '%s'", v);
                        return false;
                    }
                    out.files_layout = layout;
                } else if (tv == MZT_VIEW_FILES && strcmp(k, "sort") == 0) {
                    ccopy(out.files_sort_field, sizeof(out.files_sort_field), v);
                } else if (tv == MZT_VIEW_FILES && strcmp(k, "desc") == 0) {
                    (void)parse_bool_tok(v, &out.files_sort_desc);
                } else if (tv == MZT_VIEW_FILES && strcmp(k, "reverse-groups") == 0) {
                    (void)parse_bool_tok(v, &out.files_sort_reverse_groups);
                } else if (tv == MZT_VIEW_HISTORY && strcmp(k, "row-height") == 0) {
                    int rh = 18;
                    if (parse_int_tok(v, &rh)) out.history_row_height = clamp_i(rh, 18, 48);
                } else if (tv == MZT_VIEW_EXTENSIONS && strcmp(k, "grid-cover") == 0) {
                    int gc = 152;
                    if (parse_int_tok(v, &gc)) out.ext_grid_cover = clamp_i(gc, 72, 240);
                } else if (tv == MZT_VIEW_EXTENSIONS && strcmp(k, "list-row-height") == 0) {
                    int rh = 48;
                    if (parse_int_tok(v, &rh)) out.ext_list_row_height = clamp_i(rh, 18, 64);
                } else {
                    set_err(err, err_cap, source_name, line_no, "unknown attribute '%s' on tab '%s'", k, toks[1]);
                    return false;
                }
            }
            this_ctx = (tv == MZT_VIEW_LIBRARY) ? CTX_TAB_LIBRARY : CTX_TAB_OTHER;
        } else if (parent_ctx == CTX_TAB_LIBRARY || parent_ctx == CTX_SPLIT_H || parent_ctx == CTX_SPLIT_V) {
            if (strcmp(kw, "split") == 0 && ntok >= 2) {
                bool is_h = (strcasecmp(toks[1], "horizontal") == 0);
                bool is_v = (strcasecmp(toks[1], "vertical") == 0);
                if (!is_h && !is_v) {
                    set_err(err, err_cap, source_name, line_no, "invalid split axis '%s'", toks[1]);
                    return false;
                }
                for (int t = 2; t < ntok; ++t) {
                    char *eq = strchr(toks[t], '=');
                    if (eq == NULL) continue;
                    *eq = '\0';
                    if (is_h && strcmp(toks[t], "sizes") == 0) {
                        float vals[3];
                        if (parse_csv_floats(eq + 1, vals, 3) == 3) {
                            out.lib_split_sizes[0] = vals[0];
                            out.lib_split_sizes[1] = vals[1];
                            out.lib_split_sizes[2] = vals[2];
                            out.artist_sidebar_width = vals[0];
                            out.right_sidebar_width = vals[2];
                        }
                    } else if (is_h && strcmp(toks[t], "mins") == 0) {
                        float vals[3];
                        if (parse_csv_floats(eq + 1, vals, 3) == 3) {
                            out.lib_split_mins[0] = vals[0];
                            out.lib_split_mins[1] = vals[1];
                            out.lib_split_mins[2] = vals[2];
                        }
                    } else if (is_v && strcmp(toks[t], "sizes") == 0) {
                        float vals[2];
                        if (parse_csv_floats(eq + 1, vals, 2) == 2) {
                            out.center_split_sizes[0] = vals[0];
                            out.center_split_sizes[1] = vals[1];
                            float tot = vals[0] + vals[1];
                            if (tot > 1.0f) out.album_grid_ratio = vals[0] / tot;
                        }
                    } else if (is_v && strcmp(toks[t], "mins") == 0) {
                        float vals[2];
                        if (parse_csv_floats(eq + 1, vals, 2) == 2) {
                            out.center_split_mins[0] = vals[0];
                            out.center_split_mins[1] = vals[1];
                        }
                    }
                }
                this_ctx = is_h ? CTX_SPLIT_H : CTX_SPLIT_V;
            } else if (strcmp(kw, "panel") == 0 && ntok >= 2) {
                const char *pname = toks[1];
                if (strcmp(pname, "artists") == 0) {
                    for (int t = 2; t < ntok; ++t) {
                        char *eq = strchr(toks[t], '=');
                        if (eq == NULL) continue;
                        *eq = '\0';
                        if (strcmp(toks[t], "row-height") == 0) {
                            int rh = 18;
                            if (parse_int_tok(eq + 1, &rh)) out.artists_row_height = clamp_i(rh, 18, 40);
                        } else if (strcmp(toks[t], "show-counts") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.artists_show_counts);
                        } else if (strcmp(toks[t], "group-by") == 0) {
                            ccopy(out.artists_group_by, sizeof(out.artists_group_by), eq + 1);
                        } else if (strcmp(toks[t], "visible") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_artist_sidebar);
                        }
                    }
                    this_ctx = CTX_PANEL_OTHER;
                } else if (strcmp(pname, "albums") == 0) {
                    for (int t = 2; t < ntok; ++t) {
                        char *eq = strchr(toks[t], '=');
                        if (eq == NULL) continue;
                        *eq = '\0';
                        if (strcmp(toks[t], "art-size") == 0) {
                            int sz = 176;
                            if (parse_int_tok(eq + 1, &sz)) out.albums_art_size = clamp_i(sz, 96, 260);
                        } else if (strcmp(toks[t], "sort") == 0) {
                            ccopy(out.albums_sort, sizeof(out.albums_sort), eq + 1);
                        } else if (strcmp(toks[t], "desc") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.albums_sort_desc);
                        } else if (strcmp(toks[t], "reverse-groups") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.albums_reverse_groups);
                        } else if (strcmp(toks[t], "align") == 0) {
                            ccopy(out.albums_text_align, sizeof(out.albums_text_align), eq + 1);
                        } else if (strcmp(toks[t], "visible") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_album_grid);
                        }
                    }
                    this_ctx = CTX_PANEL_OTHER;
                } else if (strcmp(pname, "tracks") == 0) {
                    for (int t = 2; t < ntok; ++t) {
                        char *eq = strchr(toks[t], '=');
                        if (eq == NULL) continue;
                        *eq = '\0';
                        if (strcmp(toks[t], "row-height") == 0) {
                            int rh = 20;
                            if (parse_int_tok(eq + 1, &rh)) out.tracks_row_height = clamp_i(rh, 18, 48);
                        } else if (strcmp(toks[t], "art-mode") == 0) {
                            if (!mzt_art_mode_from_name(eq + 1, &out.tracks_art_mode)) {
                                set_err(err, err_cap, source_name, line_no, "invalid art-mode '%s'", eq + 1);
                                return false;
                            }
                            explicit_art_mode = true;
                        } else if (strcmp(toks[t], "art-fit") == 0) {
                            if (!mzt_art_fit_from_name(eq + 1, &out.tracks_art_fit)) {
                                set_err(err, err_cap, source_name, line_no, "invalid art-fit '%s'", eq + 1);
                                return false;
                            }
                        } else if (strcmp(toks[t], "visible") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_tracks_pane);
                        }
                    }
                    this_ctx = CTX_PANEL_TRACKS;
                } else if (strcmp(pname, "right-sidebar") == 0) {
                    for (int t = 2; t < ntok; ++t) {
                        char *eq = strchr(toks[t], '=');
                        if (eq == NULL) continue;
                        *eq = '\0';
                        if (strcmp(toks[t], "show-track-info") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_right_track_info);
                        } else if (strcmp(toks[t], "show-queue") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_right_queue);
                        } else if (strcmp(toks[t], "show-art") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_right_album_art);
                        } else if (strcmp(toks[t], "visible") == 0) {
                            (void)parse_bool_tok(eq + 1, &out.show_right_sidebar);
                        } else if (strcmp(toks[t], "queue-row-height") == 0) {
                            int rh = 18;
                            if (parse_int_tok(eq + 1, &rh)) out.rs_queue_row_height = clamp_i(rh, 18, 48);
                        } else if (strcmp(toks[t], "split") == 0) {
                            float vals[3];
                            if (parse_csv_floats(eq + 1, vals, 3) == 3) {
                                out.right_split_sizes[0] = vals[0];
                                out.right_split_sizes[1] = vals[1];
                                out.right_split_sizes[2] = vals[2];
                            }
                        } else if (strcmp(toks[t], "ti-align") == 0) {
                            if (strcasecmp(eq + 1, "left") == 0 || strcasecmp(eq + 1, "center") == 0 ||
                                strcasecmp(eq + 1, "right") == 0) {
                                ccopy(out.ti_align, sizeof(out.ti_align), eq + 1);
                            }
                        } else if (strcmp(toks[t], "ti-vert") == 0) {
                            if (strcasecmp(eq + 1, "top") == 0 || strcasecmp(eq + 1, "center") == 0 ||
                                strcasecmp(eq + 1, "bottom") == 0) {
                                ccopy(out.ti_vert_align, sizeof(out.ti_vert_align), eq + 1);
                            }
                        } else if (strcmp(toks[t], "ti-line-mode") == 0) {
                            out.ti_line_justify = strcmp(eq + 1, "justify") == 0;
                        } else if (strcmp(toks[t], "ti-line-spacing") == 0) {
                            int sp = 2;
                            if (parse_int_tok(eq + 1, &sp)) out.ti_line_spacing = clamp_i(sp, 0, 12);
                        } else if (strcmp(toks[t], "ti-overflow") == 0) {
                            out.ti_overflow_scroll = (strcasecmp(eq + 1, "scroll") == 0);
                        } else if (strcmp(toks[t], "ti-sep") == 0) {
                            text_from_tok(out.ti_separator, sizeof(out.ti_separator), eq + 1);
                        } else if (strcmp(toks[t], "ti-item-spacing") == 0) {
                            int isp = 1;
                            if (parse_int_tok(eq + 1, &isp)) out.ti_item_spacing = clamp_i(isp, 0, 12);
                        } else if (strcmp(toks[t], "ti-order") == 0) {
                            int vals[6];
                            if (parse_csv_ints(eq + 1, vals, 6) == 6) {
                                bool seen_f[6] = {false};
                                bool valid = true;
                                for (int fi = 0; fi < 6; ++fi) {
                                    if (vals[fi] < 0 || vals[fi] > 5 || seen_f[vals[fi]]) { valid = false; break; }
                                    seen_f[vals[fi]] = true;
                                }
                                if (valid) {
                                    for (int fi = 0; fi < 6; ++fi) out.ti_field_order[fi] = vals[fi];
                                }
                            }
                        } else if (strcmp(toks[t], "ti-visible") == 0) {
                            int vals[6];
                            if (parse_csv_ints(eq + 1, vals, 6) == 6) {
                                for (int fi = 0; fi < 6; ++fi) out.ti_field_visible[fi] = (vals[fi] != 0);
                            }
                        } else if (strcmp(toks[t], "ti-opacity") == 0) {
                            int vals[6];
                            if (parse_csv_ints(eq + 1, vals, 6) == 6) {
                                for (int fi = 0; fi < 6; ++fi) out.ti_field_opacity[fi] = clamp_i(vals[fi], 10, 100);
                            }
                        } else if (strcmp(toks[t], "ti-size") == 0) {
                            int vals[6];
                            if (parse_csv_ints(eq + 1, vals, 6) == 6) {
                                for (int fi = 0; fi < 6; ++fi) out.ti_field_size[fi] = clamp_i(vals[fi], -4, 6);
                            }
                        } else if (strcmp(toks[t], "ti-meta-order") == 0) {
                            ti_read_meta_order(eq + 1, out.ti_meta_order);
                        } else if (strcmp(toks[t], "ti-meta-visible") == 0) {
                            int vals[MZT_TI_META_COUNT];
                            const int count = parse_csv_ints(eq + 1, vals, MZT_TI_META_COUNT);
                            if (count == 4 || count == MZT_TI_META_COUNT)
                                for (int mi = 0; mi < count; ++mi) out.ti_meta_visible[mi] = (vals[mi] != 0);
                        } else if (strcmp(toks[t], "ti-meta-when") == 0) {
                            int vals[MZT_TI_META_COUNT];
                            const int count = parse_csv_ints(eq + 1, vals, MZT_TI_META_COUNT);
                            if (count == 4 || count == MZT_TI_META_COUNT)
                                for (int mi = 0; mi < count; ++mi) out.ti_meta_when[mi] = clamp_i(vals[mi], 0, 2);
                        }
                    }
                    this_ctx = CTX_PANEL_OTHER;
                } else {
                    set_err(err, err_cap, source_name, line_no, "unknown panel '%s'", pname);
                    return false;
                }
            } else {
                set_err(err, err_cap, source_name, line_no, "unexpected directive '%s' inside library split", kw);
                return false;
            }
        } else if (parent_ctx == CTX_PANEL_TRACKS) {
            if (strcmp(kw, "columns") != 0) {
                set_err(err, err_cap, source_name, line_no, "expected 'columns' under panel tracks, got '%s'", kw);
                return false;
            }
            columns = &out.track_cols;
            column_defaults = *columns;
            saw_column = false;
            this_ctx = CTX_COLUMNS;
        } else if (parent_ctx == CTX_COLUMNS && strcmp(kw, "drop-order") == 0) {
            if (ntok > 2 || !parse_drop_order(columns, ntok == 2 ? toks[1] : NULL)) {
                set_err(err, err_cap, source_name, line_no, "invalid column drop-order");
                return false;
            }
            this_ctx = CTX_LEAF;
        } else if (parent_ctx == CTX_COLUMNS) {
            if (strcmp(kw, "col") != 0 || ntok < 2) {
                set_err(err, err_cap, source_name, line_no, "expected 'col <key>' under columns");
                return false;
            }
            if (!saw_column) {
                saw_column = true;
                columns->count = 0;
            }
            if (columns->count >= MZT_MAX_TABLE_COLS) {
                set_err(err, err_cap, source_name, line_no, "too many columns in table");
                return false;
            }
            mzt_col_kind ck;
            const char *clabel = NULL;
            bool ralign = false;
            float def_min = 40.0f;
            if (!mzt_col_kind_from_key(toks[1], &ck, &clabel, &ralign, &def_min)) {
                set_err(err, err_cap, source_name, line_no, "unknown column key '%s'", toks[1]);
                return false;
            }
            mzt_col_spec *cs = &columns->cols[columns->count++];
            memset(cs, 0, sizeof(*cs));
            cs->kind = ck;
            ccopy(cs->key, sizeof(cs->key), strcmp(toks[1], "art") == 0 ? "cover" : toks[1]);
            int def_idx = mzt_col_table_find_key(&column_defaults, cs->key);
            const mzt_col_spec *def = def_idx >= 0 ? &column_defaults.cols[def_idx] : NULL;
            ccopy(cs->label, sizeof(cs->label), def != NULL ? def->label : clabel);
            cs->right_align = def != NULL ? def->right_align : ralign;
            cs->min_width = def != NULL ? def->min_width : def_min;
            cs->baseline_width = def_min > 80.0f ? def_min : 80.0f;
            cs->priority = MZT_COL_NORMAL;
            cs->visible = true;
            cs->absorber = (ck == MZT_CK_TITLE);

            for (int t = 2; t < ntok; ++t) {
                char *eq = strchr(toks[t], '=');
                if (eq == NULL) {
                    set_err(err, err_cap, source_name, line_no, "expected key=value on col '%s'", toks[1]);
                    return false;
                }
                *eq = '\0';
                const char *k = toks[t];
                const char *v = eq + 1;
                if (strcmp(k, "width") == 0) {
                    float w = 0.0f;
                    if (!parse_float_tok(v, &w) || w < 16.0f) {
                        set_err(err, err_cap, source_name, line_no, "invalid column width '%s'", v);
                        return false;
                    }
                    cs->baseline_width = w;
                } else if (strcmp(k, "min") == 0) {
                    float m = 0.0f;
                    if (!parse_float_tok(v, &m) || m < 16.0f) {
                        set_err(err, err_cap, source_name, line_no, "invalid column min '%s'", v);
                        return false;
                    }
                    cs->min_width = m;
                } else if (strcmp(k, "priority") == 0) {
                    if (!mzt_col_priority_from_name(v, &cs->priority)) {
                        set_err(err, err_cap, source_name, line_no, "invalid column priority '%s'", v);
                        return false;
                    }
                } else if (strcmp(k, "absorber") == 0) {
                    if (!parse_bool_tok(v, &cs->absorber)) {
                        set_err(err, err_cap, source_name, line_no, "invalid column absorber '%s'", v);
                        return false;
                    }
                } else if (strcmp(k, "visible") == 0) {
                    if (!parse_bool_tok(v, &cs->visible)) {
                        set_err(err, err_cap, source_name, line_no, "invalid column visible '%s'", v);
                        return false;
                    }
                } else if (strcmp(k, "art") == 0) {
                    if (strcasecmp(v, "inline") == 0) {
                        cs->inline_art = true;
                        if (columns == &out.track_cols && !explicit_art_mode) out.tracks_art_mode = MZT_ART_INLINE;
                    } else if (strcasecmp(v, "none") == 0) {
                        cs->inline_art = false;
                    } else {
                        set_err(err, err_cap, source_name, line_no, "invalid column art '%s'", v);
                        return false;
                    }
                } else {
                    set_err(err, err_cap, source_name, line_no, "unknown column attribute '%s'", k);
                    return false;
                }
            }
            if (cs->kind == MZT_CK_TITLE) cs->visible = true;
            this_ctx = CTX_LEAF;
        } else {
            set_err(err, err_cap, source_name, line_no, "unexpected directive '%s'", kw);
            return false;
        }

        stack[level + 1] = this_ctx;
        prev_level = level;
    }

    if (!saw_layout) {
        set_err(err, err_cap, source_name, 0, "missing root 'layout' directive");
        return false;
    }

    if (saw_tabs && parsed_tab_count > 0) {
        for (int i = 0; i < MZT_NAV_TAB_COUNT && parsed_tab_count < MZT_NAV_TAB_COUNT; ++i) {
            if (!tab_seen[i]) {
                parsed_tab_order[parsed_tab_count++] = (mzt_view)i;
            }
        }
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            out.tab_order[i] = parsed_tab_order[i];
        }
    }

    /* Keep inline_art synced with tracks_art_mode. */
    int tidx = mzt_col_table_find_kind(&out.track_cols, MZT_CK_TITLE);
    if (tidx >= 0) {
        if (out.tracks_art_mode == MZT_ART_INLINE || out.tracks_art_mode == MZT_ART_BOTH) {
            out.track_cols.cols[tidx].inline_art = true;
        } else {
            out.track_cols.cols[tidx].inline_art = false;
        }
    }
    mzt_layout_sync_cols_from_table(&out);

    *cfg = out;
    return true;
}

static void format_columns(dsl_buf *b, const mzt_col_table *table, const char *indent,
                           bool builtin_base, bool library_tracks, mzt_art_mode art_mode) {
    if (!builtin_base) {
        db_printf(b, "%sdrop-order", indent);
        for (int i = 0; i < table->drop_order_count; ++i) {
            db_printf(b, "%s%s", i == 0 ? " " : ",", table->drop_order[i]);
        }
        db_printf(b, "\n");
    }
    for (int i = 0; i < table->count; ++i) {
        const mzt_col_spec *cs = &table->cols[i];
        db_printf(b, "%scol %s", indent, cs->key);
        if (builtin_base) {
            db_printf(b, " width=%d min=%d", (int)lroundf(cs->baseline_width), (int)lroundf(cs->min_width));
        } else {
            db_printf(b, " width=%.9g min=%.9g", (double)cs->baseline_width, (double)cs->min_width);
        }
        db_printf(b, " priority=%s", mzt_col_priority_name(cs->priority));
        if (cs->absorber) db_printf(b, " absorber=yes");
        else if (cs->kind == MZT_CK_TITLE && !builtin_base) db_printf(b, " absorber=no");
        if (cs->kind == MZT_CK_TITLE && library_tracks) {
            bool inl = art_mode == MZT_ART_INLINE || art_mode == MZT_ART_BOTH || cs->inline_art;
            db_printf(b, " art=%s", inl ? "inline" : "none");
        } else if (cs->inline_art) {
            db_printf(b, " art=inline");
        }
        db_printf(b, " visible=%s\n", yesno(cs->visible));
    }
}

static size_t layout_format(const mzt_layout_config *cfg, char *out, size_t cap, bool builtin_base) {
    if (cfg == NULL || out == NULL || cap == 0U) return 0U;
    out[0] = '\0';
    dsl_buf b = {out, cap, 0U, false};

    db_printf(&b, "# Muzaiten workspace layout\n");
    db_printf(&b, "layout version=%d preset=%s theme=%s skin=",
              cfg->version > 0 ? cfg->version : 1,
              mzt_preset_name(cfg->preset),
              mzt_theme_name(cfg->theme));
    /* A space or an operator in a file name would end the value or be refused. */
    const char *skin = mzt_paths_is_safe_name(cfg->skin_name) ? cfg->skin_name : "classic";
    for (const unsigned char *c = (const unsigned char *)skin; *c != 0U; ++c) {
        if (*c >= 0x80U || isalnum(*c) || strchr("_.-", *c) != NULL) db_printf(&b, "%c", *c);
        else db_printf(&b, "%%%02X", (unsigned int)*c);
    }
    db_printf(&b, " default-view=%s status-bar=%s art-resolution=%d\n",
              mzt_view_name(cfg->default_view),
              yesno(cfg->show_status_bar),
              cfg->album_art_resolution > 0 ? cfg->album_art_resolution : 512);

    db_printf(&b, "  chrome\n");
    db_printf(&b, "    menu-bar visible=%s compact=%s\n",
              yesno(cfg->show_menu_bar), yesno(cfg->compact_menu));
    db_printf(&b, "    player-bar dock=%s height=%d\n",
              cfg->player_bar_bottom ? "bottom" : "top",
              (int)lroundf(cfg->player_bar_height > 0.0f ? cfg->player_bar_height : 62.0f));
    db_printf(&b, "      cover size=%d\n",
              (int)lroundf(cfg->player_cover_size > 0.0f ? cfg->player_cover_size : 50.0f));
    db_printf(&b, "      controls prev play next\n");
    db_printf(&b, "      track-info\n");
    db_printf(&b, "      rating stars=%d half=%s\n",
              cfg->rating_stars > 0 ? cfg->rating_stars : 5, yesno(cfg->rating_half));
    db_printf(&b, "      preference split=%s\n", yesno(cfg->preference_split));
    db_printf(&b, "      volume %s\n", cfg->volume_mode[0] ? cfg->volume_mode : "popover");

    db_printf(&b, "  tabs position=%s width=%d visible=%s\n",
              cfg->tabs_position[0] ? cfg->tabs_position : "top",
              (int)lroundf(cfg->tabs_width > 0.0f ? cfg->tabs_width : 186.0f),
              yesno(cfg->show_nav_bar));

    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        mzt_view tv = cfg->tab_order[i];
        if ((int)tv < 0 || (int)tv >= MZT_NAV_TAB_COUNT) continue;
        const char *icon = cfg->tab_icons[(int)tv][0] ? cfg->tab_icons[(int)tv] : mzt_view_name(tv);
        const char *vis = yesno(cfg->tab_visible[(int)tv]);

        if (tv == MZT_VIEW_QUEUE) {
            db_printf(&b, "    tab queue icon=%s visible=%s row-height=%d\n",
                      icon, vis, cfg->queue_row_height);
        } else if (tv == MZT_VIEW_LIBRARY) {
            db_printf(&b, "    tab library icon=%s visible=%s mode=%s panel-order=%d,%d,%d,%d\n",
                      icon, vis, cfg->library_explorer_mode ? "explorer" : "panels",
                      cfg->panel_order[0], cfg->panel_order[1], cfg->panel_order[2], cfg->panel_order[3]);
            db_printf(&b, "      split horizontal sizes=%d,%d,%d mins=%d,%d,%d\n",
                      (int)lroundf(cfg->artist_sidebar_width),
                      (int)lroundf(cfg->lib_split_sizes[1]),
                      (int)lroundf(cfg->right_sidebar_width),
                      (int)lroundf(cfg->lib_split_mins[0]),
                      (int)lroundf(cfg->lib_split_mins[1]),
                      (int)lroundf(cfg->lib_split_mins[2]));
            db_printf(&b, "        panel artists row-height=%d show-counts=%s group-by=%s visible=%s\n",
                      cfg->artists_row_height,
                      yesno(cfg->artists_show_counts),
                      cfg->artists_group_by[0] ? cfg->artists_group_by : "album_artist",
                      yesno(cfg->show_artist_sidebar));
            db_printf(&b, "        split vertical sizes=%d,%d mins=%d,%d\n",
                      (int)lroundf(cfg->center_split_sizes[0]),
                      (int)lroundf(cfg->center_split_sizes[1]),
                      (int)lroundf(cfg->center_split_mins[0]),
                      (int)lroundf(cfg->center_split_mins[1]));
            db_printf(&b, "          panel albums art-size=%d sort=%s desc=%s reverse-groups=%s align=%s visible=%s\n",
                      cfg->albums_art_size,
                      cfg->albums_sort[0] ? cfg->albums_sort : "year",
                      yesno(cfg->albums_sort_desc),
                      yesno(cfg->albums_reverse_groups),
                      cfg->albums_text_align[0] ? cfg->albums_text_align : "center",
                      yesno(cfg->show_album_grid));
            db_printf(&b, "          panel tracks row-height=%d art-mode=%s art-fit=%s visible=%s\n",
                      cfg->tracks_row_height,
                      mzt_art_mode_name(cfg->tracks_art_mode),
                      mzt_art_fit_name(cfg->tracks_art_fit),
                      yesno(cfg->show_tracks_pane));
            db_printf(&b, "            columns\n");
            format_columns(&b, &cfg->track_cols, "              ", builtin_base,
                           true, cfg->tracks_art_mode);
            char separator_token[sizeof(cfg->ti_separator) * 2U + 5U];
            text_to_tok(cfg->ti_separator, separator_token);
            db_printf(&b, "        panel right-sidebar show-track-info=%s show-queue=%s show-art=%s visible=%s queue-row-height=%d split=%d,%d,%d ti-align=%s ti-vert=%s ti-line-spacing=%d ti-line-mode=%s ti-overflow=%s ti-sep=%s ti-item-spacing=%d ti-order=%d,%d,%d,%d,%d,%d ti-visible=%d,%d,%d,%d,%d,%d ti-opacity=%d,%d,%d,%d,%d,%d ti-size=%d,%d,%d,%d,%d,%d ti-meta-visible=%d,%d,%d,%d,%d,%d,%d,%d ti-meta-when=%d,%d,%d,%d,%d,%d,%d,%d ti-meta-order=",
                      yesno(cfg->show_right_track_info),
                      yesno(cfg->show_right_queue),
                      yesno(cfg->show_right_album_art),
                      yesno(cfg->show_right_sidebar),
                      cfg->rs_queue_row_height,
                      (int)lroundf(cfg->right_split_sizes[0]),
                      (int)lroundf(cfg->right_split_sizes[1]),
                      (int)lroundf(cfg->right_split_sizes[2]),
                      cfg->ti_align[0] ? cfg->ti_align : "left",
                      cfg->ti_vert_align[0] ? cfg->ti_vert_align : "top",
                      cfg->ti_line_spacing,
                      cfg->ti_line_justify ? "justify" : "fixed",
                      /* The built-in base fingerprint must survive preference default changes. */
                      !builtin_base && cfg->ti_overflow_scroll ? "scroll" : "truncate",
                      separator_token,
                      cfg->ti_item_spacing,
                      cfg->ti_field_order[0], cfg->ti_field_order[1], cfg->ti_field_order[2],
                      cfg->ti_field_order[3], cfg->ti_field_order[4], cfg->ti_field_order[5],
                      cfg->ti_field_visible[0] ? 1 : 0, cfg->ti_field_visible[1] ? 1 : 0,
                      cfg->ti_field_visible[2] ? 1 : 0, cfg->ti_field_visible[3] ? 1 : 0,
                      cfg->ti_field_visible[4] ? 1 : 0, cfg->ti_field_visible[5] ? 1 : 0,
                      cfg->ti_field_opacity[0], cfg->ti_field_opacity[1], cfg->ti_field_opacity[2],
                      cfg->ti_field_opacity[3], cfg->ti_field_opacity[4], cfg->ti_field_opacity[5],
                      cfg->ti_field_size[0], cfg->ti_field_size[1], cfg->ti_field_size[2],
                      cfg->ti_field_size[3], cfg->ti_field_size[4], cfg->ti_field_size[5],
                      cfg->ti_meta_visible[0] ? 1 : 0, cfg->ti_meta_visible[1] ? 1 : 0,
                      cfg->ti_meta_visible[2] ? 1 : 0, cfg->ti_meta_visible[3] ? 1 : 0,
                      cfg->ti_meta_visible[4] ? 1 : 0, cfg->ti_meta_visible[5] ? 1 : 0,
                      cfg->ti_meta_visible[6] ? 1 : 0, cfg->ti_meta_visible[7] ? 1 : 0,
                      cfg->ti_meta_when[0], cfg->ti_meta_when[1], cfg->ti_meta_when[2], cfg->ti_meta_when[3],
                      cfg->ti_meta_when[4], cfg->ti_meta_when[5], cfg->ti_meta_when[6], cfg->ti_meta_when[7]);
            for (int pos = 0; pos < MZT_TI_META_COUNT; ++pos) {
                const int key = cfg->ti_meta_order[pos];
                db_printf(&b, "%s%s", pos == 0 ? "" : ",",
                          ti_meta_keys[key >= 0 && key < MZT_TI_META_COUNT ? key : pos]);
            }
            db_printf(&b, "\n");
        } else if (tv == MZT_VIEW_PLAYLISTS) {
            db_printf(&b, "    tab playlists icon=%s visible=%s split=%d,%d list-row-height=%d row-height=%d",
                      icon, vis,
                      (int)lroundf(cfg->playlists_split_sizes[0]),
                      (int)lroundf(cfg->playlists_split_sizes[1]),
                      cfg->playlists_list_row_height,
                      cfg->playlists_row_height);
            if (!builtin_base && cfg->playlist_subtitle != MZT_PL_CLASSIC) {
                if ((unsigned)cfg->playlist_subtitle >= MZT_PL_SUBTITLE_COUNT) return 0U;
                db_printf(&b, " subtitle=%s", playlist_subtitles[cfg->playlist_subtitle]);
            }
            if (!builtin_base && strcmp(cfg->playlist_date_format, MZT_PL_DATE_DEFAULT) != 0) {
                char encoded[sizeof(cfg->playlist_date_format) * 2U + 5U];
                text_to_tok(cfg->playlist_date_format, encoded);
                db_printf(&b, " date-format=%s", encoded);
            }
            db_printf(&b, "\n");
        } else if (tv == MZT_VIEW_SEARCH) {
            db_printf(&b, "    tab search icon=%s visible=%s row-pad=%d\n",
                      icon, vis, cfg->search_row_pad);
        } else if (tv == MZT_VIEW_FILES) {
            /* Saved adjustments are tagged with the hash of the built-in text, so it must not grow. */
            db_printf(&b, "    tab files icon=%s visible=%s mode=%s%s%s row-height=%d sort=%s desc=%s reverse-groups=%s\n",
                      icon, vis, cfg->files_system_mode ? "system" : "library",
                      builtin_base ? "" : " layout=",
                      builtin_base ? "" : files_layout_names[clamp_i(cfg->files_layout, 0, 2)], cfg->files_row_height,
                      cfg->files_sort_field[0] ? cfg->files_sort_field : "name",
                      yesno(cfg->files_sort_desc),
                      yesno(cfg->files_sort_reverse_groups));
        } else if (tv == MZT_VIEW_HISTORY) {
            db_printf(&b, "    tab history icon=%s visible=%s row-height=%d\n",
                      icon, vis, cfg->history_row_height);
        } else if (tv == MZT_VIEW_EXTENSIONS) {
            db_printf(&b, "    tab extensions icon=%s visible=%s grid-cover=%d list-row-height=%d\n",
                      icon, vis, cfg->ext_grid_cover, cfg->ext_list_row_height);
        }
    }

    if (!builtin_base) {
        for (size_t i = 0U; i < sizeof(other_tables) / sizeof(other_tables[0]); ++i) {
            const mzt_col_table *table = (const mzt_col_table *)((const char *)cfg + other_tables[i].offset);
            db_printf(&b, "  columns %s\n", other_tables[i].name);
            format_columns(&b, table, "    ", false, false, MZT_ART_SEPARATE);
        }
        if (cfg->files_start_dir[0] != '\0') {
            db_printf(&b, "  files-start-dir ");
            for (const unsigned char *c = (const unsigned char *)cfg->files_start_dir; *c != 0U; ++c) {
                if (isalnum(*c) || strchr("/_.-", *c) != NULL) db_printf(&b, "%c", *c);
                else db_printf(&b, "%%%02X", (unsigned int)*c);
            }
            db_printf(&b, "\n");
        }
    }
    return b.overflow ? 0U : b.len;
}

size_t mzt_layout_dsl_format(const mzt_layout_config *cfg, char *out, size_t cap) {
    return layout_format(cfg, out, cap, false);
}

size_t mzt_layout_dsl_format_builtin_base(const mzt_layout_config *cfg, char *out, size_t cap) {
    return layout_format(cfg, out, cap, true);
}

bool mzt_atomic_write_file(const char *path, const void *data, size_t len,
                           char *err, size_t err_cap) {
    if (path == NULL || path[0] == '\0' || (data == NULL && len > 0U)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid file path");
        return false;
    }

    /* Settings are often links into a folder kept under version control. Write the file
     * behind the link, because a rename onto the link would replace it. */
    char target[PATH_MAX];
    struct stat st;
    bool exists = lstat(path, &st) == 0;
    if (exists && S_ISLNK(st.st_mode)) {
        if (realpath(path, target) == NULL || stat(target, &st) != 0 || !S_ISREG(st.st_mode)) {
            if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "%s links to a file that is not available", path);
            return false;
        }
        path = target;
    }

    const char *slash = strrchr(path, '/');
    if (slash != NULL && slash > path) {
        char dir[PATH_MAX];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir)) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
            (void)mzt_paths_mkdir_p(dir, 0755);
        }
    }

    /* A name that is taken belongs to something else, which stays. */
    char tmp_path[PATH_MAX];
    int fd = -1;
    for (int attempt = 0; attempt < 1000 && fd < 0; ++attempt) {
        int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%d", path, (long)getpid(), attempt);
        if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
            if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "path too long");
            return false;
        }
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, exists ? 0600 : 0666);
        if (fd < 0 && errno != EEXIST) break;
    }
    FILE *fp = fd >= 0 && (!exists || fchmod(fd, st.st_mode & 0777) == 0) ? fdopen(fd, "wb") : NULL;
    if (fp == NULL) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "open %s: %s", tmp_path, strerror(errno));
        if (fd >= 0) {
            (void)close(fd);
            (void)unlink(tmp_path);
        }
        return false;
    }
    size_t wr = len > 0U ? fwrite(data, 1U, len, fp) : 0U;
    int fl = fflush(fp);
    /* The contents must reach the disk before the rename publishes them. */
    int sy = fl == 0 ? fsync(fileno(fp)) : -1;
    int cl = fclose(fp);
    if (wr != len || fl != 0 || sy != 0 || cl != 0) {
        (void)unlink(tmp_path);
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "write failed for %s", path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "rename %s: %s", path, strerror(e));
        return false;
    }
    return true;
}

bool mzt_layout_dsl_load_file(mzt_layout_config *cfg, const char *path,
                              char *err, size_t err_cap) {
    if (cfg == NULL || path == NULL || path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid layout path");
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
    if (sz <= 0 || sz > 262144L) {
        fclose(fp);
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid layout file size: %s", path);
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

    /* Backward read fallback for legacy JSON layout files if explicitly passed. */
    size_t p = 0U;
    while (p < rd && isspace((unsigned char)buf[p])) p++;
    bool ok = false;
    if (p < rd && buf[p] == '{') {
        ok = mzt_layout_parse_json(cfg, buf, rd);
        if (!ok && err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "failed parsing legacy layout JSON: %s", path);
        }
    } else {
        ok = mzt_layout_dsl_parse(cfg, buf, rd, path, err, err_cap);
    }
    free(buf);
    return ok;
}

bool mzt_layout_dsl_save_file(const mzt_layout_config *cfg, const char *path,
                              char *err, size_t err_cap) {
    if (cfg == NULL || path == NULL || path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid layout path");
        return false;
    }
    char buf[MZT_LAYOUT_DSL_CAP];
    size_t len = mzt_layout_dsl_format(cfg, buf, sizeof(buf));
    if (len == 0U || len >= sizeof(buf)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "layout DSL buffer overflow");
        return false;
    }
    return mzt_atomic_write_file(path, buf, len, err, err_cap);
}
