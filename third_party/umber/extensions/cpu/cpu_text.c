/* CPU text shaping, glyph cache, perceptual gamma coverage, and single-line text geometry. */
#include "cpu.h"
#include "cpu_internal.h"

#include FT_OUTLINE_H
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FT_Int32 native_flags(FT_Face f) {
    return FT_LOAD_TARGET_LIGHT | (FT_HAS_COLOR(f) ? FT_LOAD_COLOR : 0);
}

static int64_t weight_distance(const umber_cpu *c, int weight, int64_t has) {
    int64_t d = has - weight;
    if (!c->text_quarter || (weight >= 400 && weight <= 500 && has >= 400 && has <= 500)) {
        return d < 0 ? -d : d;
    }
    if (weight > 500) {
        return d >= 0 ? d : 1000 - d;
    }
    if (weight < 400) {
        return d <= 0 ? -d : 1000 + d;
    }
    return has < 400 ? 500 - has : 1000 + has;
}

static int pick_face_idx(const umber_cpu *c, uint32_t family, int weight) {
    if (c->face_count <= 0) {
        return -1;
    }
    int best = -1;
    int64_t best_score = c->text_quarter ? INT64_MAX : 1000000;
    for (int i = 0; i < c->face_count; i++) {
        int fam_pen = c->faces[i].family == (int)family ? 0 : 10000;
        if (c->text_quarter && fam_pen && c->faces[i].family != 0) {
            continue;
        }
        int64_t wt_pen = weight_distance(c, weight, c->faces[i].weight);
        int64_t score = fam_pen + wt_pen;
        if (score < best_score) {
            best_score = score;
            best = i;
        }
    }
    return best;
}

static bool ensure_face_px(cpu_face_entry *fe, int px) {
    if (fe == NULL || fe->ft_face == NULL) {
        return false;
    }
    if (fe->current_px == px) {
        return true;
    }
    if (FT_IS_SCALABLE(fe->ft_face)) {
        if (FT_Set_Pixel_Sizes(fe->ft_face, 0u, (FT_UInt)px) != 0) {
            return false;
        }
        fe->strike_scale = 1.0f;
    } else if (fe->ft_face->num_fixed_sizes > 0 && fe->ft_face->available_sizes != NULL) {
        int best = 0;
        int best_diff = abs((int)fe->ft_face->available_sizes[0].height - px);
        for (int si = 1; si < fe->ft_face->num_fixed_sizes; si++) {
            int diff = abs((int)fe->ft_face->available_sizes[si].height - px);
            if (diff < best_diff) {
                best_diff = diff;
                best = si;
            }
        }
        if (FT_Select_Size(fe->ft_face, best) != 0) {
            return false;
        }
        float strike_h = fe->ft_face->size->metrics.y_ppem > 0 ? (float)fe->ft_face->size->metrics.y_ppem
                                                               : (float)fe->ft_face->available_sizes[best].height;
        fe->strike_scale = strike_h > 0.5f ? ((float)px / strike_h) : 1.0f;
    } else {
        return false;
    }
    hb_ft_font_changed(fe->hb_font);
    fe->current_px = px;
    return true;
}

static bool load_one_face(umber_cpu *c, const umber_face *desc) {
    FT_Face f = NULL;
    uint8_t *owned = NULL;
    if (desc->path != NULL) {
        if (FT_New_Face(c->ft, desc->path, desc->index, &f) != 0) {
            return false;
        }
    } else if (desc->data != NULL && desc->size > 0u && desc->size <= (size_t)LONG_MAX) {
        owned = malloc(desc->size);
        if (owned == NULL) {
            return false;
        }
        memcpy(owned, desc->data, desc->size);
        if (FT_New_Memory_Face(c->ft, owned, (FT_Long)desc->size, desc->index, &f) != 0) {
            free(owned);
            return false;
        }
    } else {
        return false;
    }
    hb_font_t *hbf = hb_ft_font_create(f, NULL);
    if (hbf == NULL) {
        FT_Done_Face(f);
        free(owned);
        return false;
    }
    cpu_face_entry *e = &c->faces[c->face_count];
    *e = (cpu_face_entry){
        .ft_face = f,
        .hb_font = hbf,
        .default_load_flags = hb_ft_font_get_load_flags(hbf),
        .font_data = owned,
        .family = desc->family,
        .weight = desc->weight > 0 ? desc->weight : 400,
        .group = (uint16_t)(desc->group >= 0 ? desc->group : 0),
        .current_px = 0,
        .strike_scale = 1.0f,
    };
    if (!ensure_face_px(e, 14)) {
        hb_font_destroy(hbf);
        FT_Done_Face(f);
        free(owned);
        *e = (cpu_face_entry){0};
        return false;
    }
    c->face_count++;
    return true;
}

bool umber_cpu_priv_text_init(umber_cpu *c, const umber_face *faces, int face_count, char *why, size_t why_size) {
    if (FT_Init_FreeType(&c->ft) != 0) {
        if (why != NULL && why_size > 0u) {
            snprintf(why, why_size, "FT_Init_FreeType failed");
        }
        return false;
    }
    c->hb_buf = hb_buffer_create();
    if (c->hb_buf == NULL) {
        if (why != NULL && why_size > 0u) {
            snprintf(why, why_size, "hb_buffer_create failed");
        }
        return false;
    }
    for (int i = 0; i < face_count && c->face_count < UMBER_MAX_FACES; i++) {
        (void)load_one_face(c, &faces[i]);
    }
    return true;
}

static void clear_glyph_cache(umber_cpu *c) {
    for (int i = 0; i < CPU_GLYPH_CACHE_SLOTS; i++) {
        free(c->cache[i].bitmap);
        c->cache[i] = (cpu_glyph_entry){0};
    }
}

