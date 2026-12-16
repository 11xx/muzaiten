#include "program_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

uint64_t usp_hash(const void *data, size_t length) {
    const unsigned char *p = data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < length; ++i) {
        h = (h ^ p[i]) * UINT64_C(1099511628211);
    }
    return h;
}
int usp_find_site(const usp_program *p, const char *name) {
    if (!p || !name || p->site_count > USP_SITES) {
        return -1;
    }
    for (int i = 0; i < p->site_count; i++) {
        if (!strncmp(p->sites[i].name, name, USP_NAME)) {
            return i;
        }
    }
    return -1;
}
int usp_find_param(const usp_program *p, int site, const char *name) {
    if (!p || !name || site < 0 || site >= p->site_count || p->param_count > USP_PARAMS) {
        return -1;
    }
    for (int i = 0; i < p->param_count; i++) {
        if (p->params[i].site == site && !strncmp(p->params[i].name, name, USP_NAME)) {
            return i;
        }
    }
    return -1;
}
int usp_find_binding(const usp_program *p, int site, const char *name) {
    if (!p || !name || site < 0 || site >= p->site_count || p->binding_count > USP_BINDINGS) {
        return -1;
    }
    for (int i = 0; i < p->binding_count; i++) {
        if (p->bindings[i].site == site && !strncmp(p->bindings[i].name, name, USP_NAME)) {
            return i;
        }
    }
    return -1;
}
static bool bad(usp_error *e, const char *msg, const char *name) {
    if (e) {
        e->where = (usp_span){0};
        snprintf(e->message, sizeof e->message, "%s %.40s", msg, name);
    }
    return false;
}
static bool valid_value(usp_expr_value v) {
    switch (v.type) {
    case USP_EXPR_BOOL:
        return true;
    case USP_EXPR_SCALAR:
        return isfinite(v.scalar);
    case USP_EXPR_RGB:
        return v.rgb.r >= 0 && v.rgb.r <= 1 && v.rgb.g >= 0 && v.rgb.g <= 1 && v.rgb.b >= 0 && v.rgb.b <= 1;
    }
    return false;
}
static const char *site_name(const usp_program *p, size_t site) {
    return site < p->site_count ? p->sites[site].name : "?";
}

bool usp_internal_inputs(const usp_program *p, const double *params, const usp_expr_value *signals, usp_values *out,
                         usp_error *error) {
    if (error) {
        *error = (usp_error){0};
    }
    if (!p || !out || p->site_count > USP_SITES || p->signal_count > USP_SIGNALS || p->param_count > USP_PARAMS ||
        p->binding_count > USP_BINDINGS || (!signals && p->signal_count)) {
        return bad(error, "Invalid evaluation inputs", "");
    }
    for (int i = 0; i < p->signal_count; i++) {
        if (signals[i].type != p->signal_specs[i].type || !valid_value(signals[i])) {
            return bad(error, "Invalid signal", p->signal_specs[i].name);
        }
        out->inputs[i] = signals[i];
    }
    for (int i = 0; i < p->param_count; i++) {
        const usp_param *param = &p->params[i];
        double x = params ? params[i] : param->value;
        if (!isfinite(x) || x < param->minimum || x > param->maximum) {
            if (error) {
                snprintf(error->message, sizeof error->message, "Invalid parameter %.40s.%.40s",
                         site_name(p, param->site), param->name);
            }
            return false;
        }
        out->inputs[p->signal_count + i] = (usp_expr_value){.type = USP_EXPR_SCALAR, .scalar = x};
    }
    return true;
}
bool usp_internal_binding(const usp_program *p, size_t i, usp_values *out, usp_error *error) {
    const usp_binding *b = &p->bindings[i];
    usp_expr_error why = {0};
    if (usp_expr_eval(&b->expr, out->inputs, p->signal_count + p->param_count, &out->outputs[i], &why) &&
        valid_value(out->outputs[i])) {
        return true;
    }
    if (error) {
        error->where = (usp_span){.offset = (uint32_t)why.offset, .length = (uint32_t)why.length};
        snprintf(error->message, sizeof error->message, "Cannot evaluate %.40s.%.40s: %.88s", site_name(p, b->site),
                 b->name, why.message ? why.message : "non-finite output");
    }
    return false;
}
bool usp_evaluate(const usp_program *p, const double *params, const usp_expr_value *signals, usp_values *out,
                  usp_error *error) {
    usp_values v = {0};
    if (!out) {
        return bad(error, "Missing result buffer", "");
    }
    if (!usp_internal_inputs(p, params, signals, &v, error)) {
        return false;
    }
    for (int i = 0; i < p->binding_count; i++) {
        if (!usp_internal_binding(p, (size_t)i, &v, error)) {
            return false;
        }
    }
    *out = v;
    return true;
}
