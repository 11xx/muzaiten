#ifndef USP_EXPR_H
#define USP_EXPR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Programs are self-contained values. Inputs are borrowed for the call. Immutable
   programs can be evaluated concurrently. Output values remain unchanged on
   failure. An optional error receives a static message and a source byte span.
   A null resolver accepts only built-ins. Values may be null for count zero. */

enum {
    USP_EXPR_MAX_OPS = 96,
    USP_EXPR_MAX_STACK = 32,
    USP_EXPR_MAX_SOURCE = 4096,
    USP_EXPR_MAX_DEPTH = 64,
};

typedef enum usp_expr_type {
    USP_EXPR_SCALAR,
    USP_EXPR_BOOL,
    USP_EXPR_RGB,
} usp_expr_type;

typedef struct usp_expr_rgb {
    double r, g, b;
} usp_expr_rgb;

typedef struct usp_expr_value {
    usp_expr_type type;
    union {
        double scalar;
        bool boolean;
        usp_expr_rgb rgb;
    };
} usp_expr_value;

typedef struct usp_expr_error {
    size_t offset, length;
    const char *message;
} usp_expr_error;

typedef bool (*usp_expr_resolve_fn)(void *context, const char *name, size_t length, uint16_t *index,
                                    usp_expr_type *type);

/* The instruction representation belongs to the matching compiler and runtime.
   Generate initializers with usp_expr_emit_c. */
typedef enum usp_expr_opcode {
    USP_EXPR_LITERAL,
    USP_EXPR_LOAD,
    USP_EXPR_IF_FALSE,
    USP_EXPR_JUMP,
    USP_EXPR_AND,
    USP_EXPR_OR,
    USP_EXPR_NEGATE,
    USP_EXPR_NOT,
    USP_EXPR_ADD,
    USP_EXPR_SUB,
    USP_EXPR_MUL,
    USP_EXPR_DIV,
    USP_EXPR_MOD,
    USP_EXPR_EQ,
    USP_EXPR_NE,
    USP_EXPR_LT,
    USP_EXPR_LE,
    USP_EXPR_GT,
    USP_EXPR_GE,
    USP_EXPR_ABS,
    USP_EXPR_SIN,
    USP_EXPR_COS,
    USP_EXPR_EXP,
    USP_EXPR_LOG,
    USP_EXPR_SQRT,
    USP_EXPR_FLOOR,
    USP_EXPR_CEIL,
    USP_EXPR_ROUND,
    USP_EXPR_FRACT,
    USP_EXPR_NOISE,
    USP_EXPR_MIN,
    USP_EXPR_MAX,
    USP_EXPR_POW,
    USP_EXPR_ATAN2,
    USP_EXPR_CLAMP,
    USP_EXPR_MIX,
    USP_EXPR_SMOOTHSTEP,
    USP_EXPR_SPRING,
    USP_EXPR_CURVE,
    USP_EXPR_PULSE,
    USP_EXPR_MAKE_RGB,
} usp_expr_opcode;

typedef struct usp_expr_instruction {
    uint16_t offset, length, index;
    uint8_t op, type;
    union {
        double scalar;
        usp_expr_rgb rgb;
    };
} usp_expr_instruction;

typedef struct usp_expr {
    usp_expr_type type;
    uint16_t count, dep_count;
    uint16_t deps[USP_EXPR_MAX_OPS];
    usp_expr_instruction code[USP_EXPR_MAX_OPS];
} usp_expr;

/* A resolver maps a borrowed identifier slice to a stable input index and type. */
bool usp_expr_compile(const char *source, size_t length, usp_expr_resolve_fn resolve, void *context, usp_expr *out,
                      usp_expr_error *error);

/* Writes only the C initializer. The caller owns, flushes and checks the stream. */
bool usp_expr_emit_c(FILE *stream, const usp_expr *program);

bool usp_expr_eval(const usp_expr *program, const usp_expr_value *values, size_t count, usp_expr_value *out,
                   usp_expr_error *error);

#ifdef USP_EXPR_INTERNAL
bool usp_expr_internal_number(const char *source, size_t length, double *out);
bool usp_expr_internal_emit_number(FILE *stream, double value);
const char *usp_expr_internal_apply(usp_expr_opcode op, const usp_expr_value *args, size_t arity, bool execute,
                                    usp_expr_value *result);
#endif

#ifdef __cplusplus
}
#endif

#endif