void umber_cpu_set_text_quarter(umber_cpu *c, bool enabled) {
    if (!c || c->text_quarter == enabled) {
        return;
    }
    c->text_quarter = enabled;
    clear_glyph_cache(c);
    for (int i = 0; i < c->face_count; i++) {
        cpu_face_entry *fe = &c->faces[i];
        hb_ft_font_set_load_flags(fe->hb_font, enabled ? native_flags(fe->ft_face) : fe->default_load_flags);
        hb_ft_font_changed(fe->hb_font);
    }
}

void umber_cpu_priv_text_deinit(umber_cpu *c) {
    clear_glyph_cache(c);
    for (int i = 0; i < c->face_count; i++) {
        if (c->faces[i].hb_font != NULL) {
            hb_font_destroy(c->faces[i].hb_font);
        }
        if (c->faces[i].ft_face != NULL) {
            FT_Done_Face(c->faces[i].ft_face);
        }
        free(c->faces[i].font_data);
    }
    if (c->hb_buf != NULL) {
        hb_buffer_destroy(c->hb_buf);
    }
    if (c->ft != NULL) {
        FT_Done_FreeType(c->ft);
    }
}

static bool copy_bgra_glyph(cpu_glyph_entry *e, const FT_GlyphSlot g, float sc) {
    int bw = (int)g->bitmap.width;
    int bh = (int)g->bitmap.rows;
    int pitch = g->bitmap.pitch;
    int abs_pitch = abs(pitch);
    int dw = (int)lroundf((float)bw * sc);
    int dh = (int)lroundf((float)bh * sc);
    dw = dw < 1 ? 1 : dw;
    dh = dh < 1 ? 1 : dh;
    if ((size_t)dw > SIZE_MAX / 4u / (size_t)dh) {
        return false;
    }
    e->bitmap = malloc((size_t)dw * (size_t)dh * 4u);
    if (e->bitmap == NULL) {
        return false;
    }
    for (int dy = 0; dy < dh; dy++) {
        int sy = (int)floorf(((float)dy + 0.5f) * (float)bh / (float)dh);
        sy = sy < 0 ? 0 : (sy >= bh ? bh - 1 : sy);
        int src_row = pitch >= 0 ? sy : (bh - 1 - sy);
        const uint8_t *srow = g->bitmap.buffer + (size_t)src_row * (size_t)abs_pitch;
        uint8_t *drow = e->bitmap + (size_t)dy * (size_t)dw * 4u;
        for (int dx = 0; dx < dw; dx++) {
            int sx = (int)floorf(((float)dx + 0.5f) * (float)bw / (float)dw);
            sx = sx < 0 ? 0 : (sx >= bw ? bw - 1 : sx);
            const uint8_t *sp = srow + (size_t)sx * 4u;
            uint8_t a = sp[3];
            uint8_t cr = sp[2];
            uint8_t cg = sp[1];
            uint8_t cb = sp[0];
            if (a > 0u && a < 255u) {
                uint32_t ur = ((uint32_t)cr * 255u + (uint32_t)a / 2u) / (uint32_t)a;
                uint32_t ug = ((uint32_t)cg * 255u + (uint32_t)a / 2u) / (uint32_t)a;
                uint32_t ub = ((uint32_t)cb * 255u + (uint32_t)a / 2u) / (uint32_t)a;
                cr = (uint8_t)(ur > 255u ? 255u : ur);
                cg = (uint8_t)(ug > 255u ? 255u : ug);
                cb = (uint8_t)(ub > 255u ? 255u : ub);
            }
            drow[(size_t)dx * 4u + 0u] = cr;
            drow[(size_t)dx * 4u + 1u] = cg;
            drow[(size_t)dx * 4u + 2u] = cb;
            drow[(size_t)dx * 4u + 3u] = a;
        }
    }
    e->is_color = true;
    e->width = dw;
    e->height = dh;
    e->left = (int)lroundf((float)g->bitmap_left * sc);
    e->top = (int)lroundf((float)g->bitmap_top * sc);
    return true;
}

static bool copy_gray_glyph(cpu_glyph_entry *e, const FT_GlyphSlot g, int smear) {
    int bw = (int)g->bitmap.width;
    int bh = (int)g->bitmap.rows;
    int pitch = g->bitmap.pitch;
    int abs_pitch = abs(pitch);
    if (bw <= 0 || bh <= 0 || bw > INT_MAX - smear) {
        return false;
    }
    int stride = bw + smear;
    if ((size_t)stride > SIZE_MAX / (size_t)bh) {
        return false;
    }
    e->bitmap = malloc((size_t)stride * (size_t)bh);
    if (e->bitmap == NULL) {
        return false;
    }
    if (g->bitmap.pixel_mode == FT_PIXEL_MODE_MONO) {
        for (int row = 0; row < bh; row++) {
            int src_row = pitch >= 0 ? row : (bh - 1 - row);
            const uint8_t *srow = g->bitmap.buffer + (size_t)src_row * (size_t)abs_pitch;
            uint8_t *drow = e->bitmap + (size_t)row * (size_t)stride;
            for (int col = 0; col < bw; col++) {
                drow[col] = ((srow[col >> 3] >> (7 - (col & 7))) & 1u) != 0u ? 255u : 0u;
            }
        }
    } else {
        for (int row = 0; row < bh; row++) {
            int src_row = pitch >= 0 ? row : (bh - 1 - row);
            memcpy(e->bitmap + (size_t)row * (size_t)stride, g->bitmap.buffer + (size_t)src_row * (size_t)abs_pitch,
                   (size_t)bw);
        }
    }
    if (smear) {
        for (int row = 0; row < bh; row++) {
            uint8_t *dst = e->bitmap + (size_t)row * (size_t)stride;
            memset(dst + bw, 0, (size_t)smear);
            for (int pass = 0; pass < smear; pass++) {
                for (int x = stride - 1; x > 0; x--) {
                    int sum = dst[x] + dst[x - 1];
                    dst[x] = (uint8_t)(sum > 255 ? 255 : sum);
                }
            }
        }
    }
    e->is_color = false;
    e->width = stride;
    e->height = bh;
    e->left = g->bitmap_left;
    e->top = g->bitmap_top;
    return true;
}

