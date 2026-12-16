#ifndef USP_EVALUATION_H
#define USP_EVALUATION_H

#include <ushpar/program.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Zero-initialize one state per stream. Treat its fields as read-only.
   The program is borrowed and immutable until reset or replacement. Rebuild
   before reuse after an edit in place. All other arrays are borrowed for
   one call, with elements in declaration order. Failure leaves the state
   unchanged. Errors are optional. */

enum { USP_PARAM_WORDS = (USP_PARAMS + 63) / 64 };

typedef struct usp_binding_dependencies {
    uint64_t groups;
    uint64_t signal_mask;
    uint64_t params[USP_PARAM_WORDS];
} usp_binding_dependencies;

typedef struct usp_evaluation {
    const usp_program *program;
    usp_binding_dependencies bindings[USP_BINDINGS];
    usp_values values;
    uint16_t evaluated, reused;
    bool ready;
} usp_evaluation;

/* Builds the binding masks and clears prior results. Group masks are optional
   annotations. Pass NULL for untagged signals and zero for untagged parameters. */
bool usp_evaluation_init(usp_evaluation *state, const usp_program *program, const uint64_t *signal_groups,
                         uint64_t parameter_groups, usp_error *error);

/* A new program pointer builds an untagged plan. NULL parameters select defaults.
   On success, values and counts describe this evaluation and ready is true. */
bool usp_evaluation_update(usp_evaluation *state, const usp_program *program, const double *parameters,
                           const usp_expr_value *signal_values, usp_error *error);

#ifdef __cplusplus
}
#endif
#endif
