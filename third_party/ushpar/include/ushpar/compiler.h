#ifndef USP_COMPILER_H
#define USP_COMPILER_H
#include <ushpar/program.h>
#ifdef __cplusplus
extern "C" {
#endif
bool usp_compile(const char *source, size_t length, const usp_signal *signal_specs, size_t signal_count, usp_program *out,
                 usp_map *map, usp_error *error);
bool usp_emit_c(FILE *target, const usp_program *program, const char *symbol);
#ifdef __cplusplus
}
#endif
#endif
