#define USP_EXPR_INTERNAL
#include <ushpar/compiler.h>

#include <inttypes.h>
#include <string.h>

static bool letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool symbol_name(const char *symbol) {
    static const char *const keywords[] = {
        "auto", "bool",     "break",    "case",     "char",  "const",    "continue", "default", "do",     "double",
        "else", "enum",     "extern",   "false",    "float", "for",      "goto",     "if",      "inline", "int",
        "long", "register", "restrict", "return",   "short", "signed",   "sizeof",   "static",  "struct", "switch",
        "true", "typedef",  "union",    "unsigned", "void",  "volatile", "while",
    };
    if (!symbol || !letter(*symbol)) {
        return false;
    }
    for (size_t i = 1; symbol[i]; ++i) {
        char c = symbol[i];
        if (i >= 63 || (!letter(c) && c != '_' && !(c >= '0' && c <= '9'))) {
            return false;
        }
    }
    for (size_t i = 0; i < sizeof keywords / sizeof *keywords; ++i) {
        if (!strcmp(symbol, keywords[i])) {
            return false;
        }
    }
    return true;
}

/* Three octal digits consume exactly one byte before any adjacent digits.
   Escaping '?' also prevents trigraph substitution in C11. */
static bool quoted(FILE *target, const char *text, size_t capacity) {
    if (fputc('"', target) == EOF) {
        return false;
    }
    for (size_t i = 0; i < capacity; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (!c) {
            return i && fputc('"', target) != EOF;
        }
        if (c < ' ' || c > '~' || c == '"' || c == '\\' || c == '?') {
            if (fprintf(target, "\\%03o", (unsigned)c) < 0) {
                return false;
            }
        } else if (fputc(c, target) == EOF) {
            return false;
        }
    }
    return false;
}

static bool emit_manifest(FILE *target, const usp_manifest *m) {
    if (m->schema != USP_PACKAGE_SCHEMA || !m->version || m->required_count > USP_PACKAGE_CAP_MAX ||
        m->preferred_count > USP_PACKAGE_CAP_MAX) {
        return false;
    }
    if (fprintf(target, "    .manifest = {\n        .schema = %" PRIu32 "u, .version = %" PRIu32 "u,\n        .id = ",
                m->schema, m->version) < 0 ||
        !quoted(target, m->id, sizeof m->id) || fputs(", .surface = ", target) == EOF ||
        !quoted(target, m->surface, sizeof m->surface) || fputs(",\n        .title = ", target) == EOF ||
        !quoted(target, m->title, sizeof m->title) ||
        fprintf(target, ",\n        .required_count = %zu, .preferred_count = %zu,\n", m->required_count,
                m->preferred_count) < 0) {
        return false;
    }
    for (size_t i = 0; i < m->required_count; ++i) {
        if (fprintf(target, "        .required[%zu] = ", i) < 0 ||
            !quoted(target, m->required[i], sizeof m->required[i]) || fputs(",\n", target) == EOF) {
            return false;
        }
    }
    for (size_t i = 0; i < m->preferred_count; ++i) {
        if (fprintf(target, "        .preferred[%zu] = ", i) < 0 ||
            !quoted(target, m->preferred[i], sizeof m->preferred[i]) || fputs(",\n", target) == EOF) {
            return false;
        }
    }
    return fputs("    },\n", target) != EOF;
}

static bool emit_schema(FILE *target, const usp_program *program) {
    if (fprintf(target, "    .signal_count = %u, .site_count = %u, .param_count = %u, .binding_count = %u,\n",
                (unsigned)program->signal_count, (unsigned)program->site_count, (unsigned)program->param_count,
                (unsigned)program->binding_count) < 0) {
        return false;
    }
    for (size_t i = 0; i < program->signal_count; ++i) {
        const usp_signal *signal = &program->signal_specs[i];
        if ((unsigned)signal->type > USP_EXPR_RGB || fprintf(target, "    .signal_specs[%zu] = {.name = ", i) < 0 ||
            !quoted(target, signal->name, sizeof signal->name) ||
            fprintf(target, ", .type = %u},\n", (unsigned)signal->type) < 0) {
            return false;
        }
    }
    for (size_t i = 0; i < program->site_count; ++i) {
        const usp_site *site = &program->sites[i];
        if (fprintf(target, "    .sites[%zu] = {.name = ", i) < 0 || !quoted(target, site->name, sizeof site->name) ||
            fputs(", .kind = ", target) == EOF || !quoted(target, site->kind, sizeof site->kind) ||
            fputs("},\n", target) == EOF) {
            return false;
        }
    }
    return true;
}

static bool emit_properties(FILE *target, const usp_program *program) {
    for (size_t i = 0; i < program->param_count; ++i) {
        const usp_param *param = &program->params[i];
        if (param->site >= program->site_count || fprintf(target, "    .params[%zu] = {.name = ", i) < 0 ||
            !quoted(target, param->name, sizeof param->name) ||
            fprintf(target, ", .site = %u, .value = ", (unsigned)param->site) < 0 ||
            !usp_expr_internal_emit_number(target, param->value) || fputs(", .minimum = ", target) == EOF ||
            !usp_expr_internal_emit_number(target, param->minimum) || fputs(", .maximum = ", target) == EOF ||
            !usp_expr_internal_emit_number(target, param->maximum) || fputs("},\n", target) == EOF) {
            return false;
        }
    }
    for (size_t i = 0; i < program->binding_count; ++i) {
        const usp_binding *binding = &program->bindings[i];
        if (binding->site >= program->site_count || fprintf(target, "    .bindings[%zu] = {.name = ", i) < 0 ||
            !quoted(target, binding->name, sizeof binding->name) ||
            fprintf(target, ", .site = %u, .expr = ", (unsigned)binding->site) < 0 ||
            !usp_expr_emit_c(target, &binding->expr) || fputs("},\n", target) == EOF) {
            return false;
        }
    }
    return true;
}

bool usp_emit_c(FILE *target, const usp_program *program, const char *symbol) {
    if (!target || !program || !symbol_name(symbol) || program->signal_count > USP_SIGNALS || !program->site_count ||
        program->site_count > USP_SITES || program->param_count > USP_PARAMS || program->binding_count > USP_BINDINGS) {
        return false;
    }
    return fprintf(target, "#include <ushpar/program.h>\n\nextern const usp_program %s;\nconst usp_program %s = {\n",
                   symbol, symbol) > 0 &&
           emit_manifest(target, &program->manifest) && emit_schema(target, program) &&
           emit_properties(target, program) && fputs("};\n", target) != EOF && !ferror(target);
}