typedef struct cpu_strike {
    int face_idx, px;
    int smear;
    int line_face;
    float scale;
} cpu_strike;

/* Move each hit to the front of its set. The caller consumes the pixels before the next lookup. */
static cpu_glyph_entry *glyph_slot(umber_cpu *c, uint64_t key) {
    uint32_t slot = (uint32_t)((key * UINT64_C(11400714819323198485)) >> 53) & (uint32_t)(CPU_GLYPH_CACHE_SLOTS - 1);
    if (!c->text_quarter) {
        return &c->cache[slot];
    }
    cpu_glyph_entry *set = &c->cache[slot & ~3u];
    int i = 0;
    while (i < 3 && set[i].used && set[i].key != key) {
        i++;
    }
    if (i) {
        cpu_glyph_entry selected = set[i];
        memmove(set + 1, set, (size_t)i * sizeof *set);
        set[0] = selected;
    }
    return set;
}

static const cpu_glyph_entry *get_cached_glyph(umber_cpu *c, const cpu_strike *s, uint32_t gid, unsigned phase) {
    /* The key carries a 32-bit glyph, 9-bit size (6..256), two phase bits, bold flag,
     * face index and reference face for reduced fallback strikes (zero when unscaled). */
    _Static_assert(UMBER_MAX_FACES <= 255, "reference face fits in one byte");
    uint64_t key = ((uint64_t)s->face_idx << 48) | ((uint64_t)s->px << 32) | gid;
    key |= ((uint64_t)phase << 41) | ((uint64_t)(s->smear > 0) << 47) | ((uint64_t)s->line_face << 56);
    cpu_glyph_entry *e = glyph_slot(c, key);
    if (e->used && e->key == key) {
        return e;
    }
    FT_Face f = c->faces[s->face_idx].ft_face;
    FT_Int32 flags = FT_LOAD_RENDER | (FT_IS_SCALABLE(f) ? FT_LOAD_TARGET_LIGHT : FT_LOAD_COLOR);
    if (FT_Load_Glyph(f, gid, c->text_quarter ? native_flags(f) : flags) != 0) {
        return NULL;
    }
    FT_GlyphSlot g = f->glyph;
    bool embedded = phase && g->format != FT_GLYPH_FORMAT_OUTLINE;
    if (c->text_quarter) {
        if (phase && !embedded) {
            FT_Outline_Translate(&g->outline, (FT_Pos)phase * 16, 0);
        }
        if (FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL) != 0) {
            return NULL;
        }
        unsigned mode = g->bitmap.pixel_mode;
        if (mode != FT_PIXEL_MODE_BGRA && mode != FT_PIXEL_MODE_MONO && mode != FT_PIXEL_MODE_GRAY) {
            return NULL;
        }
    }
    free(e->bitmap);
    *e = (cpu_glyph_entry){.embedded_bitmap = embedded};
    if (g->bitmap.width > 0u && g->bitmap.rows > 0u && g->bitmap.buffer != NULL) {
        bool ok = g->bitmap.pixel_mode == FT_PIXEL_MODE_BGRA ? copy_bgra_glyph(e, g, s->scale)
                                                             : copy_gray_glyph(e, g, s->smear);
        if (!ok) {
            return NULL;
        }
    }
    e->key = key;
    e->used = true;
    return e;
}

static size_t decode_utf8_cp(const char *s, size_t avail, uint32_t *out_cp) {
    if (avail == 0u) {
        *out_cp = 0xFFFDu;
        return 0u;
    }
    unsigned char b0 = (unsigned char)s[0];
    if (b0 < 0x80u) {
        *out_cp = (uint32_t)b0;
        return 1u;
    }
    if ((b0 & 0xE0u) == 0xC0u && avail >= 2u) {
        unsigned char b1 = (unsigned char)s[1];
        if ((b1 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
            if (cp >= 0x80u) {
                *out_cp = cp;
                return 2u;
            }
        }
    } else if ((b0 & 0xF0u) == 0xE0u && avail >= 3u) {
        unsigned char b1 = (unsigned char)s[1];
        unsigned char b2 = (unsigned char)s[2];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(b1 & 0x3Fu) << 6) | (uint32_t)(b2 & 0x3Fu);
            if (cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) {
                *out_cp = cp;
                return 3u;
            }
        }
    } else if ((b0 & 0xF8u) == 0xF0u && avail >= 4u) {
        unsigned char b1 = (unsigned char)s[1];
        unsigned char b2 = (unsigned char)s[2];
        unsigned char b3 = (unsigned char)s[3];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(b1 & 0x3Fu) << 12) |
                          ((uint32_t)(b2 & 0x3Fu) << 6) | (uint32_t)(b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                *out_cp = cp;
                return 4u;
            }
        }
    }
    *out_cp = 0xFFFDu;
    return 1u;
}

static bool shared_script(hb_script_t script) {
    return script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN;
}

static bool same_shaping(hb_script_t a, hb_script_t b) {
    bool alpha_a = a == HB_SCRIPT_LATIN || a == HB_SCRIPT_GREEK || a == HB_SCRIPT_CYRILLIC;
    bool alpha_b = b == HB_SCRIPT_LATIN || b == HB_SCRIPT_GREEK || b == HB_SCRIPT_CYRILLIC;
    return a == b || (alpha_a && alpha_b);
}

static int fallback_face(const umber_cpu *c, const cpu_face_entry *primary, int weight, uint32_t cp,
                         uint32_t selector) {
    int best = -1;
    int64_t best_distance = INT64_MAX;
    for (int i = 0; i < c->face_count; i++) {
        const cpu_face_entry *cand = &c->faces[i];
        if (cand->group != primary->group || cand->family < primary->family) {
            continue;
        }
        if (selector ? !!FT_HAS_COLOR(cand->ft_face) != (selector == 0xFE0Fu) : cand->family == primary->family) {
            continue;
        }
        if (FT_Get_Char_Index(cand->ft_face, cp) == 0u) {
            continue;
        }
        int64_t distance = weight_distance(c, weight, cand->weight);
        if (best < 0 || cand->family < c->faces[best].family ||
            (cand->family == c->faces[best].family && distance < best_distance)) {
            best = i;
            best_distance = distance;
        }
    }
    return best;
}

