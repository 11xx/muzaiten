/*
 * libfold: freestanding C11 universal text-folding, transliteration, and
 * tokenization library. Released into the public domain under The Unlicense.
 *
 * Standing API defaults:
 * - Compatibility: before 1.0 a minor version, such as 0.4, can change this
 *   interface, and the shared library then has another name. Patch versions
 *   keep the functions, the size and layout of the public records, the meaning
 *   of each constant declared here and the default conventions. The id and name
 *   of a convention keep their meaning in every version.
 * - Encoding: all text inputs and outputs are UTF-8 (const char * + byte len).
 *   Each byte that cannot be decoded reads as one U+FFFD. Lengths are in bytes
 *   unless named *_scalars or src_index_len (Unicode scalar counts). Output
 *   text buffers end in a NUL that the length leaves out. Use the length: a
 *   text can contain NUL. A source may be NULL only when its length is zero.
 * - Tables: pass NULL for tables to use the compiled-in .rodata tables.
 *   A fold_tables instance loaded by fold_tables_from_memory borrows its input
 *   byte buffer for the lifetime of the tables instance and is immutable.
 * - Ownership and allocation: pass NULL for alloc to use the hosted libc
 *   allocator (unavailable when built with FOLD_FREESTANDING). In freestanding
 *   builds, pass a caller allocator or fold_arena_allocator(). Free results
 *   with fold_result_free(), fold_all_free() or fold_tokens_free(), using the
 *   same allocator. The items, texts, maps, style and convention arrays of a list
 *   belong to the list: do not free them alone or change its pointers, counts
 *   or capacities.
 * - Out-parameters: must be non-NULL unless a function says otherwise, and are
 *   left unchanged on failure. Success overwrites them, so free an earlier
 *   result first.
 * - Thread safety: all functions are reentrant and hold no mutable global
 *   state. Tables may be shared across threads. Each call needs an output of
 *   its own and an allocator that is private to the thread or safe to share.
 */

#ifndef FOLD_H
#define FOLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef FOLD_API
#if defined(__GNUC__) && !defined(__wasm__)
#define FOLD_API __attribute__((visibility("default")))
#else
#define FOLD_API
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FOLD_SEGMENT_SEPARATOR '\x1F'

/* What a token is. One token can be several: 京 is both as written and the primary fold. */
#define FOLD_TOKEN_SURFACE (UINT32_C(1) << 0) /* As written, in NFC. */
#define FOLD_TOKEN_CHARACTER (UINT32_C(1) << 1) /* As written, and one character of a script without spaces. */
#define FOLD_TOKEN_FOLD (UINT32_C(1) << 2) /* In the primary fold. */
#define FOLD_TOKEN_READING (UINT32_C(1) << 3) /* In an alternate reading. */
#define FOLD_TOKEN_JOINED (UINT32_C(1) << 4) /* Several words without the break between them: wangfei. */
#define FOLD_TOKEN_SILENT (UINT32_C(1) << 5) /* Text that is read as nothing. Has no letters. */
/* Of a script that leaves out the spaces between words always or at times, so a break found there says little. Marked
 * wherever it applies, and not a kind to ask for. */
#define FOLD_TOKEN_UNSPACED (UINT32_C(1) << 6)
/* A written break stands before it: a space or punctuation, and not just an apostrophe. Every token that starts at the
 * same place agrees. Marked wherever it applies, and not a kind to ask for. */
#define FOLD_TOKEN_BREAK (UINT32_C(1) << 7)

/* An approximate key for a Latin fold, reading or join. Match only to other sound keys, after exact spellings.
 * The key starts with ~ and uses upper-case ASCII. With one or two consonants, require more evidence. */
#define FOLD_TOKEN_SOUND (UINT32_C(1) << 8)

/* The tokens for exact word search. */
#define FOLD_TOKENS_INDEX (FOLD_TOKEN_CHARACTER | FOLD_TOKEN_FOLD | FOLD_TOKEN_READING | FOLD_TOKEN_JOINED)

#define FOLD_PROFILE_FULL (UINT32_C(1) << 0)
#define FOLD_PROFILE_UNLICENSE_CORE (UINT32_C(1) << 1)

