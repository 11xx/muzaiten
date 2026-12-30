#include "fold_internal.h"

enum {
    CONVENTION_RECORD_SIZE = 28,
    CONVENTION_OPT_IN = 4u,
};

typedef struct convention_record {
    uint32_t id;
    fold_script script;
    uint32_t style;
    uint32_t kind;
    bool is_default;
    fold_str name;
    fold_str languages;
    fold_str summary;
} convention_record;

static convention_record convention_record_at(const fold_tables *t, uint32_t index) {
    const unsigned char *p = t->conventions.data + (size_t)index * CONVENTION_RECORD_SIZE;
    return (convention_record){
        .id = fold_read_u32(p, 0),
        .script = (fold_script)fold_read_u32(p, 4),
        .style = fold_read_u32(p, 8),
        .kind = fold_read_u32(p, 12) & ~(uint32_t)CONVENTION_OPT_IN,
        .is_default = (fold_read_u32(p, 12) & CONVENTION_OPT_IN) == 0,
        .name = fold_read_u32(p, 16),
        .languages = fold_read_u32(p, 20),
        .summary = fold_read_u32(p, 24),
    };
}

/* Han shares its first two styles with Japanese. Styles after pinyin have a separate field in the graph. */
static bool has_style(fold_script script, uint32_t style) {
    if (script == FOLD_SCRIPT_HAN) {
        return style >= FOLD_HAN_PINYIN_STYLE && style <= FOLD_HAN_LOCAL_STYLE;
    }
    if (style >= FOLD_PRESENT_STYLES) {
        return false;
    }
    return style >= 1u && style < (uint32_t)fold_internal_style_count(script);
}

/* Records are in order of id, and each id a Latin spelling names has one. */
bool fold_internal_valid_conventions(const fold_tables *t) {
    fold_convention_set named = {0};
    uint32_t han = 0;
    for (uint32_t i = 0; i < t->conventions.count; i++) {
        convention_record r = convention_record_at(t, i);
        if (i > 0 && r.id <= convention_record_at(t, i - 1).id) {
            return false;
        }
        if (r.script == FOLD_SCRIPT_HAN) {
            if (!has_style(r.script, r.style) || (han & (1u << r.style)) != 0u) {
                return false;
            }
            han |= 1u << r.style;
        }
        fold_conventions_add(&named, r.id);
        bool strings = fold_internal_valid_str(t, r.name) && fold_internal_valid_str(t, r.languages) &&
                       fold_internal_valid_str(t, r.summary);
        if (r.id >= FOLD_MAX_CONVENTIONS || (uint32_t)r.script >= FOLD_SCRIPT_COUNT || !has_style(r.script, r.style) ||
            (r.kind != 1u && r.kind != FOLD_CONVENTION_EXPANSION) || !strings) {
            return false;
        }
    }
    for (size_t s = 0; s < sizeof t->latin_styles / sizeof t->latin_styles[0]; s++) {
        fold_alpha_range range = t->latin_styles[s];
        if (range.begin > t->alpha_rules.count || range.count > t->alpha_rules.count - range.begin) {
            return false;
        }
        for (uint32_t i = 0; i < range.count; i++) {
            if (!fold_conventions_has(&named,
                                      fold_read_u32(t->alpha_rules.data, (size_t)(range.begin + i) * 16u + 4u))) {
                return false;
            }
        }
    }
    return true;
}

bool fold_internal_valid_options(const fold_options *options) {
    return options == NULL || (options->reserved[0] | options->reserved[1] | options->reserved[2]) == 0u;
}

void fold_internal_select(const fold_tables *t, const fold_options *options, fold_selection *out) {
    bool defaults = options == NULL || options->conventions == NULL;
    if (defaults && t == fold_tables_default()) {
        static const fold_selection builtin = FOLD_DEFAULT_SELECTION;
        *out = builtin;
        return;
    }
    *out = (fold_selection){.conventions = fold_conventions_all()};
    if (!defaults) {
        out->conventions = *options->conventions;
    }
    for (uint32_t i = 0; i < t->conventions.count; i++) {
        const unsigned char *row = t->conventions.data + (size_t)i * CONVENTION_RECORD_SIZE;
        uint32_t id = fold_read_u32(row, 0);
        if (defaults && (fold_read_u32(row, 12) & CONVENTION_OPT_IN) != 0u) {
            fold_conventions_remove(&out->conventions, id);
        } else if (defaults || fold_conventions_has(&out->conventions, id)) {
            uint32_t script = fold_read_u32(row, 4);
            uint32_t style = fold_read_u32(row, 8);
            if (script == FOLD_SCRIPT_HAN && style > FOLD_HAN_PINYIN_STYLE) {
                out->han_extra[style - FOLD_HAN_WADE_GILES_STYLE] = (uint16_t)(id + 1u);
            } else {
                fold_conventions_add(&out->styles[script][style], id);
            }
        }
    }
}