static int resolve_cp_face_idx(const umber_cpu *c, int primary_idx, int prev_idx, int weight, uint32_t cp,
                               bool inherited, uint32_t selector) {
    const cpu_face_entry *primary = &c->faces[primary_idx];
    if ((cp == 0x200Du || cp == 0x200Cu) && prev_idx >= 0) {
        return prev_idx;
    }
    if (inherited && prev_idx >= 0 && FT_Get_Char_Index(c->faces[prev_idx].ft_face, cp) != 0u) {
        return prev_idx;
    }
    if (c->text_quarter && selector) {
        int match = fallback_face(c, primary, weight, cp, selector);
        if (match >= 0) {
            return match;
        }
    }
    if (FT_Get_Char_Index(primary->ft_face, cp) != 0u) {
        return primary_idx;
    }
    if (prev_idx >= 0 && prev_idx != primary_idx && FT_Get_Char_Index(c->faces[prev_idx].ft_face, cp) != 0u) {
        return prev_idx;
    }
    int best = fallback_face(c, primary, weight, cp, 0);
    return best >= 0 ? best : primary_idx;
}

typedef struct cpu_run_iter {
    const umber_cpu *c;
    const char *text;
    size_t total_len;
    size_t pos;
    int primary_idx;
    int weight;
    hb_unicode_funcs_t *unicode;
    uint32_t previous;
    bool has_pending;
    int pend_fidx;
    hb_script_t pend_script;
    size_t pend_start;
    size_t pend_end;
} cpu_run_iter;

typedef struct cpu_text_run {
    int face_idx;
    hb_script_t script;
    size_t start;
    size_t end;
} cpu_text_run;

static void cpu_run_iter_init(cpu_run_iter *it, const umber_cpu *c, const char *text, size_t total_len, int primary_idx,
                              int weight) {
    *it = (cpu_run_iter){
        .c = c,
        .text = text,
        .total_len = total_len,
        .primary_idx = primary_idx,
        .weight = weight,
        .unicode = hb_unicode_funcs_get_default(),
        .pend_fidx = -1,
        .pend_script = HB_SCRIPT_INVALID,
    };
}

static bool cpu_run_iter_next(cpu_run_iter *it, cpu_text_run *out_run) {
    int run_fidx = -1;
    hb_script_t run_script = HB_SCRIPT_INVALID;
    size_t run_start = 0u;
    size_t run_end = 0u;
    if (it->has_pending) {
        run_fidx = it->pend_fidx;
        run_script = it->pend_script;
        run_start = it->pend_start;
        run_end = it->pend_end;
        it->has_pending = false;
    }
    while (it->pos < it->total_len) {
        size_t cp_start = it->pos;
        uint32_t cp = 0u;
        size_t step = decode_utf8_cp(it->text + it->pos, it->total_len - it->pos, &cp);
        if (step == 0u) {
            break;
        }
        it->pos += step;
        uint32_t sel = 0u;
        if (it->pos < it->total_len) {
            size_t sel_step = decode_utf8_cp(it->text + it->pos, it->total_len - it->pos, &sel);
            if (sel == 0xFE0Fu || sel == 0xFE0Eu) {
                it->pos += sel_step;
            } else {
                sel = 0;
            }
        }
        hb_script_t script = hb_unicode_script(it->unicode, cp);
        bool attach = script == HB_SCRIPT_INHERITED;
        if (it->c->text_quarter) {
            hb_unicode_general_category_t kind = hb_unicode_general_category(it->unicode, cp);
            attach |= it->previous == 0x200Du || (cp >= 0x1F3FBu && cp <= 0x1F3FFu) ||
                      (cp >= 0xE0020u && cp <= 0xE007Fu) || kind == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK ||
                      kind == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
                      kind == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
            attach &= sel != 0xFE0Fu;
        }
        it->previous = sel ? sel : cp;
        int cp_fidx = resolve_cp_face_idx(it->c, it->primary_idx, run_fidx, it->weight, cp, attach, sel);
        bool joins = run_fidx >= 0 && run_fidx == cp_fidx &&
                     (shared_script(script) || run_script == HB_SCRIPT_INVALID || same_shaping(run_script, script));
        if (joins) {
            run_end = it->pos;
            if (run_script == HB_SCRIPT_INVALID && !shared_script(script)) {
                run_script = script;
            }
            continue;
        }
        if (run_fidx >= 0 && run_end > run_start) {
            it->has_pending = true;
            it->pend_fidx = cp_fidx;
            it->pend_script = shared_script(script) ? HB_SCRIPT_INVALID : script;
            it->pend_start = cp_start;
            it->pend_end = it->pos;
            *out_run = (cpu_text_run){.face_idx = run_fidx, .script = run_script, .start = run_start, .end = run_end};
            return true;
        }
        run_fidx = cp_fidx;
        run_script = shared_script(script) ? HB_SCRIPT_INVALID : script;
        run_start = cp_start;
        run_end = it->pos;
    }
    if (run_fidx >= 0 && run_end > run_start) {
        *out_run = (cpu_text_run){.face_idx = run_fidx, .script = run_script, .start = run_start, .end = run_end};
        return true;
    }
    return false;
}

/* Matches shaders/shapes.slang glyph_gamma_cover for monochrome glyph coverage. */
static float glyph_gamma_cover(float cover, const float fg_srgb[3], float inv_gamma, float contrast) {
    float c = cpu_clampf(cover, 0.0f, 1.0f);
    if (c <= 0.0f || c >= 1.0f || (inv_gamma == 1.0f && contrast <= 0.0f)) {
        return c;
    }
    float lum = cpu_clampf(fg_srgb[0] * 0.2126f + fg_srgb[1] * 0.7152f + fg_srgb[2] * 0.0722f, 0.0f, 1.0f);
    if (contrast > 0.0f) {
        float k = contrast * (1.0f - lum);
        c = (c * (1.0f + k)) / (1.0f + k * c);
        if (c >= 1.0f) {
            return 1.0f;
        }
    }
    float a_dark = 1.0f - powf(1.0f - c, inv_gamma);
    float a_light = powf(c, inv_gamma);
    return a_dark + (a_light - a_dark) * lum;
}

