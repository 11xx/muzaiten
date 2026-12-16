#ifndef USP_PROGRAM_H
#define USP_PROGRAM_H
#include <ushpar/expr.h>
#include <ushpar/package.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { USP_SITES = 48, USP_PARAMS = 256, USP_BINDINGS = 80, USP_SIGNALS = 64, USP_NAME = 41 };
typedef struct usp_signal {
    char name[USP_NAME];
    usp_expr_type type;
} usp_signal;
typedef struct usp_site {
    char name[USP_NAME], kind[USP_NAME];
} usp_site;
typedef struct usp_param {
    char name[USP_NAME];
    uint16_t site;
    double value, minimum, maximum;
} usp_param;
typedef struct usp_binding {
    char name[USP_NAME];
    uint16_t site;
    usp_expr expr;
} usp_binding;
typedef struct usp_program {
    usp_manifest manifest;
    uint16_t signal_count, site_count, param_count, binding_count;
    usp_signal signal_specs[USP_SIGNALS];
    usp_site sites[USP_SITES];
    usp_param params[USP_PARAMS];
    usp_binding bindings[USP_BINDINGS];
} usp_program;
typedef struct usp_span {
    uint32_t offset, length, line, column;
} usp_span;
typedef struct usp_map {
    usp_span id, title;
    usp_span sites[USP_SITES], params[USP_PARAMS], bindings[USP_BINDINGS];
    uint64_t hash;
} usp_map;
typedef struct usp_error {
    usp_span where;
    char message[192];
} usp_error;
typedef struct usp_values {
    usp_expr_value inputs[USP_SIGNALS + USP_PARAMS], outputs[USP_BINDINGS];
} usp_values;
int usp_find_site(const usp_program *program, const char *name);
int usp_find_param(const usp_program *program, int site, const char *name);
int usp_find_binding(const usp_program *program, int site, const char *name);
bool usp_evaluate(const usp_program *program, const double *parameters, const usp_expr_value *signal_values, usp_values *out,
                  usp_error *error);
uint64_t usp_hash(const void *data, size_t length);
#ifdef __cplusplus
}
#endif
#endif
