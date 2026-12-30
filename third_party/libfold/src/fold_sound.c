#include "fold_internal.h"

/* Each initial has one short list of rules, in priority order. Even a foreign table must consume input and
 * produce at most one class per input byte. */
static size_t read_classes(fold_str_view rules, const char *word, size_t len, bool initial, fold_str_view *classes) {
    for (size_t start = 0; start < rules.len;) {
        size_t end = start;
        while (end < rules.len && rules.data[end] != ' ') {
            end++;
        }
        const char *key = rules.data + start;
        size_t size = end - start;
        start = end + 1;
        if (size > 0 && *key == '^') {
            if (!initial) {
                continue;
            }
            key++;
            size--;
        }
        const char *split = memchr(key, '=', size);
        if (split == NULL || split == key) {
            continue;
        }
        size_t n = (size_t)(split - key);
        if (n <= len && size - n - 1 <= n && memcmp(key, word, n) == 0) {
            *classes = (fold_str_view){.data = split + 1, .len = size - n - 1};
            return n;
        }
    }
    return 0;
}

/* Lower-case classes are vowels. Retain their quality for one consonant, their positions for two, and
 * only an initial vowel for longer words. */
static size_t compact_key(const fold_tables *t, char *key, size_t len, size_t consonants) {
    if (consonants == 0) {
        return 0;
    }
    size_t out = 1;
    for (size_t i = 1; i < len; i++) {
        char c = key[i];
        if (c >= 'a') {
            if (consonants > 2 && i > 1) {
                continue;
            }
            c = consonants == 1 ? (char)(c - 'a' + 'A') : 'A';
            if (consonants == 2 && key[out - 1] == c) {
                continue;
            }
        } else if (consonants >= 4) {
            uint32_t wide = fold_internal_rule_letter(t, FOLD_LETTERS_SOUND_LONG, (uint32_t)c);
            if (wide >= 'A' && wide <= 'Z') {
                c = (char)wide;
            }
        }
        key[out++] = c;
    }
    return out;
}

static size_t sound_key(const fold_tables *t, const char *word, size_t len, char *key) {
    size_t used = 1;
    size_t consonants = 0;
    key[0] = '~';
    for (size_t pos = 0; pos < len;) {
        if (word[pos] < 'a' || word[pos] > 'z') {
            return 0;
        }
        uint32_t index = (uint32_t)(word[pos] - 'a');
        fold_str_view rules = fold_internal_rule_sequence(t, FOLD_SEQUENCE_SOUND_CLASSES, index);
        fold_str_view classes = {0};
        size_t step = read_classes(rules, word + pos, len - pos, pos == 0, &classes);
        if (step == 0) {
            return 0;
        }
        pos += step;
        for (size_t i = 0; i < classes.len; i++) {
            char c = classes.data[i];
            if (c == '-' || c == key[used - 1]) {
                continue;
            }
            if ((c < 'A' || c > 'Z') && (c < 'a' || c > 'z')) {
                return 0;
            }
            key[used++] = c;
            consonants += c <= 'Z' ? 1u : 0u;
        }
    }
    return compact_key(t, key, used, consonants);
}

/* The list being given keys, and its sets while keys that share a spelling are joined. */
typedef struct sound_pass {
    const fold_allocator *alloc;
    fold_token_list *list;
    fold_set_pool conventions;
    fold_set_pool styles;
} sound_pass;

/* Only the bounded alternatives at this node compete. Merging two styles can make a third compatible. */
static fold_status add_key(sound_pass *pass, size_t first, fold_token key) {
    fold_token_list *list = pass->list;
    fold_style_set allowed = fold_token_styles(list, &key);
    fold_convention_set used = fold_token_conventions(list, &key);
    bool merged = false;
    for (size_t i = first; i < list->count;) {
        fold_token *other = &list->items[i];
        fold_style_set styles = fold_token_styles(list, other);
        if (other->to != key.to || other->begin != key.begin || other->end != key.end ||
            other->text_len != key.text_len ||
            memcmp(list->text + other->text, list->text + key.text, key.text_len) != 0 ||
            !fold_internal_merge_key_styles(key.kind, &allowed, other->kind, &styles)) {
            i++;
            continue;
        }
        fold_convention_set also = fold_token_conventions(list, other);
        fold_internal_conventions_join(&used, &also);
        key.kind &= other->kind;
        key.text = other->text;
        merged = true;
        list->items[i] = list->items[--list->count];
        i = first;
    }
    fold_status st = FOLD_OK;
    if (merged) {
        st = fold_internal_put_styles(pass->alloc, &pass->styles, &allowed, &key.styles);
        if (st == FOLD_OK && !fold_conventions_is_empty(&used)) {
            st = fold_internal_put_set(pass->alloc, &pass->conventions, &used, sizeof used, &key.conventions);
        }
        list->styles = pass->styles.sets;
        list->style_count = pass->styles.count;
        list->style_cap = pass->styles.capacity;
        list->conventions = pass->conventions.sets;
        list->convention_count = pass->conventions.count;
        list->convention_cap = pass->conventions.capacity;
    } else {
        list->text_len += key.text_len;
    }
    list->items[list->count++] = key;
    return st;
}

