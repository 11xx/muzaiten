#define USP_EXPR_INTERNAL
#include <ushpar/compiler.h>

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "text.h"

#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error Parameter compilation requires signed zero and finite-value checks
#endif

static_assert(USP_NAME == USP_PACKAGE_ID_MAX + 1, "shared identifier capacity");
static_assert(USP_SIGNALS + USP_PARAMS <= UINT16_MAX, "expression input indices");

enum { LINE_LIMIT = 8192 };

typedef struct parser {
    const char *source;
    uint32_t line, start, cursor, end;
    usp_error *error;
    usp_program program;
    usp_map map;
} parser;

static const usp_span origin = {.line = 1, .column = 1};

static bool fail(usp_error *error, usp_span where, const char *message) {
    if (error) {
        if (strlen(message) >= sizeof error->message) {
            message = "invalid document";
        }
        *error = (usp_error){.where = where};
        memcpy(error->message, message, strlen(message) + 1);
    }
    return false;
}

static usp_span span(const parser *p, uint32_t begin, uint32_t end) {
    return (usp_span){
        .offset = begin,
        .length = end - begin,
        .line = p->line,
        .column = begin - p->start + 1,
    };
}

static bool space(char c) {
    return c == ' ' || c == '\t';
}

static void skip_spaces(parser *p) {
    while (p->cursor < p->end && space(p->source[p->cursor])) {
        ++p->cursor;
    }
}

static usp_span word(parser *p) {
    skip_spaces(p);
    uint32_t begin = p->cursor;
    while (p->cursor < p->end && !space(p->source[p->cursor])) {
        ++p->cursor;
    }
    return span(p, begin, p->cursor);
}

static bool matches(const parser *p, usp_span token, const char *text) {
    return token.length == strlen(text) && !memcmp(p->source + token.offset, text, token.length);
}

static bool identifier(const char *data, size_t length, char name[USP_NAME]) {
    if (!length || length >= USP_NAME || data[0] < 'a' || data[0] > 'z') {
        return false;
    }
    for (size_t i = 1; i < length; ++i) {
        char c = data[i];
        if (c != '_' && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) {
            return false;
        }
    }
    memcpy(name, data, length);
    name[length] = '\0';
    return true;
}

static bool read_name(parser *p, usp_span token, char *name) {
    return identifier(p->source + token.offset, token.length, name) ||
           fail(p->error, token, "expected an identifier matching [a-z][a-z0-9_]{0,39}");
}

static bool reserved(const char *name) {
    return !strcmp(name, "true") || !strcmp(name, "false") || !strcmp(name, "pi") || !strcmp(name, "tau");
}