/* Only FOLD_OK means success. Treat a value that is not listed here as a failure: later releases can add some. */
typedef uint32_t fold_status;
enum {
    FOLD_OK = 0,
    FOLD_INVALID_ARGUMENT = 1,
    FOLD_INVALID_TABLES = 2,
    FOLD_NO_ALLOCATOR = 3,
    FOLD_NO_MEMORY = 4, /* No storage, or a buffer that cannot grow further. */
    FOLD_CAPACITY = 5, /* The text is longer than the result can describe. */
    FOLD_OVERFLOW = 6, /* A size calculation does not fit in size_t. */
};

typedef struct fold_tables fold_tables;

/* alloc and free are required together, and realloc may be NULL. Sizes and alignments are in bytes. Return aligned
 * storage or NULL. realloc can receive a NULL ptr with old_size zero, and leaves the old storage alone when it fails.
 * user must stay valid until the results are freed. */
typedef struct fold_allocator {
    void *(*alloc)(void *user, size_t size, size_t align);
    void *(*realloc)(void *user, void *ptr, size_t old_size, size_t new_size, size_t align);
    void (*free)(void *user, void *ptr, size_t old_size, size_t align);
    void *user;
} fold_allocator;

/* Caller storage for fold_arena_allocator. Freeing one allocation gives nothing back; fold_arena_reset ends the life
 * of everything allocated from the arena. A failed call can use up space. */
typedef struct fold_arena {
    unsigned char *buffer;
    size_t capacity;
    size_t offset;
} fold_arena;

enum {
    FOLD_MAX_CONVENTIONS = 256,
};

/* A set of conventions by id. Ids are below FOLD_MAX_CONVENTIONS in every release with this interface. */
typedef struct fold_convention_set {
    uint64_t bits[FOLD_MAX_CONVENTIONS / 64];
} fold_convention_set;

/* One named way to spell a script in Latin letters. Its id and name keep their meaning in every version. The strings
 * belong to the tables, live as long as they do, and have no terminating NUL; languages holds ISO 639 codes and
 * spaces. */
typedef struct fold_convention {
    uint32_t id;
    bool is_expansion; /* A spelling people type although it does not follow the letter, such as miller for Müller. */
    bool is_default; /* Selected when the caller supplies no convention set. */
    const char *name;
    size_t name_len;
    const char *languages;
    size_t languages_len;
    const char *summary;
    size_t summary_len;
} fold_convention;

typedef struct fold_options {
    /* NULL options or a NULL set select the table defaults. An empty set selects only the primary fold.
     * Conventions sharing a script variant can combine, as German and Nordic do in a text with both. */
    const fold_convention_set *conventions;
    uint64_t reserved[3]; /* Zero, or the call fails. */
} fold_options;

typedef struct fold_result {
    char *text;
    size_t text_len;
    size_t text_cap;
    /* For each scalar of text, the position in the original text, in scalars from zero, of the letter it was read from.
     * NULL when the function gives no map. Letters can share a position, and a combining mark may have none. A position
     * marks where a letter begins: use the ranges of a token for both ends of a word. */
    uint32_t *src_index;
    size_t src_index_len;
    size_t src_index_cap;
    fold_convention_set conventions; /* What this reading uses; empty for the primary fold. */
} fold_result;

typedef struct fold_all_result {
    fold_result *items;
    size_t count;
    size_t capacity;
    bool complete; /* False when a limit left out readings, or may have. */
} fold_all_result;

/* An opaque set of compatible readings. The bits have no meaning to callers and their layout may change in
 * each release. Compare sets only within one token list. */
typedef struct fold_style_set {
    uint64_t bits[8];
} fold_style_set;

/* A word of a text in one spelling. from and to number the places between the words of this one text, in text order. A
 * token can come after another when its from is the other's to, and both belong to one reading when fold_styles_agree
 * says so. Tokens with equal from and to are spellings of the same words. */
