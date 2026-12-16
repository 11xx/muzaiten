#define USP_EXPR_INTERNAL
#include <ushpar/bake.h>

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <string.h>

#ifdef __FAST_MATH__
#error Parameter pooling requires signed zero
#endif

static_assert(USP_PACKAGE_TITLE_MAX <= UINT8_MAX && USP_PACKAGE_ID_MAX <= UINT8_MAX && USP_NAME <= UINT8_MAX + 1,
              "baked string lengths must fit in one byte");
static_assert(USP_PACKAGE_CAP_MAX <= UINT16_MAX, "capability counts must fit in one field");

static bool valid_symbol(const char *name) {
    static const char letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    static const char *const reserved[] = {
        "auto", "bool",     "break",    "case",     "char",  "const",    "continue", "default", "do",     "double",
        "else", "enum",     "extern",   "false",    "float", "for",      "goto",     "if",      "inline", "int",
        "long", "register", "restrict", "return",   "short", "signed",   "sizeof",   "static",  "struct", "switch",
        "true", "typedef",  "union",    "unsigned", "void",  "volatile", "while",    "main",
    };
    if (!name || !*name || !strchr(letters, *name)) {
        return false;
    }
    for (size_t i = 1; name[i]; ++i) {
        if (i >= 63 || !(strchr(letters, name[i]) || strchr("0123456789_", name[i]))) {
            return false;
        }
    }
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; ++i) {
        if (!strcmp(name, reserved[i])) {
            return false;
        }
    }
    return true;
}

/* Numeric bytes preserve UTF-8 independently of the C execution character set
   and avoid the translation limit on concatenated string literals. */
static bool emit_text(FILE *f, const char *s, size_t capacity) {
    const char *end = memchr(s, 0, capacity);
    if (!end || end == s || fprintf(f, "        %zu,", (size_t)(end - s)) < 0) {
        return false;
    }
    for (const char *p = s; p != end; ++p) {
        if (fprintf(f, "%u,", (unsigned)(unsigned char)*p) < 0) {
            return false;
        }
    }
    return fputc('\n', f) != EOF;
}