static int find_signal(const usp_program *program, const char *name) {
    for (int i = 0; i < program->signal_count; ++i) {
        if (!strcmp(program->signal_specs[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static bool read_signals(parser *p, const usp_signal *signals, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const usp_signal *signal = &signals[i];
        const char *end = memchr(signal->name, 0, sizeof signal->name);
        usp_signal *copy = &p->program.signal_specs[i];
        if (!end || !identifier(signal->name, (size_t)(end - signal->name), copy->name) || reserved(copy->name)) {
            return fail(p->error, origin, "invalid or reserved signal name");
        }
        if (find_signal(&p->program, copy->name) >= 0) {
            return fail(p->error, origin, "duplicate signal name");
        }
        if (signal->type != USP_EXPR_SCALAR && signal->type != USP_EXPR_BOOL && signal->type != USP_EXPR_RGB) {
            return fail(p->error, origin, "invalid signal type");
        }
        copy->type = signal->type;
        ++p->program.signal_count;
    }
    return true;
}

static bool header(parser *p, usp_span keyword) {
    if (!matches(p, keyword, "ushpar")) {
        return fail(p->error, keyword, "expected 'ushpar 1 <surface> <id>'");
    }
    usp_span schema = word(p);
    if (!matches(p, schema, "1")) {
        return fail(p->error, schema, "expected schema 1");
    }
    usp_manifest *manifest = &p->program.manifest;
    manifest->schema = USP_PACKAGE_SCHEMA;
    if (!read_name(p, word(p), manifest->surface)) {
        return false;
    }
    p->map.id = word(p);
    return read_name(p, p->map.id, manifest->id);
}

static bool title(parser *p, usp_span keyword) {
    if (!matches(p, keyword, "title")) {
        return fail(p->error, keyword, "expected 'title <display text>'");
    }
    skip_spaces(p);
    usp_span text = span(p, p->cursor, p->end);
    if (!text.length || text.length > USP_PACKAGE_TITLE_MAX) {
        return fail(p->error, text, "title must contain 1 to 120 bytes");
    }
    const char *data = p->source + text.offset;
    if (memchr(data, '\t', text.length)) {
        return fail(p->error, text, "title cannot contain tabs");
    }
    memcpy(p->program.manifest.title, data, text.length);
    p->map.title = text;
    p->cursor = p->end;
    return true;
}

static bool version(parser *p, usp_span keyword) {
    if (!matches(p, keyword, "version")) {
        return fail(p->error, keyword, "expected 'version <positive integer>'");
    }
    usp_span token = word(p);
    if (token.length > USP_EXPR_MAX_SOURCE) {
        return fail(p->error, token, "version token too long");
    }
    uint32_t value = 0;
    for (uint32_t i = 0; i < token.length; ++i) {
        char c = p->source[token.offset + i];
        if (c < '0' || c > '9' || value > (UINT32_MAX - (uint32_t)(c - '0')) / 10) {
            return fail(p->error, token, "version must be a positive 32-bit integer");
        }
        value = value * 10 + (uint32_t)(c - '0');
    }
    if (!value) {
        return fail(p->error, token, "missing or zero version");
    }
    p->program.manifest.version = value;
    return true;
}

static bool capability(parser *p, bool required) {
    usp_manifest *manifest = &p->program.manifest;
    size_t *count = required ? &manifest->required_count : &manifest->preferred_count;
    char (*names)[USP_NAME] = required ? manifest->required : manifest->preferred;
    usp_span token = word(p);
    if (*count == USP_PACKAGE_CAP_MAX) {
        return fail(p->error, token, "too many capabilities");
    }
    char *name = names[*count];
    if (!read_name(p, token, name)) {
        return false;
    }
    for (size_t i = 0; i < manifest->required_count; ++i) {
        if (!strcmp(manifest->required[i], name)) {
            return fail(p->error, token, "capability already required");
        }
    }
    for (size_t i = 0; i < manifest->preferred_count; ++i) {
        if (!strcmp(manifest->preferred[i], name)) {
            return fail(p->error, token, "capability already preferred");
        }
    }
    ++*count;
    return true;
}

static bool site(parser *p) {
    usp_program *program = &p->program;
    usp_span token = word(p);
    if (program->site_count == USP_SITES) {
        return fail(p->error, token, "too many sites");
    }
    usp_site *entry = &program->sites[program->site_count];
    if (!read_name(p, token, entry->name)) {
        return false;
    }
    if (usp_find_site(program, entry->name) >= 0) {
        return fail(p->error, token, "duplicate site");
    }
    if (!read_name(p, word(p), entry->kind)) {
        return false;
    }
    p->map.sites[program->site_count++] = token;
    return true;
}

static bool property_name(parser *p, uint16_t owner, usp_span token, char *name) {
    if (!read_name(p, token, name)) {
        return false;
    }
    if (usp_find_param(&p->program, owner, name) >= 0 || usp_find_binding(&p->program, owner, name) >= 0) {
        return fail(p->error, token, "duplicate property on this site");
    }
    return true;
}

static bool number(parser *p, usp_span token, double *out) {
    const char *data = p->source + token.offset;
    bool negative = token.length && *data == '-';
    size_t sign = negative || (token.length && *data == '+');
    if (!usp_expr_internal_number(data + sign, token.length - sign, out)) {
        return fail(p->error, token, "expected a finite decimal number");
    }
    if (negative) {
        *out = -*out;
    }
    return true;
}

static bool parameter(parser *p) {
    usp_program *program = &p->program;
    usp_span token = word(p);
    if (program->param_count == USP_PARAMS) {
        return fail(p->error, token, "too many parameters");
    }
    usp_param *param = &program->params[program->param_count];
    param->site = (uint16_t)(program->site_count - 1);
    if (!property_name(p, param->site, token, param->name)) {
        return false;
    }
    if (reserved(param->name) || find_signal(program, param->name) >= 0) {
        return fail(p->error, token, "parameter conflicts with a signal or built-in constant");
    }
    usp_span value = word(p);
    if (!number(p, value, &param->value) || !number(p, word(p), &param->minimum)) {
        return false;
    }
    usp_span maximum = word(p);
    if (!number(p, maximum, &param->maximum)) {
        return false;
    }
    if (param->minimum > param->maximum) {
        return fail(p->error, maximum, "maximum below minimum");
    }
    if (param->value < param->minimum || param->value > param->maximum) {
        return fail(p->error, value, "parameter value outside its range");
    }
    p->map.params[program->param_count++] = value;
    return true;
}

static bool binding(parser *p) {
    usp_program *program = &p->program;
    usp_span token = word(p);
    if (program->binding_count == USP_BINDINGS) {
        return fail(p->error, token, "too many bindings");
    }
    usp_binding *entry = &program->bindings[program->binding_count];
    entry->site = (uint16_t)(program->site_count - 1);
    if (!property_name(p, entry->site, token, entry->name)) {
        return false;
    }
    usp_span equal = word(p);
    if (!matches(p, equal, "=")) {
        return fail(p->error, equal, "expected '=' before expression");
    }
    skip_spaces(p);
    usp_span expression = span(p, p->cursor, p->end);
    if (!expression.length || expression.length > USP_EXPR_MAX_SOURCE) {
        return fail(p->error, expression, "binding needs an expression of 1 to 4096 bytes");
    }
    p->map.bindings[program->binding_count++] = expression;
    p->cursor = p->end;
    return true;
}

static bool statement(parser *p, usp_span keyword) {
    if (!keyword.length) {
        return true;
    }
    const usp_manifest *manifest = &p->program.manifest;
    if (!manifest->schema) {
        return header(p, keyword);
    }
    if (!manifest->title[0]) {
        return title(p, keyword);
    }
    if (!manifest->version) {
        return version(p, keyword);
    }
    if (matches(p, keyword, "site")) {
        return site(p);
    }
    if (!p->program.site_count) {
        if (matches(p, keyword, "require")) {
            return capability(p, true);
        }
        if (matches(p, keyword, "prefer")) {
            return capability(p, false);
        }
        return fail(p->error, keyword, "expected require, prefer or site");
    }
    if (matches(p, keyword, "param")) {
        return parameter(p);
    }
    if (matches(p, keyword, "bind")) {
        return binding(p);
    }
    return fail(p->error, keyword, "expected site, param or bind");
}

static bool read_line(parser *p) {
    if (p->end - p->start > LINE_LIMIT) {
        return fail(p->error, span(p, p->start + LINE_LIMIT, p->end), "line exceeds 8192 bytes");
    }
    size_t length = p->end - p->start;
    size_t valid = usp_text_valid_prefix(p->source + p->start, length, true);
    if (valid != length) {
        uint32_t at = p->start + (uint32_t)valid;
        return fail(p->error, span(p, at, at + 1), "invalid UTF-8 or control character");
    }
    uint32_t end = p->end;
    for (uint32_t i = p->start; i < end; ++i) {
        if (p->source[i] == '\r') {
            return fail(p->error, span(p, i, i + 1), "expected LF after CR");
        }
        if (p->end == end && p->source[i] == '/' && i + 1 < end && p->source[i + 1] == '/') {
            p->end = i;
        }
    }
    while (p->end > p->start && space(p->source[p->end - 1])) {
        --p->end;
    }
    p->cursor = p->start;
    if (!statement(p, word(p))) {
        return false;
    }
    if (p->cursor != p->end) {
        return fail(p->error, word(p), "unexpected extra token");
    }
    return true;
}

static bool declarations(parser *p, uint32_t length) {
    p->line = 1;
    while (p->start < length) {
        uint32_t next = p->start;
        while (next < length && p->source[next] != '\n') {
            ++next;
        }
        p->end = next;
        if (next < length && next > p->start && p->source[next - 1] == '\r') {
            --p->end;
        }
        if (!read_line(p)) {
            return false;
        }
        if (next == length) {
            break;
        }
        p->start = next + 1;
        ++p->line;
    }
    if (!p->program.site_count) {
        const usp_manifest *m = &p->program.manifest;
        const char *message = !m->schema     ? "missing ushpar header"
                              : !m->title[0] ? "missing title"
                              : !m->version  ? "missing version"
                                             : "missing site";
        return fail(p->error, span(p, length, length), message);
    }
    return true;
}

typedef struct scope {
    const usp_program *program;
    uint16_t site;
} scope;

static bool resolve(void *context, const char *data, size_t length, uint16_t *index, usp_expr_type *type) {
    const scope *local = context;
    const usp_program *program = local->program;
    int owner = local->site;
    char name[USP_NAME];
    const char *dot = memchr(data, '.', length);
    if (dot) {
        size_t prefix = (size_t)(dot - data);
        if (!identifier(data, prefix, name)) {
            return false;
        }
        owner = usp_find_site(program, name);
        if (owner < 0) {
            return false;
        }
        data = dot + 1;
        length -= prefix + 1;
    }
    if (!identifier(data, length, name)) {
        return false;
    }
    int param = usp_find_param(program, owner, name);
    if (param >= 0) {
        *type = USP_EXPR_SCALAR;
        *index = (uint16_t)(program->signal_count + param);
        return true;
    }
    int signal = dot ? -1 : find_signal(program, name);
    if (signal < 0) {
        return false;
    }
    *type = program->signal_specs[signal].type;
    *index = (uint16_t)signal;
    return true;
}

static bool expressions(parser *p) {
    for (uint16_t i = 0; i < p->program.binding_count; ++i) {
        usp_binding *entry = &p->program.bindings[i];
        scope local = {.program = &p->program, .site = entry->site};
        usp_span text = p->map.bindings[i];
        usp_expr_error error = {0};
        if (!usp_expr_compile(p->source + text.offset, text.length, resolve, &local, &entry->expr, &error)) {
            text.offset += (uint32_t)error.offset;
            text.column += (uint32_t)error.offset;
            text.length = (uint32_t)error.length;
            return fail(p->error, text, error.message);
        }
    }
    return true;
}

bool usp_compile(const char *source, size_t length, const usp_signal *signals, size_t signal_count, usp_program *out,
                 usp_map *map, usp_error *error) {
    if (!source || !out || (!signals && signal_count)) {
        return fail(error, origin, "missing source, program storage or signal schema");
    }
    if (length > USP_PACKAGE_SOURCE_MAX || signal_count > USP_SIGNALS) {
        return fail(error, origin, "source or signal count exceeds capacity");
    }
    parser *p = calloc(1, sizeof *p);
    if (!p) {
        return fail(error, origin, "out of memory compiling document");
    }
    p->source = source;
    p->error = error;
    bool ok = read_signals(p, signals, signal_count) && declarations(p, (uint32_t)length) && expressions(p);
    if (ok) {
        if (map) {
            p->map.hash = usp_hash(source, length);
            *map = p->map;
        }
        *out = p->program;
    }
    free(p);
    return ok;
}