static void build_mono_alpha_lut(const uint8_t col[4], umber_text_optics optics, uint8_t out_lut[256]) {
    float fg[3] = {(float)col[0] / 255.0f, (float)col[1] / 255.0f, (float)col[2] / 255.0f};
    float inv_gamma = optics.gamma > 0.0f ? (1.0f / optics.gamma) : 1.0f;
    float contrast = optics.contrast;
    float base_a = (float)col[3] / 255.0f;
    out_lut[0] = 0u;
    for (int cov = 1; cov < 256; cov++) {
        float mapped = glyph_gamma_cover((float)cov / 255.0f, fg, inv_gamma, contrast);
        float a = cpu_clampf(base_a * mapped, 0.0f, 1.0f) * 255.0f + 0.5f;
        out_lut[cov] = a >= 255.0f ? 255u : (uint8_t)a;
    }
}

static void blit_glyph(uint8_t *rgba, int w, int dst_x, int dst_y, int rx0, int ry0, int rx1, int ry1,
                       const cpu_glyph_entry *ge, const uint8_t col[4], const uint8_t alpha_lut[256]) {
    if (ge->is_color) {
        for (int row = ry0; row < ry1; row++) {
            const uint8_t *src = ge->bitmap + ((size_t)row * (size_t)ge->width + (size_t)rx0) * 4u;
            uint8_t *dst = rgba + ((size_t)(dst_y + row) * (size_t)w + (size_t)(dst_x + rx0)) * 4u;
            for (int cx = rx0; cx < rx1; cx++, src += 4, dst += 4) {
                if (src[3] == 0u) {
                    continue;
                }
                uint32_t sa = col[3] == 255u ? (uint32_t)src[3] : (((uint32_t)col[3] * (uint32_t)src[3] + 127u) / 255u);
                cpu_blend_pixel(dst, src[0], src[1], src[2], sa);
            }
        }
        return;
    }
    for (int row = ry0; row < ry1; row++) {
        const uint8_t *src = ge->bitmap + (size_t)row * (size_t)ge->width + (size_t)rx0;
        uint8_t *dst = rgba + ((size_t)(dst_y + row) * (size_t)w + (size_t)(dst_x + rx0)) * 4u;
        for (int cx = rx0; cx < rx1; cx++, src++, dst += 4) {
            uint8_t sa = alpha_lut[*src];
            if (sa != 0u) {
                cpu_blend_pixel(dst, col[0], col[1], col[2], sa);
            }
        }
    }
}

static float native_line_height(const cpu_face_entry *fe, float *ascent) {
    FT_Face f = fe->ft_face;
    FT_Size_Metrics *m = &f->size->metrics;
    if (FT_IS_SCALABLE(f)) {
        *ascent = (float)((FT_MulFix(f->ascender, m->y_scale) + 63) >> 6);
        return (float)((FT_MulFix(f->ascender - f->descender, m->y_scale) + 63) >> 6);
    }
    *ascent = (float)((m->ascender + 63) >> 6);
    return (float)((m->ascender - m->descender + 63) >> 6);
}

static cpu_strike run_strike(umber_cpu *c, int idx, int px, int weight) {
    cpu_face_entry *fe = &c->faces[idx];
    cpu_strike s = {.face_idx = idx, .px = px, .scale = fe->strike_scale};
    if (!c->text_quarter) {
        return s;
    }
    s.scale = 1;
    if (weight >= 600 && fe->weight < 600) {
        s.smear = fe->ft_face->size->metrics.y_ppem / 10;
    }
    if (!FT_IS_SCALABLE(fe->ft_face) && fe->family > 0) {
        int first = pick_face_idx(c, 0, weight);
        if (first >= 0 && ensure_face_px(&c->faces[first], px)) {
            float ascent;
            float height = native_line_height(&c->faces[first], &ascent);
            float strike = native_line_height(fe, &ascent);
            if (height > 0 && strike > 2 * height) {
                s.line_face = first + 1;
                s.scale = height / strike;
            }
        }
    }
    return s;
}

static bool shape_run(umber_cpu *c, const cpu_text_run *run, const char *text, int px) {
    size_t len = run->end - run->start;
    cpu_face_entry *fe = &c->faces[run->face_idx];
    if (!len || len > INT_MAX || !ensure_face_px(fe, px)) {
        return false;
    }
    hb_buffer_t *buf = c->hb_buf;
    hb_buffer_clear_contents(buf);
    hb_buffer_set_cluster_level(buf, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_GRAPHEMES);
    hb_buffer_add_utf8(buf, text + run->start, (int)len, 0, (int)len);
    if (c->text_quarter) {
        hb_direction_t direction = hb_script_get_horizontal_direction(run->script);
        hb_buffer_set_script(buf, run->script);
        hb_buffer_set_direction(buf, direction == HB_DIRECTION_INVALID ? HB_DIRECTION_LTR : direction);
    } else {
        hb_buffer_guess_segment_properties(buf);
    }
    return hb_shape_full(fe->hb_font, buf, NULL, 0, NULL) && hb_buffer_allocation_successful(buf);
}

static float glyph_advance(hb_position_t value, const cpu_strike *s) {
    return (float)value / 64.0f + (value ? (float)s->smear : 0.0f);
}