static bool eligible(const fold_token_list *list, const fold_token *token, uint32_t kinds) {
    if ((token->kind & kinds & (FOLD_TOKEN_FOLD | FOLD_TOKEN_READING)) == 0u || token->text_len == 0) {
        return false;
    }
    char first = list->text[token->text];
    return first >= 'a' && first <= 'z';
}

/* Leave room for one key per spelling. Moving the originals to the end lets us interleave the keys by node. */
static fold_status reserve_keys(const fold_allocator *alloc, fold_token_list *list, size_t extra, size_t bytes) {
    size_t capacity = list->count + extra;
    if (capacity > SIZE_MAX / sizeof *list->items || bytes == SIZE_MAX) {
        return FOLD_CAPACITY;
    }
    char *text = fold_internal_realloc(alloc, list->text, list->text_cap, bytes + 1, 1);
    if (text == NULL) {
        return FOLD_NO_MEMORY;
    }
    list->text = text;
    list->text_cap = bytes + 1;
    fold_token *items = fold_internal_realloc(alloc, list->items, list->capacity * sizeof *items,
                                              capacity * sizeof *items, alignof(fold_token));
    if (items == NULL) {
        return FOLD_NO_MEMORY;
    }
    list->items = items;
    list->capacity = capacity;
    memmove(items + extra, items, list->count * sizeof *items);
    list->count = 0;
    return FOLD_OK;
}

static fold_status add_keys(sound_pass *pass, const fold_tables *t, uint32_t kinds, size_t begin) {
    fold_token_list *list = pass->list;
    for (size_t at = begin; at < list->capacity;) {
        size_t start = list->count;
        uint32_t node = list->items[at].from;
        do {
            list->items[list->count++] = list->items[at++];
        } while (at < list->capacity && list->items[at].from == node);
        size_t first = list->count;
        for (size_t i = start; i < first; i++) {
            fold_token key = list->items[i];
            if (!eligible(list, &key, kinds)) {
                continue;
            }
            size_t len = sound_key(t, list->text + key.text, key.text_len, list->text + list->text_len);
            if (len != 0) {
                key.text = (uint32_t)list->text_len;
                key.text_len = (uint32_t)len;
                key.kind = FOLD_TOKEN_SOUND | (key.kind & (FOLD_TOKEN_BREAK | FOLD_TOKEN_UNSPACED | FOLD_TOKEN_JOINED));
                fold_status st = add_key(pass, first, key);
                if (st != FOLD_OK) {
                    return st;
                }
            }
        }
    }
    list->text[list->text_len] = '\0';
    return FOLD_OK;
}

fold_status fold_internal_add_sounds(const fold_tables *t, const fold_allocator *alloc, uint32_t kinds,
                                     fold_token_list *list) {
    size_t bytes = list->text_len;
    size_t extra = 0;
    for (size_t i = 0; i < list->count; i++) {
        if (eligible(list, &list->items[i], kinds)) {
            if (list->items[i].text_len >= UINT32_MAX - bytes) {
                return FOLD_CAPACITY;
            }
            bytes += list->items[i].text_len + 1u;
            extra++;
        }
    }
    if (extra == 0) {
        return FOLD_OK;
    }
    if (fold_internal_rule_count(t, FOLD_SEQUENCE_SOUND_CLASSES) != 26) {
        return FOLD_INVALID_TABLES;
    }
    fold_status st = reserve_keys(alloc, list, extra, bytes);
    if (st != FOLD_OK) {
        return st;
    }
    sound_pass pass = {
        .alloc = alloc,
        .list = list,
        .conventions = {.sets = list->conventions, .count = list->convention_count, .capacity = list->convention_cap},
        .styles = {.sets = list->styles, .count = list->style_count, .capacity = list->style_cap},
    };
    st = add_keys(&pass, t, kinds, extra);
    fold_internal_free_slots(alloc, &pass.conventions);
    fold_internal_free_slots(alloc, &pass.styles);
    return st;
}