bool fold_internal_selected(const fold_selection *selection, fold_script script, int style) {
    return style == 0 || !fold_conventions_is_empty(&selection->styles[script][style]);
}

fold_convention_set fold_conventions_default(const fold_tables *tables) {
    fold_convention_set result = {0};
    const fold_tables *t = NULL;
    if (fold_internal_resolve_tables(tables, &t) == FOLD_OK) {
        for (uint32_t i = 0; i < t->conventions.count; i++) {
            convention_record r = convention_record_at(t, i);
            if (r.is_default) {
                fold_conventions_add(&result, r.id);
            }
        }
    }
    return result;
}

size_t fold_convention_count(const fold_tables *tables) {
    const fold_tables *t = NULL;
    return fold_internal_resolve_tables(tables, &t) == FOLD_OK ? t->conventions.count : 0;
}

fold_status fold_convention_at(const fold_tables *tables, size_t index, fold_convention *out) {
    const fold_tables *t = NULL;
    fold_status st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    if (out == NULL || index >= t->conventions.count) {
        return FOLD_INVALID_ARGUMENT;
    }
    convention_record r = convention_record_at(t, (uint32_t)index);
    fold_str_view name = fold_pool_view(t, r.name);
    fold_str_view languages = fold_pool_view(t, r.languages);
    fold_str_view summary = fold_pool_view(t, r.summary);
    *out = (fold_convention){
        .id = r.id,
        .is_default = r.is_default,
        .is_expansion = r.kind == FOLD_CONVENTION_EXPANSION,
        .name = name.data,
        .name_len = name.len,
        .languages = languages.data,
        .languages_len = languages.len,
        .summary = summary.data,
        .summary_len = summary.len,
    };
    return FOLD_OK;
}

static bool has_language(fold_str_view languages, const char *code, size_t len) {
    size_t begin = 0;
    for (size_t i = 0; i <= languages.len; i++) {
        if (i < languages.len && languages.data[i] != ' ') {
            continue;
        }
        if (i - begin == len && len > 0 && memcmp(languages.data + begin, code, len) == 0) {
            return true;
        }
        begin = i + 1;
    }
    return false;
}

fold_status fold_conventions_find(const fold_tables *tables, const char *key, size_t len, fold_convention_set *set) {
    const fold_tables *t = NULL;
    fold_status st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    if (key == NULL || set == NULL) {
        return FOLD_INVALID_ARGUMENT;
    }
    bool found = false;
    fold_convention_set found_set = *set;
    for (uint32_t i = 0; i < t->conventions.count; i++) {
        convention_record r = convention_record_at(t, i);
        fold_str_view name = fold_pool_view(t, r.name);
        bool named = name.len == len && len > 0 && memcmp(name.data, key, len) == 0;
        if (named || has_language(fold_pool_view(t, r.languages), key, len)) {
            fold_conventions_add(&found_set, r.id);
            found = true;
        }
    }
    if (!found) {
        return FOLD_INVALID_ARGUMENT;
    }
    *set = found_set;
    return FOLD_OK;
}

/* Only departures from the table defaults contribute to the selection hash. */
uint64_t fold_internal_selection_hash(const fold_tables *t, const fold_options *options) {
    if (options == NULL || options->conventions == NULL) {
        return 0;
    }
    uint64_t hash = 0;
    for (uint32_t i = 0; i < t->conventions.count; i++) {
        convention_record r = convention_record_at(t, i);
        uint32_t id = r.id;
        if (fold_conventions_has(options->conventions, id) != r.is_default) {
            hash = (hash ^ (id + 1u)) * UINT64_C(0x9E3779B97F4A7C15);
            hash ^= hash >> 32;
        }
    }
    return hash;
}