static bool draw_text_run(umber_cpu *c, uint8_t *rgba, int w, int x0, int y0, int x1, int y1, const cpu_strike *s,
                          float baseline, const uint8_t col[4], const uint8_t alpha_lut[256], float *io_pen_x,
                          float origin, float *measure_left) {
    FT_Face f = c->faces[s->face_idx].ft_face;
    bool quarter = c->text_quarter;
    bool phases = quarter && FT_IS_SCALABLE(f) && !FT_HAS_COLOR(f);
    unsigned int count = 0u;
    hb_glyph_info_t *infos = hb_buffer_get_glyph_infos(c->hb_buf, &count);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(c->hb_buf, &count);
    float base = quarter ? *io_pen_x : 0;
    float pen_x = quarter ? 0 : *io_pen_x;
    for (unsigned int i = 0u; i < count; i++) {
        float offset = (float)pos[i].x_offset / 64.0f;
        float gx = quarter ? base + (pen_x + offset) * s->scale : pen_x + offset * s->scale;
        float oy = -((float)pos[i].y_offset / 64.0f) * s->scale;
        pen_x += glyph_advance(pos[i].x_advance, s) * (quarter ? 1 : s->scale);
        if (!quarter && gx > (float)x1 + 16.0f) {
            return false;
        }
        /* Round the full pen, including offsets and preceding runs, before splitting off the carry. */
        float snapped = phases ? floorf(gx * 4 + 0.5f) * 0.25f : floorf(gx + (quarter ? 0.5f : 0));
        float at = floorf(snapped);
        unsigned phase = (unsigned)((snapped - at) * 4);
        const cpu_glyph_entry *ge = get_cached_glyph(c, s, infos[i].codepoint, phase);
        if (!ge || !ge->bitmap) {
            continue;
        }
        if (ge->embedded_bitmap) {
            at = floorf(gx + 0.5f);
        }
        if (measure_left) {
            *measure_left = fminf(*measure_left, at + (float)ge->left);
            continue;
        }
        float dx = origin + at + (float)ge->left;
        float dy = (quarter ? baseline + roundf(oy) : floorf(baseline + oy)) - (float)ge->top;
        if (!(dx < x1 && dy < y1 && dx + ge->width > x0 && dy + ge->height > y0)) {
            continue;
        }
        int dst_x = (int)dx;
        int dst_y = (int)dy;
        int rx0 = dst_x < x0 ? (x0 - dst_x) : 0;
        int ry0 = dst_y < y0 ? (y0 - dst_y) : 0;
        int rx1 = (int64_t)dst_x + ge->width > x1 ? (x1 - dst_x) : ge->width;
        int ry1 = (int64_t)dst_y + ge->height > y1 ? (y1 - dst_y) : ge->height;
        if (rx0 < rx1 && ry0 < ry1) {
            blit_glyph(rgba, w, dst_x, dst_y, rx0, ry0, rx1, ry1, ge, col, alpha_lut);
        }
    }

    *io_pen_x = quarter ? base + pen_x * s->scale : pen_x;
    return quarter || pen_x <= (float)x1 + 16.0f;
}

static int clamp_text_px(float size) {
    if (!isfinite(size)) {
        return 14;
    }
    float clamped = cpu_clampf(size, 6.0f, 256.0f);
    return (int)lroundf(clamped);
}

void umber_cpu_priv_draw_text(umber_cpu *c, uint8_t *rgba, int w, int h, const umber_frame *frame,
                              const umber_command *cmd) {
    if (!isfinite(cmd->x) || !isfinite(cmd->y) || !isfinite(cmd->w) || !isfinite(cmd->h) || cmd->text == NULL ||
        cmd->length == 0u || c->face_count <= 0) {
        return;
    }
    uint8_t col[4];
    cpu_unpack_rgba(cmd->colour, col);
    if (col[3] == 0u) {
        return;
    }
    int px = clamp_text_px(cmd->p[0]);
    int weight = isfinite(cmd->p[1]) && cmd->p[1] > 0.0f ? (int)lroundf(cpu_clampf(cmd->p[1], 1.0f, 1000.0f)) : 400;
    int primary_idx = pick_face_idx(c, cmd->ref, weight);
    if (primary_idx < 0) {
        return;
    }
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    bool stock = !c->text_quarter;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, stock ? cmd->x : 0, stock ? cmd->y : 0,
                                    stock ? cmd->x + cmd->w : (float)w, stock ? cmd->y + cmd->h : (float)h, &x0, &y0,
                                    &x1, &y1)) {
        return;
    }
    cpu_face_entry *primary_fe = &c->faces[primary_idx];
    if (!ensure_face_px(primary_fe, px)) {
        return;
    }
    float asc = (float)primary_fe->ft_face->size->metrics.ascender / 64.0f;
    float desc = (float)primary_fe->ft_face->size->metrics.descender / 64.0f;
    float height = stock ? asc - desc : native_line_height(primary_fe, &asc);
    float baseline = floorf(cmd->y + (cmd->h - height) * 0.5f + asc + (stock ? 0 : 0.5f));
    uint8_t alpha_lut[256];
    build_mono_alpha_lut(col, c->text_optics, alpha_lut);
    float left = 0;
    /* For ink alignment, measure the whole line before painting. Cache entries may move between visits. */
    for (int pass = !stock && cmd->p[2] == 0 ? 0 : 1; pass <= 1; pass++) {
        float pen_x = stock ? floorf(cmd->x) : 0;
        float origin = stock ? 0 : floorf(cmd->x + 0.5f) - left;
        cpu_run_iter it;
        cpu_run_iter_init(&it, c, cmd->text, (size_t)cmd->length, primary_idx, weight);
        cpu_text_run run;
        while (cpu_run_iter_next(&it, &run)) {
            if (!shape_run(c, &run, cmd->text, px)) {
                continue;
            }
            cpu_strike strike = run_strike(c, run.face_idx, px, weight);
            if (!draw_text_run(c, rgba, w, x0, y0, x1, y1, &strike, baseline, col, alpha_lut, &pen_x, origin,
                               pass ? NULL : &left)) {
                return;
            }
        }
    }
}

