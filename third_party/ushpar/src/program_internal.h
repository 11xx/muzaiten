#ifndef USP_PROGRAM_INTERNAL_H
#define USP_PROGRAM_INTERNAL_H

#include <ushpar/program.h>

/* The evaluator owns the staging buffer until all requested bindings succeed. */
bool usp_internal_inputs(const usp_program *p, const double *params, const usp_expr_value *signals, usp_values *out,
                         usp_error *error);
bool usp_internal_binding(const usp_program *p, size_t i, usp_values *out, usp_error *error);

#endif
