#define USP_BAKE_INTERNAL
#include <ushpar/bake.h>

#include <string.h>

typedef struct tables {
    const unsigned char *text;
    const uint16_t *fields;
    const double *numbers;
} tables;

static void read_text(tables *t, char *out) {
    size_t n = *t->text++;
    unsigned char *bytes = (unsigned char *)out;
    for (size_t i = 0; i < n; ++i) {
        bytes[i] = t->text[i];
    }
    t->text += n;
}

static void read_expression(tables *t, usp_expr *expr) {
    expr->type = (usp_expr_type)*t->fields++;
    expr->dep_count = *t->fields++;
    expr->count = *t->fields++;
    for (size_t i = 0; i < expr->dep_count; ++i) {
        expr->deps[i] = *t->fields++;
    }
    for (size_t i = 0; i < expr->count; ++i) {
        usp_expr_instruction *ins = &expr->code[i];
        ins->offset = *t->fields++;
        ins->length = *t->fields++;
        ins->index = *t->fields++;
        uint16_t tag = *t->fields++;
        ins->op = (uint8_t)(tag & UINT8_MAX);
        ins->type = (uint8_t)(tag >> 8);
        if (ins->op == USP_EXPR_LITERAL) {
            if (ins->type == USP_EXPR_RGB) {
                ins->rgb.r = *t->numbers++;
                ins->rgb.g = *t->numbers++;
                ins->rgb.b = *t->numbers++;
            } else {
                ins->scalar = *t->numbers++;
            }
        }
    }
}

void usp_bake_thaw_v1(uint32_t version, const unsigned char *text, const uint16_t *fields, const double *numbers,
                      usp_program *out) {
    tables t = {
        .text = text,
        .fields = fields,
        .numbers = numbers,
    };
    memset(out, 0, sizeof *out);
    usp_manifest *m = &out->manifest;
    m->schema = USP_PACKAGE_SCHEMA;
    m->version = version;
    read_text(&t, m->id);
    read_text(&t, m->title);
    read_text(&t, m->surface);
    m->required_count = *t.fields++;
    m->preferred_count = *t.fields++;
    for (size_t i = 0; i < m->required_count; ++i) {
        read_text(&t, m->required[i]);
    }
    for (size_t i = 0; i < m->preferred_count; ++i) {
        read_text(&t, m->preferred[i]);
    }

    out->signal_count = *t.fields++;
    out->site_count = *t.fields++;
    out->param_count = *t.fields++;
    out->binding_count = *t.fields++;
    for (size_t i = 0; i < out->signal_count; ++i) {
        read_text(&t, out->signal_specs[i].name);
        out->signal_specs[i].type = (usp_expr_type)*t.fields++;
    }
    for (size_t i = 0; i < out->site_count; ++i) {
        read_text(&t, out->sites[i].name);
        read_text(&t, out->sites[i].kind);
    }
    for (size_t i = 0; i < out->param_count; ++i) {
        usp_param *param = &out->params[i];
        read_text(&t, param->name);
        param->site = *t.fields++;
        const double *triple = t.numbers + 3u * *t.fields++;
        param->value = triple[0];
        param->minimum = triple[1];
        param->maximum = triple[2];
    }
    t.numbers += 3u * *t.fields++;
    for (size_t i = 0; i < out->binding_count; ++i) {
        usp_binding *binding = &out->bindings[i];
        read_text(&t, binding->name);
        binding->site = *t.fields++;
        read_expression(&t, &binding->expr);
    }
}