static float primary_line_height(umber_cpu *c, int primary_idx, int px) {
    cpu_face_entry *fe = &c->faces[primary_idx];
    if (!ensure_face_px(fe, px)) {
        return (float)px * 1.2f;
    }
    if (c->text_quarter) {
        float ascent;
        return native_line_height(fe, &ascent);
    }
    float asc = (float)fe->ft_face->size->metrics.ascender / 64.0f;
    float desc = (float)fe->ft_face->size->metrics.descender / 64.0f;
    float lh = asc - desc;
    return lh > 1.0f ? lh : (float)px * 1.2f;
}

typedef struct cpu_cluster_span {
    float vis_x0;
    float vis_x1;
    uint32_t byte_start;
    uint32_t byte_end;
    bool rtl;
} cpu_cluster_span;

typedef bool (*cpu_cluster_cb)(const cpu_cluster_span *cl, void *ud);

static float walk_shaped_clusters(umber_cpu *c, const char *text, uint32_t length, int px, int weight, int primary_idx,
                                  cpu_cluster_cb cb, void *ud) {
    float pen_x = 0.0f;
    if (text == NULL || length == 0u) {
        return 0.0f;
    }
    cpu_run_iter it;
    cpu_run_iter_init(&it, c, text, (size_t)length, primary_idx, weight);
    cpu_text_run run;
    while (cpu_run_iter_next(&it, &run)) {
        if (!shape_run(c, &run, text, px)) {
            continue;
        }
        cpu_strike strike = run_strike(c, run.face_idx, px, weight);
        bool rtl = hb_buffer_get_direction(c->hb_buf) == HB_DIRECTION_RTL;
        unsigned int count = 0u;
        hb_glyph_info_t *infos = hb_buffer_get_glyph_infos(c->hb_buf, &count);
        hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(c->hb_buf, &count);
        float base = c->text_quarter ? pen_x : 0;
        float local = c->text_quarter ? 0 : pen_x;
        unsigned int gi = 0u;
        uint32_t prev_rtl_start = (uint32_t)run.end;
        while (gi < count) {
            uint32_t cl_off = infos[gi].cluster;
            float cx0 = pen_x;
            while (gi < count && infos[gi].cluster == cl_off) {
                local += glyph_advance(pos[gi].x_advance, &strike) * (c->text_quarter ? 1 : strike.scale);
                gi++;
            }
            pen_x = c->text_quarter ? base + local * strike.scale : local;
            uint32_t b_start = (uint32_t)run.start + cl_off;
            uint32_t b_end = (uint32_t)run.end;
            if (!rtl) {
                if (gi < count) {
                    b_end = (uint32_t)run.start + infos[gi].cluster;
                }
            } else {
                b_end = prev_rtl_start;
                prev_rtl_start = b_start;
            }
            b_start = b_start > length ? length : b_start;
            b_end = b_end > length ? length : (b_end < b_start ? b_start : b_end);
            cpu_cluster_span span = {
                .vis_x0 = cx0,
                .vis_x1 = pen_x,
                .byte_start = b_start,
                .byte_end = b_end,
                .rtl = rtl,
            };
            if (cb != NULL && !cb(&span, ud)) {
                return pen_x;
            }
        }
    }
    return pen_x;
}

typedef struct cpu_hit_ctx {
    float target_x;
    bool found;
    bool has_any;
    cpu_cluster_span last;
    umber_text_hit_result res;
} cpu_hit_ctx;

static bool cpu_hit_cb(const cpu_cluster_span *cl, void *ud) {
    cpu_hit_ctx *ctx = ud;
    if (!ctx->has_any) {
        ctx->has_any = true;
        if (ctx->target_x <= cl->vis_x0) {
            ctx->res = (umber_text_hit_result){
                .byte_offset = cl->rtl ? cl->byte_end : cl->byte_start,
                .caret_x = cl->vis_x0,
                .trailing = cl->rtl,
            };
            ctx->found = true;
            return false;
        }
    }
    ctx->last = *cl;
    if (ctx->target_x < cl->vis_x1) {
        float mid = 0.5f * (cl->vis_x0 + cl->vis_x1);
        bool left = ctx->target_x < mid;
        bool trailing = cl->rtl ? left : !left;
        ctx->res = (umber_text_hit_result){
            .byte_offset = trailing ? cl->byte_end : cl->byte_start,
            .caret_x = left ? cl->vis_x0 : cl->vis_x1,
            .trailing = trailing,
        };
        ctx->found = true;
        return false;
    }
    return true;
}

bool umber_cpu_text_hit(umber_cpu *c, const char *text, uint32_t length, float size, int weight, uint32_t family,
                        float x, umber_text_hit_result *out) {
    if (c == NULL || out == NULL || c->face_count <= 0 || !isfinite(size) || size <= 0.0f || !isfinite(x)) {
        return false;
    }
    if (text == NULL || length == 0u) {
        *out = (umber_text_hit_result){0};
        return true;
    }
    int px = clamp_text_px(size);
    int wt = weight > 0 ? weight : 400;
    int primary_idx = pick_face_idx(c, family, wt);
    if (primary_idx < 0) {
        return false;
    }
    cpu_hit_ctx ctx = {.target_x = x};
    float total_w = walk_shaped_clusters(c, text, length, px, wt, primary_idx, cpu_hit_cb, &ctx);
    if (ctx.found) {
        *out = ctx.res;
        return true;
    }
    if (ctx.has_any) {
        *out = (umber_text_hit_result){
            .byte_offset = ctx.last.rtl ? ctx.last.byte_start : ctx.last.byte_end,
            .caret_x = ctx.last.vis_x1,
            .trailing = !ctx.last.rtl,
        };
    } else {
        *out = (umber_text_hit_result){
            .byte_offset = length,
            .caret_x = total_w,
            .trailing = true,
        };
    }
    return true;
}

typedef struct cpu_caret_ctx {
    uint32_t byte_offset;
    bool found;
    float caret_x;
} cpu_caret_ctx;

