#define USP_EXPR_INTERNAL
#include <ushpar/expr.h>

#include <math.h>

#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error Expression evaluation requires finite-value checks
#endif

static bool normalized(double x) {
    return x >= 0 && x <= 1;
}

static bool valid(usp_expr_value value) {
    switch (value.type) {
    case USP_EXPR_SCALAR:
        return isfinite(value.scalar);
    case USP_EXPR_BOOL:
        return true;
    case USP_EXPR_RGB:
        return normalized(value.rgb.r) && normalized(value.rgb.g) && normalized(value.rgb.b);
    }
    return false;
}

static double unit(double x) {
    return x < 0 ? 0 : x > 1 ? 1 : x;
}

static double smooth(double x) {
    return x * x * (3 - 2 * x);
}

static double mix(double a, double b, double t) {
    t = unit(t);
    if (t == 0) {
        return a;
    }
    if (t == 1) {
        return b;
    }
    if ((a < 0) != (b < 0)) {
        return a * (1 - t) + b * t;
    }
    return a + (b - a) * t;
}

static double lattice(uint32_t i) {
    uint32_t x = i + UINT32_C(0x9e3779b9);
    x = (x ^ (x >> 16)) * UINT32_C(0x85ebca6b);
    x = (x ^ (x >> 13)) * UINT32_C(0xc2b2ae35);
    return (double)(x ^ (x >> 16)) / UINT32_MAX;
}

static double noise(double x) {
    double cell = floor(x);
    double wrapped = fmod(cell, 0x1p32);
    uint32_t i = (uint32_t)(wrapped < 0 ? wrapped + 0x1p32 : wrapped);
    return mix(lattice(i), lattice(i + UINT32_C(1)), smooth(x - cell));
}

static bool equal(usp_expr_value a, usp_expr_value b) {
    switch (a.type) {
    case USP_EXPR_SCALAR:
        return a.scalar == b.scalar;
    case USP_EXPR_BOOL:
        return a.boolean == b.boolean;
    case USP_EXPR_RGB:
        return a.rgb.r == b.rgb.r && a.rgb.g == b.rgb.g && a.rgb.b == b.rgb.b;
    }
    return false;
}

static bool signature(usp_expr_opcode op, const usp_expr_value *args, size_t n, usp_expr_type *type) {
    if (n == 0 || n > 3) {
        return false;
    }
    usp_expr_type a = args[0].type;
    usp_expr_type b = n > 1 ? args[1].type : USP_EXPR_SCALAR;
    usp_expr_type c = n > 2 ? args[2].type : USP_EXPR_SCALAR;
    bool scalars = a == USP_EXPR_SCALAR && b == USP_EXPR_SCALAR && c == USP_EXPR_SCALAR;
    *type = USP_EXPR_SCALAR;
    switch (op) {
    case USP_EXPR_LITERAL:
    case USP_EXPR_LOAD:
    case USP_EXPR_IF_FALSE:
    case USP_EXPR_JUMP:
    case USP_EXPR_AND:
    case USP_EXPR_OR:
        return false;
    case USP_EXPR_NEGATE:
    case USP_EXPR_ABS:
    case USP_EXPR_SIN:
    case USP_EXPR_COS:
    case USP_EXPR_EXP:
    case USP_EXPR_LOG:
    case USP_EXPR_SQRT:
    case USP_EXPR_FLOOR:
    case USP_EXPR_CEIL:
    case USP_EXPR_ROUND:
    case USP_EXPR_FRACT:
    case USP_EXPR_NOISE:
        return n == 1 && scalars;
    case USP_EXPR_NOT:
        *type = USP_EXPR_BOOL;
        return n == 1 && a == USP_EXPR_BOOL;
    case USP_EXPR_ADD:
    case USP_EXPR_SUB:
        *type = a;
        return n == 2 && a == b && a != USP_EXPR_BOOL;
    case USP_EXPR_MUL:
        *type = a == USP_EXPR_RGB ? a : b;
        return n == 2 && a != USP_EXPR_BOOL && b != USP_EXPR_BOOL;
    case USP_EXPR_DIV:
        *type = a;
        return n == 2 && a != USP_EXPR_BOOL && b == USP_EXPR_SCALAR;
    case USP_EXPR_MOD:
    case USP_EXPR_MIN:
    case USP_EXPR_MAX:
    case USP_EXPR_POW:
    case USP_EXPR_ATAN2:
    case USP_EXPR_CURVE:
    case USP_EXPR_PULSE:
        return n == 2 && scalars;
    case USP_EXPR_EQ:
    case USP_EXPR_NE:
        *type = USP_EXPR_BOOL;
        return n == 2 && a == b;
    case USP_EXPR_LT:
    case USP_EXPR_LE:
    case USP_EXPR_GT:
    case USP_EXPR_GE:
        *type = USP_EXPR_BOOL;
        return n == 2 && scalars;
    case USP_EXPR_MIX:
        *type = a;
        return n == 3 && a == b && a != USP_EXPR_BOOL && c == USP_EXPR_SCALAR;
    case USP_EXPR_MAKE_RGB:
        *type = USP_EXPR_RGB;
        return n == 3 && scalars;
    case USP_EXPR_CLAMP:
    case USP_EXPR_SMOOTHSTEP:
    case USP_EXPR_SPRING:
        return n == 3 && scalars;
    }
    return false;
}