typedef struct fold_token {
    uint32_t text; /* Offset of the letters in the list's text. They have no terminating NUL. */
    uint32_t text_len;
    uint32_t begin; /* What it was read from, in Unicode scalars and in bytes, end exclusive. */
    uint32_t end;
    uint32_t byte_begin;
    uint32_t byte_end;
    uint32_t from;
    uint32_t to;
    uint32_t kind; /* FOLD_TOKEN_* bits. Test the ones you know and ignore the rest. */
    uint32_t conventions; /* Read it with fold_token_conventions. */
    uint32_t styles; /* Index for fold_token_styles. Equal indexes in a list need no intersection. */
} fold_token;

/* Every token of a text, sorted by from; the primary fold comes first among equals. */
typedef struct fold_token_list {
    char *text;
    size_t text_len;
    size_t text_cap;
    fold_token *items;
    size_t count;
    size_t capacity;
    fold_convention_set *conventions;
    size_t convention_count;
    size_t convention_cap;
    fold_style_set *styles;
    size_t style_count;
    size_t style_cap;
    uint32_t last; /* The place after the last word. */
    bool complete; /* False when a limit left out spellings, or may have. */
    bool ends_in_break; /* Whether a written break follows the last word. */
} fold_token_list;

/* How ambiguous the Chinese reading of a text is, with the default conventions. A diagnostic: capped says nothing about
 * whether fold_all or fold_tokens is complete. */
typedef struct fold_census_info {
    uint32_t positions; /* Places with a choice of reading. */
    uint64_t product; /* Their combinations, at most UINT64_MAX. */
    uint32_t variants; /* The combinations kept. */
    bool capped; /* Whether some were left out. */
    size_t alternate_scalars; /* Letters in all the alternate readings of the text, in any script. */
} fold_census_info;

/* The revision of the readings the engine produces, which is not the version of the package. */
FOLD_API uint32_t fold_version(void);
/* A key for saved output. It differs when the engine, the tables or the chosen conventions do. Store the kinds of token
 * asked for beside it. 0 when the options or tables are invalid. */
FOLD_API uint64_t fold_cache_signature(const fold_tables *tables, const fold_options *options);
FOLD_API uint32_t fold_tables_profile_flags(const fold_tables *tables);

FOLD_API const fold_tables *fold_tables_default(void);
FOLD_API size_t fold_tables_storage_size(void);
FOLD_API size_t fold_tables_storage_align(void);

/* Validate an MZFT buffer into storage of fold_tables_storage_size() bytes, aligned to fold_tables_storage_align().
 * Keep both unchanged while the tables are in use, and release them yourself. Folding with an accepted buffer stays in
 * bounds and comes to an end, but its readings are not checked: compare a checksum first if it could be damaged. */
FOLD_API fold_status fold_tables_from_memory(const unsigned char *data, size_t size, void *storage, size_t storage_size,
                                             const fold_tables **out);

static inline bool fold_conventions_has(const fold_convention_set *set, uint32_t id) {
    return id < FOLD_MAX_CONVENTIONS && ((set->bits[id / 64u] >> (id % 64u)) & 1u) != 0u;
}

static inline void fold_conventions_add(fold_convention_set *set, uint32_t id) {
    if (id < FOLD_MAX_CONVENTIONS) {
        set->bits[id / 64u] |= UINT64_C(1) << (id % 64u);
    }
}

static inline void fold_conventions_remove(fold_convention_set *set, uint32_t id) {
    if (id < FOLD_MAX_CONVENTIONS) {
        set->bits[id / 64u] &= ~(UINT64_C(1) << (id % 64u));
    }
}

static inline bool fold_conventions_is_empty(const fold_convention_set *set) {
    return (set->bits[0] | set->bits[1] | set->bits[2] | set->bits[3]) == 0u;
}

/* Include every convention, even those added in a future release. */
static inline fold_convention_set fold_conventions_all(void) {
    fold_convention_set all = {{UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX}};
    return all;
}

/* The set of styles that permit this token. Index zero places no restriction on another token. */
static inline fold_style_set fold_token_styles(const fold_token_list *list, const fold_token *token) {
    const fold_style_set any = {
        {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX}};
    return token->styles == 0u ? any : list->styles[token->styles - 1u];
}