static bool cpu_caret_cb(const cpu_cluster_span *cl, void *ud) {
    cpu_caret_ctx *ctx = ud;
    if (ctx->byte_offset == cl->byte_start) {
        ctx->caret_x = cl->rtl ? cl->vis_x1 : cl->vis_x0;
        ctx->found = true;
        return false;
    }
    if (ctx->byte_offset > cl->byte_start && ctx->byte_offset < cl->byte_end) {
        float t = (float)(ctx->byte_offset - cl->byte_start) / (float)(cl->byte_end - cl->byte_start);
        ctx->caret_x =
            cl->rtl ? (cl->vis_x1 - t * (cl->vis_x1 - cl->vis_x0)) : (cl->vis_x0 + t * (cl->vis_x1 - cl->vis_x0));
        ctx->found = true;
        return false;
    }
    if (ctx->byte_offset == cl->byte_end) {
        ctx->caret_x = cl->rtl ? cl->vis_x0 : cl->vis_x1;
        ctx->found = true;
    }
    return true;
}

bool umber_cpu_text_caret(umber_cpu *c, const char *text, uint32_t length, float size, int weight, uint32_t family,
                          uint32_t byte_offset, umber_text_caret_rect *out) {
    if (c == NULL || out == NULL || c->face_count <= 0 || !isfinite(size) || size <= 0.0f) {
        return false;
    }
    int px = clamp_text_px(size);
    int wt = weight > 0 ? weight : 400;
    int primary_idx = pick_face_idx(c, family, wt);
    if (primary_idx < 0) {
        return false;
    }
    float lh = primary_line_height(c, primary_idx, px);
    if (text == NULL || length == 0u) {
        *out = (umber_text_caret_rect){.x = 0.0f, .y = 0.0f, .height = lh};
        return true;
    }
    uint32_t off = byte_offset > length ? length : byte_offset;
    cpu_caret_ctx ctx = {.byte_offset = off};
    float total_w = walk_shaped_clusters(c, text, length, px, wt, primary_idx, cpu_caret_cb, &ctx);
    *out = (umber_text_caret_rect){
        .x = ctx.found ? ctx.caret_x : (off == 0u ? 0.0f : total_w),
        .y = 0.0f,
        .height = lh,
    };
    return true;
}

typedef struct cpu_sel_ctx {
    uint32_t start_byte;
    uint32_t end_byte;
    float line_h;
    umber_text_sel_rect *out_rects;
    uint32_t capacity;
    uint32_t count;
    bool open;
    float cur_x0;
    float cur_x1;
} cpu_sel_ctx;

static void cpu_sel_flush(cpu_sel_ctx *ctx) {
    if (!ctx->open) {
        return;
    }
    float w = ctx->cur_x1 - ctx->cur_x0;
    if (w > 0.0f) {
        if (ctx->out_rects != NULL && ctx->count < ctx->capacity) {
            ctx->out_rects[ctx->count] = (umber_text_sel_rect){
                .x = ctx->cur_x0,
                .y = 0.0f,
                .width = w,
                .height = ctx->line_h,
            };
        }
        ctx->count++;
    }
    ctx->open = false;
}

static bool cpu_sel_cb(const cpu_cluster_span *cl, void *ud) {
    cpu_sel_ctx *ctx = ud;
    if (cl->byte_end <= ctx->start_byte || cl->byte_start >= ctx->end_byte) {
        return true;
    }
    uint32_t ov_s = cl->byte_start > ctx->start_byte ? cl->byte_start : ctx->start_byte;
    uint32_t ov_e = cl->byte_end < ctx->end_byte ? cl->byte_end : ctx->end_byte;
    if (ov_e <= ov_s) {
        return true;
    }
    float rx0 = cl->vis_x0;
    float rx1 = cl->vis_x1;
    if (cl->byte_end > cl->byte_start && (ov_s > cl->byte_start || ov_e < cl->byte_end)) {
        float span_b = (float)(cl->byte_end - cl->byte_start);
        float t0 = (float)(ov_s - cl->byte_start) / span_b;
        float t1 = (float)(ov_e - cl->byte_start) / span_b;
        float w = cl->vis_x1 - cl->vis_x0;
        rx0 = cl->rtl ? (cl->vis_x1 - t1 * w) : (cl->vis_x0 + t0 * w);
        rx1 = cl->rtl ? (cl->vis_x1 - t0 * w) : (cl->vis_x0 + t1 * w);
    }
    if (rx1 <= rx0) {
        return true;
    }
    if (ctx->open && fabsf(rx0 - ctx->cur_x1) < 0.75f) {
        if (rx1 > ctx->cur_x1) {
            ctx->cur_x1 = rx1;
        }
    } else {
        cpu_sel_flush(ctx);
        ctx->open = true;
        ctx->cur_x0 = rx0;
        ctx->cur_x1 = rx1;
    }
    return true;
}

uint32_t umber_cpu_text_selection_rects(umber_cpu *c, const char *text, uint32_t length, float size, int weight,
                                        uint32_t family, uint32_t start_byte, uint32_t end_byte,
                                        umber_text_sel_rect *out_rects, uint32_t capacity) {
    if (c == NULL || text == NULL || length == 0u || c->face_count <= 0 || !isfinite(size) || size <= 0.0f) {
        return 0u;
    }
    if (start_byte > end_byte) {
        uint32_t tmp = start_byte;
        start_byte = end_byte;
        end_byte = tmp;
    }
    start_byte = start_byte > length ? length : start_byte;
    end_byte = end_byte > length ? length : end_byte;
    if (start_byte >= end_byte) {
        return 0u;
    }
    int px = clamp_text_px(size);
    int wt = weight > 0 ? weight : 400;
    int primary_idx = pick_face_idx(c, family, wt);
    if (primary_idx < 0) {
        return 0u;
    }
    cpu_sel_ctx ctx = {
        .start_byte = start_byte,
        .end_byte = end_byte,
        .line_h = primary_line_height(c, primary_idx, px),
        .out_rects = out_rects,
        .capacity = capacity,
    };
    (void)walk_shaped_clusters(c, text, length, px, wt, primary_idx, cpu_sel_cb, &ctx);
    cpu_sel_flush(&ctx);
    return ctx.count;
}