static double scalar_math(unsigned op, double x, double y, double z) {
    switch (op) {
    case USP_EXPR_NEGATE:
        return -x;
    case USP_EXPR_ADD:
        return x + y;
    case USP_EXPR_SUB:
        return x - y;
    case USP_EXPR_MUL:
        return x * y;
    case USP_EXPR_DIV:
        return y != 0 ? x / y : NAN;
    case USP_EXPR_MOD:
        return y != 0 ? fmod(x, y) : NAN;
    case USP_EXPR_ABS:
        return fabs(x);
    case USP_EXPR_SIN:
        return sin(x);
    case USP_EXPR_COS:
        return cos(x);
    case USP_EXPR_EXP:
        return exp(x);
    case USP_EXPR_LOG:
        return x > 0 ? log(x) : NAN;
    case USP_EXPR_SQRT:
        return x >= 0 ? sqrt(x) : NAN;
    case USP_EXPR_FLOOR:
        return floor(x);
    case USP_EXPR_CEIL:
        return ceil(x);
    case USP_EXPR_ROUND:
        return round(x);
    case USP_EXPR_FRACT:
        return x - floor(x);
    case USP_EXPR_NOISE:
        return noise(x);
    case USP_EXPR_MIN:
        return fmin(x, y);
    case USP_EXPR_MAX:
        return fmax(x, y);
    case USP_EXPR_POW:
        return pow(x, y);
    case USP_EXPR_ATAN2:
        return atan2(x, y);
    case USP_EXPR_CLAMP:
        return y <= z ? fmin(fmax(x, y), z) : NAN;
    case USP_EXPR_MIX:
        return mix(x, y, z);
    case USP_EXPR_SMOOTHSTEP:
        if (x >= y) {
            return NAN;
        }
        if (z <= x || z >= y) {
            return z <= x ? 0 : 1;
        }
        if (!isfinite(y - x)) {
            return smooth((0.5 * z - 0.5 * x) / (0.5 * y - 0.5 * x));
        }
        return smooth((z - x) / (y - x));
    case USP_EXPR_SPRING:
        if (y < 0 || z < 0) {
            return NAN;
        }
        if (x <= 0) {
            return 0;
        }
        if (!isfinite(x * y) || !isfinite(x * z)) {
            return NAN;
        }
        return 1 - exp(-y * x) * cos(z * x);
    case USP_EXPR_CURVE:
        return y > 0 ? pow(unit(x), y) : NAN;
    case USP_EXPR_PULSE:
        if (y <= 0) {
            return NAN;
        }
        return fabs(x) >= y ? 0 : 1 - smooth(fabs(x) / y);
    }
    return NAN;
}

static bool comparison(unsigned op, const usp_expr_value *args) {
    switch (op) {
    case USP_EXPR_NOT:
        return !args[0].boolean;
    case USP_EXPR_EQ:
        return equal(args[0], args[1]);
    case USP_EXPR_NE:
        return !equal(args[0], args[1]);
    case USP_EXPR_LT:
        return args[0].scalar < args[1].scalar;
    case USP_EXPR_LE:
        return args[0].scalar <= args[1].scalar;
    case USP_EXPR_GT:
        return args[0].scalar > args[1].scalar;
    case USP_EXPR_GE:
        return args[0].scalar >= args[1].scalar;
    }
    return false;
}

static usp_expr_rgb broadcast(usp_expr_value value) {
    if (value.type == USP_EXPR_RGB) {
        return value.rgb;
    }
    return (usp_expr_rgb){.r = value.scalar, .g = value.scalar, .b = value.scalar};
}

static double channel(usp_expr_opcode op, double x, double y, double z) {
    double value = scalar_math(op, x, y, z);
    return isfinite(value) ? unit(value) : NAN;
}