/* Keep the styles that permit both parts of a path through one token list. */
static inline fold_style_set fold_styles_intersect(fold_style_set a, fold_style_set b) {
    for (size_t i = 0; i < sizeof a.bits / sizeof a.bits[0]; i++) {
        a.bits[i] &= b.bits[i];
    }
    return a;
}

/* True if the intersection still allows one spelling throughout the path. For Müller Müller, mueller mueller
 * agrees, but mueller muller mixes the German spelling and the primary fold. */
FOLD_API bool fold_styles_agree(fold_style_set styles);

/* The conventions a token's spelling uses; empty for the primary fold. */
static inline fold_convention_set fold_token_conventions(const fold_token_list *list, const fold_token *token) {
    fold_convention_set none = {{0, 0, 0, 0}};
    return token->conventions > 0u ? list->conventions[token->conventions - 1u] : none;
}

/* A copy of the table defaults to extend or restrict. Invalid tables give an empty set. */
FOLD_API fold_convention_set fold_conventions_default(const fold_tables *tables);

/* The conventions the tables hold, in order of id. */
FOLD_API size_t fold_convention_count(const fold_tables *tables);
FOLD_API fold_status fold_convention_at(const fold_tables *tables, size_t index, fold_convention *out);

/* Add to set the convention with this name (latin-german), or every convention that serves this language (pt), both
 * in lower case. FOLD_INVALID_ARGUMENT, with set unchanged, when there is none. */
FOLD_API fold_status fold_conventions_find(const fold_tables *tables, const char *key, size_t len,
                                           fold_convention_set *set);

/* Initialize a freestanding bump allocator over caller-supplied storage. */
FOLD_API fold_allocator fold_arena_allocator(fold_arena *arena, unsigned char *buffer, size_t capacity);
FOLD_API void fold_arena_reset(fold_arena *arena);

/* Primary fold with Unicode scalar source-index highlight map. */
FOLD_API fold_status fold_primary(const fold_tables *tables, const fold_allocator *alloc, const char *src,
                                  size_t src_len, fold_result *out);

/* Primary fold without source-index map (query-side hot path). */
FOLD_API fold_status fold_text(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                               fold_result *out);

/* Primary fold followed by distinct alternate readings joined by U+001F. At most 128 readings are returned, so
 * long ambiguous text gets a selection of its combinations. complete then receives false, with the meaning it has in
 * fold_all_result. Pass NULL if it does not matter. */
FOLD_API fold_status fold_segments(const fold_tables *tables, const fold_allocator *alloc, const char *src,
                                   size_t src_len, const fold_options *options, bool *complete, fold_result *out);

/* The readings fold_segments returns, each with a scalar source-index map and the conventions it uses, primary
 * first. A text that two script variants spell alike is listed once, under the first of them. A letter that several
 * chosen Latin conventions spell alike credits each. */
FOLD_API fold_status fold_all(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                              const fold_options *options, fold_all_result *out);

/* The words of a text for a search index, however long. kinds needs one of SURFACE, CHARACTER, FOLD and READING, which
 * JOINED and SILENT then add to. SOUND adds keys for the requested FOLD and READING edges, including requested joins.
 * complete tells when a limit left out a spelling. Joins cover the short stretches of docs/search.md. */
FOLD_API fold_status fold_tokens(const fold_tables *tables, const fold_allocator *alloc, const char *src,
                                 size_t src_len, uint32_t kinds, const fold_options *options, fold_token_list *out);

/* Count Han polyphone positions, product, variants, and alternate length. */
FOLD_API fold_status fold_census(const fold_tables *tables, const fold_allocator *alloc, const char *src,
                                 size_t src_len, fold_census_info *out);

/* Freestanding UAX #15 NFC normalization using the table Unicode version. */
FOLD_API fold_status fold_normalize_nfc(const fold_tables *tables, const fold_allocator *alloc, const char *src,
                                        size_t src_len, fold_result *out);

FOLD_API void fold_result_free(const fold_allocator *alloc, fold_result *res);
FOLD_API void fold_all_free(const fold_allocator *alloc, fold_all_result *res);
FOLD_API void fold_tokens_free(const fold_allocator *alloc, fold_token_list *list);

#ifdef __cplusplus
}
#endif

#endif