static bool emit_strings(FILE *f, const usp_program *p) {
    const usp_manifest *m = &p->manifest;
    if (!emit_text(f, m->id, sizeof m->id) || !emit_text(f, m->title, sizeof m->title) ||
        !emit_text(f, m->surface, sizeof m->surface)) {
        return false;
    }
    for (size_t i = 0; i < m->required_count; ++i) {
        if (!emit_text(f, m->required[i], sizeof m->required[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < m->preferred_count; ++i) {
        if (!emit_text(f, m->preferred[i], sizeof m->preferred[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < p->signal_count; ++i) {
        if (!emit_text(f, p->signal_specs[i].name, USP_NAME)) {
            return false;
        }
    }
    for (size_t i = 0; i < p->site_count; ++i) {
        if (!emit_text(f, p->sites[i].name, USP_NAME) || !emit_text(f, p->sites[i].kind, USP_NAME)) {
            return false;
        }
    }
    for (size_t i = 0; i < p->param_count; ++i) {
        if (!emit_text(f, p->params[i].name, USP_NAME)) {
            return false;
        }
    }
    for (size_t i = 0; i < p->binding_count; ++i) {
        if (!emit_text(f, p->bindings[i].name, USP_NAME)) {
            return false;
        }
    }
    return true;
}

static bool emit_expression(FILE *f, const usp_expr *e, size_t inputs) {
    if ((unsigned)e->type > USP_EXPR_RGB || !e->count || e->count > USP_EXPR_MAX_OPS || e->dep_count > e->count ||
        fprintf(f, "%u,%u,%u,\n", (unsigned)e->type, (unsigned)e->dep_count, (unsigned)e->count) < 0) {
        return false;
    }
    for (size_t i = 0; i < e->dep_count; ++i) {
        if (e->deps[i] >= inputs || fprintf(f, "        %u,\n", (unsigned)e->deps[i]) < 0) {
            return false;
        }
    }
    for (size_t i = 0; i < e->count; ++i) {
        const usp_expr_instruction *ins = &e->code[i];
        unsigned tag = ((unsigned)ins->type << 8) | ins->op;
        if (ins->op > USP_EXPR_MAKE_RGB || ins->type > USP_EXPR_RGB ||
            (ins->op == USP_EXPR_LOAD && ins->index >= inputs) ||
            fprintf(f, "        %u,%u,%u,%u,\n", (unsigned)ins->offset, (unsigned)ins->length, (unsigned)ins->index,
                    tag) < 0) {
            return false;
        }
    }
    return true;
}

typedef struct param_pool {
    const usp_param *entries[USP_PARAMS];
    size_t count;
} param_pool;

static bool identical(double a, double b) {
    return a == b && !!signbit(a) == !!signbit(b);
}

static size_t intern(param_pool *pool, const usp_param *param) {
    for (size_t i = 0; i < pool->count; ++i) {
        const usp_param *entry = pool->entries[i];
        if (identical(entry->value, param->value) && identical(entry->minimum, param->minimum) &&
            identical(entry->maximum, param->maximum)) {
            return i;
        }
    }
    pool->entries[pool->count] = param;
    return pool->count++;
}

static bool emit_fields(FILE *f, const usp_program *p, param_pool *pool) {
    if (fprintf(f, "        %zu,%zu,%u,%u,%u,%u,\n", p->manifest.required_count, p->manifest.preferred_count,
                (unsigned)p->signal_count, (unsigned)p->site_count, (unsigned)p->param_count,
                (unsigned)p->binding_count) < 0) {
        return false;
    }
    for (size_t i = 0; i < p->signal_count; ++i) {
        unsigned type = (unsigned)p->signal_specs[i].type;
        if (type > USP_EXPR_RGB || fprintf(f, "        %u,\n", type) < 0) {
            return false;
        }
    }
    for (size_t i = 0; i < p->param_count; ++i) {
        unsigned site = p->params[i].site;
        if (site >= p->site_count || fprintf(f, "        %u,%zu,\n", site, intern(pool, &p->params[i])) < 0) {
            return false;
        }
    }
    if (fprintf(f, "        %zu,\n", pool->count) < 0) {
        return false;
    }
    for (size_t i = 0; i < p->binding_count; ++i) {
        const usp_binding *b = &p->bindings[i];
        if (b->site >= p->site_count || fprintf(f, "        %u,", (unsigned)b->site) < 0 ||
            !emit_expression(f, &b->expr, (size_t)p->signal_count + p->param_count)) {
            return false;
        }
    }
    return true;
}

static bool triple(FILE *f, double x, double y, double z) {
    return fputs("        ", f) != EOF && usp_expr_internal_emit_number(f, x) && fputc(',', f) != EOF &&
           usp_expr_internal_emit_number(f, y) && fputc(',', f) != EOF && usp_expr_internal_emit_number(f, z) &&
           fputs(",\n", f) != EOF;
}

static bool emit_numbers(FILE *f, const usp_program *p, const param_pool *pool) {
    for (size_t i = 0; i < pool->count; ++i) {
        const usp_param *param = pool->entries[i];
        if (!(param->minimum <= param->value && param->value <= param->maximum) ||
            !triple(f, param->value, param->minimum, param->maximum)) {
            return false;
        }
    }
    bool empty = !p->param_count;
    for (size_t i = 0; i < p->binding_count; ++i) {
        const usp_expr *e = &p->bindings[i].expr;
        for (size_t j = 0; j < e->count; ++j) {
            const usp_expr_instruction *ins = &e->code[j];
            if (ins->op != USP_EXPR_LITERAL) {
                continue;
            }
            empty = false;
            if (ins->type == USP_EXPR_RGB) {
                if (!triple(f, ins->rgb.r, ins->rgb.g, ins->rgb.b)) {
                    return false;
                }
            } else if (fputs("        ", f) == EOF || !usp_expr_internal_emit_number(f, ins->scalar) ||
                       fputs(",\n", f) == EOF) {
                return false;
            }
        }
    }
    return !empty || fputs("        0,\n", f) != EOF;
}

bool usp_bake_c(FILE *target, const usp_program *program, const char *symbol) {
    if (!target || !program || !valid_symbol(symbol) || program->manifest.schema != USP_PACKAGE_SCHEMA ||
        !program->manifest.version || program->manifest.required_count > USP_PACKAGE_CAP_MAX ||
        program->manifest.preferred_count > USP_PACKAGE_CAP_MAX || program->signal_count > USP_SIGNALS ||
        !program->site_count || program->site_count > USP_SITES || program->param_count > USP_PARAMS ||
        program->binding_count > USP_BINDINGS) {
        return false;
    }
    param_pool pool = {0};
    return fprintf(target,
                   "#define USP_BAKE_INTERNAL\n#include <ushpar/bake.h>\n#undef USP_BAKE_INTERNAL\n"
                   "_Static_assert(USP_NAME >= %u && USP_PACKAGE_TITLE_MAX >= %u && USP_PACKAGE_ID_MAX >= %u &&\n"
                   "    USP_PACKAGE_SCHEMA == %u && USP_PACKAGE_CAP_MAX >= %u && USP_EXPR_MAX_OPS >= %u &&\n"
                   "    USP_SITES >= %u && USP_SIGNALS >= %u && USP_PARAMS >= %u && USP_BINDINGS >= %u,\n"
                   "    \"incompatible baked program capacities or schema\");\n"
                   "#ifdef __FAST_MATH__\n#error Baked expressions require signed zero\n#endif\n\n"
                   "void %s(usp_program *out);\nvoid %s(usp_program *out) {\n"
                   "    static const unsigned char text[] = {\n",
                   (unsigned)USP_NAME, (unsigned)USP_PACKAGE_TITLE_MAX, (unsigned)USP_PACKAGE_ID_MAX,
                   (unsigned)USP_PACKAGE_SCHEMA, (unsigned)USP_PACKAGE_CAP_MAX, (unsigned)USP_EXPR_MAX_OPS,
                   (unsigned)USP_SITES, (unsigned)USP_SIGNALS, (unsigned)USP_PARAMS, (unsigned)USP_BINDINGS, symbol,
                   symbol) > 0 &&
           emit_strings(target, program) && fputs("    };\n    static const uint16_t fields[] = {\n", target) != EOF &&
           emit_fields(target, program, &pool) &&
           fputs("    };\n    static const double numbers[] = {\n", target) != EOF &&
           emit_numbers(target, program, &pool) &&
           fprintf(target, "    };\n    usp_bake_thaw_v1(%" PRIu32 "u, text, fields, numbers, out);\n}\n",
                   program->manifest.version) > 0 &&
           !ferror(target);
}
