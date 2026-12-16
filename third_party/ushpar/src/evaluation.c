#include <ushpar/evaluation.h>

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "program_internal.h"

#ifdef __FAST_MATH__
#error Incremental evaluation requires signed zero
#endif

static_assert(USP_SIGNALS <= 64, "The signal mask must cover all inputs");

static bool dependencies(const usp_program *p, size_t index, const uint64_t *signal_groups, uint64_t parameter_groups,
                         usp_binding_dependencies *mask, usp_error *error) {
    const usp_expr *expr = &p->bindings[index].expr;
    if (!expr->count || expr->count > USP_EXPR_MAX_OPS || expr->dep_count > USP_EXPR_MAX_OPS) {
        return false;
    }

    /* Include loads behind branches even if the current values skip them. */
    for (size_t i = 0; i < expr->count; ++i) {
        const usp_expr_instruction *ins = &expr->code[i];
        if (ins->op != USP_EXPR_LOAD) {
            continue;
        }
        if (ins->index < p->signal_count) {
            mask->signal_mask |= UINT64_C(1) << ins->index;
            if (signal_groups) {
                mask->groups |= signal_groups[ins->index];
            }
        } else {
            size_t param = ins->index - p->signal_count;
            if (param >= p->param_count) {
                if (error) {
                    error->where = (usp_span){.offset = ins->offset, .length = ins->length};
                }
                return false;
            }
            mask->params[param / 64] |= UINT64_C(1) << (param % 64);
            mask->groups |= parameter_groups;
        }
    }
    return true;
}

static bool invalid(usp_error *error) {
    if (error) {
        *error = (usp_error){.message = "Invalid evaluation plan"};
    }
    return false;
}

bool usp_evaluation_init(usp_evaluation *state, const usp_program *p, const uint64_t *signal_groups,
                         uint64_t parameter_groups, usp_error *error) {
    if (error) {
        *error = (usp_error){0};
    }
    if (!state || !p || p->site_count > USP_SITES || p->signal_count > USP_SIGNALS || p->param_count > USP_PARAMS ||
        p->binding_count > USP_BINDINGS) {
        return invalid(error);
    }
    usp_binding_dependencies bindings[USP_BINDINGS] = {0};
    for (size_t i = 0; i < p->binding_count; ++i) {
        if (!dependencies(p, i, signal_groups, parameter_groups, &bindings[i], error)) {
            if (error) {
                const usp_binding *binding = &p->bindings[i];
                const char *site = binding->site < p->site_count ? p->sites[binding->site].name : "?";
                snprintf(error->message, sizeof error->message, "Invalid dependencies for %.40s.%.40s", site,
                         binding->name);
            }
            return false;
        }
    }
    *state = (usp_evaluation){.program = p};
    memcpy(state->bindings, bindings, sizeof bindings);
    return true;
}

static bool different(double a, double b) {
    return a != b || signbit(a) != signbit(b);
}

static bool changed(const usp_expr_value *a, const usp_expr_value *b) {
    switch (a->type) {
    case USP_EXPR_SCALAR:
        return different(a->scalar, b->scalar);
    case USP_EXPR_BOOL:
        return a->boolean != b->boolean;
    case USP_EXPR_RGB:
        return different(a->rgb.r, b->rgb.r) || different(a->rgb.g, b->rgb.g) || different(a->rgb.b, b->rgb.b);
    }
    return true;
}

static bool affected(const usp_binding_dependencies *mask, const usp_binding_dependencies *delta, size_t words) {
    if (mask->signal_mask & delta->signal_mask) {
        return true;
    }
    for (size_t i = 0; i < words; ++i) {
        if (mask->params[i] & delta->params[i]) {
            return true;
        }
    }
    return false;
}

static bool refresh(usp_evaluation *state, const double *parameters, const usp_expr_value *signals, usp_error *error) {
    const usp_program *p = state->program;
    usp_values next;
    if (!usp_internal_inputs(p, parameters, signals, &next, error)) {
        return false;
    }
    const usp_expr_value *old = state->values.inputs;
    usp_binding_dependencies delta = {0};
    for (size_t i = 0; i < p->signal_count; ++i) {
        if (changed(&next.inputs[i], &old[i])) {
            delta.signal_mask |= UINT64_C(1) << i;
        }
    }
    size_t words = 0;
    for (size_t i = 0; i < p->param_count; ++i) {
        size_t k = p->signal_count + i;
        if (different(next.inputs[k].scalar, old[k].scalar)) {
            delta.params[i / 64] |= UINT64_C(1) << (i % 64);
            words = i / 64 + 1;
        }
    }

    uint16_t evaluated = 0;
    if (delta.signal_mask || words) {
        for (size_t i = 0; i < p->binding_count; ++i) {
            if (!affected(&state->bindings[i], &delta, words)) {
                next.outputs[i] = state->values.outputs[i];
            } else if (usp_internal_binding(p, i, &next, error)) {
                ++evaluated;
            } else {
                return false;
            }
        }
        size_t n = p->signal_count + p->param_count;
        memcpy(state->values.inputs, next.inputs, n * sizeof *next.inputs);
        memcpy(state->values.outputs, next.outputs, p->binding_count * sizeof *next.outputs);
    }
    state->evaluated = evaluated;
    state->reused = p->binding_count - evaluated;
    return true;
}

bool usp_evaluation_update(usp_evaluation *state, const usp_program *p, const double *parameters,
                           const usp_expr_value *signals, usp_error *error) {
    if (!state || !p) {
        return invalid(error);
    }
    if (state->program == p && state->ready) {
        return refresh(state, parameters, signals, error);
    }

    usp_evaluation replacement;
    usp_evaluation *plan = state;
    if (state->program != p) {
        plan = &replacement;
        if (!usp_evaluation_init(plan, p, NULL, 0, error)) {
            return false;
        }
    }
    if (!usp_evaluate(p, parameters, signals, &plan->values, error)) {
        return false;
    }
    plan->evaluated = p->binding_count;
    plan->ready = true;
    if (plan != state) {
        *state = replacement;
    }
    return true;
}