const char *usp_expr_internal_apply(usp_expr_opcode op, const usp_expr_value *args, size_t arity, bool execute,
                                    usp_expr_value *result) {
    if (!signature(op, args, arity, &result->type)) {
        return "invalid operand types or argument count";
    }
    if (!execute) {
        return NULL;
    }

    double z = arity > 2 ? args[2].scalar : 0;
    switch (result->type) {
    case USP_EXPR_SCALAR:
        result->scalar = scalar_math(op, args[0].scalar, arity > 1 ? args[1].scalar : 0, z);
        break;
    case USP_EXPR_BOOL:
        result->boolean = comparison(op, args);
        break;
    case USP_EXPR_RGB:
        if (op == USP_EXPR_MAKE_RGB) {
            result->rgb = (usp_expr_rgb){.r = unit(args[0].scalar), .g = unit(args[1].scalar), .b = unit(z)};
        } else {
            usp_expr_rgb a = broadcast(args[0]);
            usp_expr_rgb b = broadcast(args[1]);
            result->rgb = (usp_expr_rgb){
                .r = channel(op, a.r, b.r, z),
                .g = channel(op, a.g, b.g, z),
                .b = channel(op, a.b, b.b, z),
            };
        }
        break;
    }
    return valid(*result) ? NULL : "math domain error or non-finite result";
}

static const char *read_operand(const usp_expr_instruction *ins, const usp_expr_value *values, size_t count,
                                usp_expr_value *result) {
    if (ins->type > USP_EXPR_RGB) {
        return "invalid operand type";
    }
    if (ins->op == USP_EXPR_LOAD) {
        if (ins->index >= count || values[ins->index].type != ins->type) {
            return "missing input or wrong input type";
        }
        *result = values[ins->index];
    } else {
        result->type = (usp_expr_type)ins->type;
        switch (result->type) {
        case USP_EXPR_SCALAR:
            result->scalar = ins->scalar;
            break;
        case USP_EXPR_BOOL:
            if (ins->scalar != 0 && ins->scalar != 1) {
                return "invalid boolean literal";
            }
            result->boolean = ins->scalar != 0;
            break;
        case USP_EXPR_RGB:
            result->rgb = ins->rgb;
            break;
        }
    }
    return valid(*result) ? NULL : "input must be finite with normalized RGB channels";
}

static bool reject(usp_expr_error *error, const usp_expr_instruction *ins, const char *message) {
    if (error != NULL) {
        *error = (usp_expr_error){
            .offset = ins != NULL ? ins->offset : 0,
            .length = ins != NULL ? ins->length : 0,
            .message = message,
        };
    }
    return false;
}

bool usp_expr_eval(const usp_expr *program, const usp_expr_value *values, size_t count, usp_expr_value *out,
                   usp_expr_error *error) {
    if (!program || !out || (!values && count) || !program->count || program->count > USP_EXPR_MAX_OPS ||
        program->dep_count > USP_EXPR_MAX_OPS) {
        return reject(error, NULL, "invalid program or arguments");
    }

    usp_expr_value stack[USP_EXPR_MAX_STACK];
    size_t depth = 0;
    size_t pc = 0;
    while (pc < program->count) {
        const usp_expr_instruction *ins = &program->code[pc++];
        if (ins->op == USP_EXPR_LITERAL || ins->op == USP_EXPR_LOAD) {
            if (depth == USP_EXPR_MAX_STACK) {
                return reject(error, ins, "stack overflow");
            }
            const char *problem = read_operand(ins, values, count, &stack[depth++]);
            if (problem) {
                return reject(error, ins, problem);
            }
        } else if (ins->op <= USP_EXPR_OR) {
            if (ins->index < pc || ins->index > program->count) {
                return reject(error, ins, "invalid forward branch");
            }
            if (ins->op == USP_EXPR_JUMP) {
                pc = ins->index;
                continue;
            }
            if (!depth || stack[depth - 1].type != USP_EXPR_BOOL) {
                return reject(error, ins, "branch requires a boolean");
            }
            bool take = stack[depth - 1].boolean == (ins->op == USP_EXPR_OR);
            if (take) {
                pc = ins->index;
            }
            if (!take || ins->op == USP_EXPR_IF_FALSE) {
                --depth;
            }
        } else {
            size_t arity = ins->index;
            if (!arity || depth < arity || ins->op > USP_EXPR_MAKE_RGB) {
                return reject(error, ins, "invalid operation or stack underflow");
            }
            depth -= arity;
            usp_expr_value result = {0};
            const char *problem =
                usp_expr_internal_apply((usp_expr_opcode)ins->op, stack + depth, arity, true, &result);
            if (problem || result.type != ins->type) {
                return reject(error, ins, problem ? problem : "incorrect result type");
            }
            stack[depth++] = result;
        }
    }
    if (depth != 1 || stack[0].type != program->type) {
        return reject(error, NULL, "invalid final stack");
    }
    *out = stack[0];
    return true;
}
