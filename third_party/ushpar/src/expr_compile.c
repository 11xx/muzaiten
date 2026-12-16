#define USP_EXPR_INTERNAL
#include <ushpar/expr.h>

#include <assert.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error Expression compilation requires finite-value checks
#endif

typedef struct span {
    uint16_t start, length;
} span;

typedef struct node {
    usp_expr_opcode op;
    span where;
    uint16_t index;
    usp_expr_value value;
    const char *fault;
    bool constant;
    uint8_t arity;
    struct node *args[3];
} node;

typedef struct parser {
    const char *source;
    size_t length, cursor;
    usp_expr_resolve_fn resolve;
    void *context;
    node nodes[USP_EXPR_MAX_OPS];
    size_t used;
    usp_expr program;
    usp_expr_error *error;
} parser;

static bool digit(char c) {
    return c >= '0' && c <= '9';
}

static bool initial(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int hex_digit(char c) {
    if (digit(c)) {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* An integer mantissa and decimal exponent give strtod a locale-independent
   grammar without changing the process locale. */
bool usp_expr_internal_number(const char *source, size_t length, double *out) {
    if (!length || length > USP_EXPR_MAX_SOURCE || !source || !out) {
        return false;
    }
    char buffer[USP_EXPR_MAX_SOURCE + 16];
    size_t n = 0;
    size_t i = 0;
    int fraction = 0;
    bool point = false;
    bool nonzero = false;
    for (; i < length; ++i) {
        char c = source[i];
        if (!point && c == '.') {
            point = true;
        } else if (digit(c)) {
            nonzero |= c != '0';
            buffer[n++] = c;
            fraction += point;
        } else {
            break;
        }
    }
    if (!n) {
        return false;
    }
    int exponent = 0;
    if (i < length && (source[i] == 'e' || source[i] == 'E')) {
        ++i;
        bool negative = i < length && source[i] == '-';
        if (negative || (i < length && source[i] == '+')) {
            ++i;
        }
        if (i == length) {
            return false;
        }
        while (i < length && digit(source[i])) {
            if (exponent < 10000) {
                exponent = 10 * exponent + (source[i] - '0');
            }
            ++i;
        }
        if (negative) {
            exponent = -exponent;
        }
    }
    if (i != length) {
        return false;
    }
    int written = snprintf(buffer + n, sizeof buffer - n, "e%d", exponent - fraction);
    if (written <= 0 || (size_t)written >= sizeof buffer - n) {
        return false;
    }
    char *end = NULL;
    double value = strtod(buffer, &end);
    if (!isfinite(value) || (nonzero && value == 0) || end != buffer + n + (size_t)written) {
        return false;
    }
    *out = value;
    return true;
}

static span range(size_t start, size_t end) {
    assert(start <= end && end <= USP_EXPR_MAX_SOURCE);
    return (span){.start = (uint16_t)start, .length = (uint16_t)(end - start)};
}

static span here(const parser *p) {
    return range(p->cursor, p->cursor + (p->cursor < p->length));
}

static node *fail(parser *p, span where, const char *message) {
    if (p->error) {
        *p->error = (usp_expr_error){.offset = where.start, .length = where.length, .message = message};
    }
    return NULL;
}

static char peek(const parser *p) {
    return p->cursor < p->length ? p->source[p->cursor] : '\0';
}

static char next_token(parser *p) {
    char c = peek(p);
    while (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++p->cursor;
        c = peek(p);
    }
    return c;
}

static bool take(parser *p, char c) {
    if (next_token(p) != c) {
        return false;
    }
    ++p->cursor;
    return true;
}

static bool matches(const parser *p, span where, const char *text) {
    return where.length == strlen(text) && !memcmp(p->source + where.start, text, where.length);
}

static node *allocate(parser *p, span where, usp_expr_opcode op) {
    if (p->used == USP_EXPR_MAX_OPS) {
        return fail(p, where, "expression exceeds instruction limit");
    }
    node *n = &p->nodes[p->used++];
    n->op = op;
    n->where = where;
    return n;
}

static node *literal(parser *p, span where, usp_expr_value value) {
    node *n = allocate(p, where, USP_EXPR_LITERAL);
    if (n) {
        n->value = value;
        n->constant = true;
    }
    return n;
}

static node *number(parser *p) {
    size_t start = p->cursor;
    while (digit(peek(p))) {
        ++p->cursor;
    }
    if (peek(p) == '.') {
        ++p->cursor;
        while (digit(peek(p))) {
            ++p->cursor;
        }
    }
    if (peek(p) == 'e' || peek(p) == 'E') {
        ++p->cursor;
        if (peek(p) == '-' || peek(p) == '+') {
            ++p->cursor;
        }
        while (digit(peek(p))) {
            ++p->cursor;
        }
    }
    span where = range(start, p->cursor);
    usp_expr_value value = {.type = USP_EXPR_SCALAR};
    if (!usp_expr_internal_number(p->source + start, where.length, &value.scalar)) {
        return fail(p, where, "invalid decimal number or out of range");
    }
    return literal(p, where, value);
}

static node *color(parser *p) {
    size_t start = p->cursor++;
    unsigned rgb = 0;
    for (int i = 0; i < 6; ++i) {
        int value = hex_digit(peek(p));
        if (value < 0) {
            return fail(p, range(start, p->cursor), "expected six hexadecimal color digits");
        }
        rgb = rgb * 16 + (unsigned)value;
        ++p->cursor;
    }
    return literal(p, range(start, p->cursor),
                   (usp_expr_value){
                       .type = USP_EXPR_RGB,
                       .rgb = {.r = (rgb >> 16) / 255.0, .g = ((rgb >> 8) & 255) / 255.0, .b = (rgb & 255) / 255.0},
                   });
}

static node *variable(parser *p, span where) {
    if (matches(p, where, "true") || matches(p, where, "false")) {
        return literal(p, where, (usp_expr_value){.type = USP_EXPR_BOOL, .boolean = matches(p, where, "true")});
    }
    if (matches(p, where, "pi") || matches(p, where, "tau")) {
        return literal(p, where,
                       (usp_expr_value){
                           .type = USP_EXPR_SCALAR,
                           .scalar = matches(p, where, "pi") ? 0x1.921fb54442d18p1 : 0x1.921fb54442d18p2,
                       });
    }
    node *n = allocate(p, where, USP_EXPR_LOAD);
    if (!n) {
        return NULL;
    }
    if (!p->resolve || !p->resolve(p->context, p->source + where.start, where.length, &n->index, &n->value.type)) {
        return fail(p, where, "unresolved variable");
    }
    if (n->value.type != USP_EXPR_SCALAR && n->value.type != USP_EXPR_BOOL && n->value.type != USP_EXPR_RGB) {
        return fail(p, where, "invalid variable type");
    }
    for (node *previous = p->nodes; previous != n; ++previous) {
        if (previous->op == USP_EXPR_LOAD && previous->index == n->index && previous->value.type != n->value.type) {
            return fail(p, where, "conflicting types for one input index");
        }
    }
    return n;
}

static node *operation(parser *p, span where, usp_expr_opcode op, node *a, node *b, node *c) {
    node *n = allocate(p, where, op);
    if (!n) {
        return NULL;
    }
    n->args[0] = a;
    n->args[1] = b;
    n->args[2] = c;
    n->arity = c ? 3 : b ? 2 : a ? 1 : 0;
    if (op == USP_EXPR_IF_FALSE) {
        if (a->value.type != USP_EXPR_BOOL || b->value.type != c->value.type) {
            return fail(p, where, "conditional requires a boolean and matching branch types");
        }
        n->value.type = b->value.type;
        return a->constant ? (a->value.boolean ? b : c) : n;
    }
    if (op == USP_EXPR_AND || op == USP_EXPR_OR) {
        if (a->value.type != USP_EXPR_BOOL || b->value.type != USP_EXPR_BOOL) {
            return fail(p, where, "logical operator requires booleans");
        }
        n->value.type = USP_EXPR_BOOL;
        return a->constant ? (a->value.boolean == (op == USP_EXPR_OR) ? a : b) : n;
    }

    usp_expr_value args[3] = {0};
    n->constant = true;
    for (size_t i = 0; i < n->arity; ++i) {
        args[i] = n->args[i]->value;
        n->constant &= n->args[i]->constant;
    }
    const char *problem = usp_expr_internal_apply(op, args, n->arity, false, &n->value);
    if (problem) {
        return fail(p, where, problem);
    }
    if (n->constant) {
        /* A dynamic guard can make a constant domain error unreachable. */
        n->fault = usp_expr_internal_apply(op, args, n->arity, true, &n->value);
        n->constant = !n->fault;
    }
    return n;
}

typedef struct function {
    const char *name;
    usp_expr_opcode op;
} function;

static const function functions[] = {
    {"abs", USP_EXPR_ABS},       {"sin", USP_EXPR_SIN},     {"cos", USP_EXPR_COS},
    {"exp", USP_EXPR_EXP},       {"log", USP_EXPR_LOG},     {"sqrt", USP_EXPR_SQRT},
    {"floor", USP_EXPR_FLOOR},   {"ceil", USP_EXPR_CEIL},   {"round", USP_EXPR_ROUND},
    {"fract", USP_EXPR_FRACT},   {"noise", USP_EXPR_NOISE}, {"min", USP_EXPR_MIN},
    {"max", USP_EXPR_MAX},       {"pow", USP_EXPR_POW},     {"atan2", USP_EXPR_ATAN2},
    {"clamp", USP_EXPR_CLAMP},   {"mix", USP_EXPR_MIX},     {"smoothstep", USP_EXPR_SMOOTHSTEP},
    {"spring", USP_EXPR_SPRING}, {"curve", USP_EXPR_CURVE}, {"pulse", USP_EXPR_PULSE},
    {"rgb", USP_EXPR_MAKE_RGB},
};

static node *expression(parser *p, int minimum, unsigned depth);

static node *call(parser *p, span where, unsigned depth) {
    size_t index = 0;
    size_t count = sizeof functions / sizeof *functions;
    while (index < count && !matches(p, where, functions[index].name)) {
        ++index;
    }
    if (index == count) {
        return fail(p, where, "unknown function");
    }
    node *args[3] = {0};
    size_t n = 0;
    do {
        if (n == 3) {
            return fail(p, where, "too many arguments");
        }
        args[n] = expression(p, 0, depth + 1);
        if (!args[n++]) {
            return NULL;
        }
    } while (take(p, ','));
    if (!take(p, ')')) {
        return fail(p, here(p), "expected ')' after function arguments");
    }
    return operation(p, where, functions[index].op, args[0], args[1], args[2]);
}

enum { PREFIX = 7 };

static node *prefix(parser *p, unsigned depth) {
    char c = next_token(p);
    span where = here(p);
    if (c == '(') {
        ++p->cursor;
        node *n = expression(p, 0, depth + 1);
        if (n && !take(p, ')')) {
            return fail(p, here(p), "expected ')'");
        }
        return n;
    }
    if (c == '-' || c == '!' || c == '+') {
        ++p->cursor;
        node *n = expression(p, PREFIX, depth + 1);
        if (!n) {
            return NULL;
        }
        if (c == '+') {
            return n->value.type == USP_EXPR_SCALAR ? n : fail(p, where, "unary '+' requires a scalar");
        }
        return operation(p, where, c == '-' ? USP_EXPR_NEGATE : USP_EXPR_NOT, n, NULL, NULL);
    }
    if (digit(c) || c == '.') {
        return number(p);
    }
    if (c == '#') {
        return color(p);
    }
    if (initial(c)) {
        for (;;) {
            ++p->cursor;
            while (initial(peek(p)) || digit(peek(p))) {
                ++p->cursor;
            }
            if (peek(p) != '.') {
                break;
            }
            ++p->cursor;
            if (!initial(peek(p))) {
                return fail(p, here(p), "expected identifier after '.'");
            }
        }
        where = range(where.start, p->cursor);
        return take(p, '(') ? call(p, where, depth) : variable(p, where);
    }
    return fail(p, where, "expected expression");
}

typedef struct infix {
    const char *symbol;
    int precedence;
    usp_expr_opcode op;
} infix;

static const infix operators[] = {
    {"?", 0, USP_EXPR_IF_FALSE}, {"||", 1, USP_EXPR_OR}, {"&&", 2, USP_EXPR_AND}, {"==", 3, USP_EXPR_EQ},
    {"!=", 3, USP_EXPR_NE},      {"<=", 4, USP_EXPR_LE}, {">=", 4, USP_EXPR_GE},  {"<", 4, USP_EXPR_LT},
    {">", 4, USP_EXPR_GT},       {"+", 5, USP_EXPR_ADD}, {"-", 5, USP_EXPR_SUB},  {"*", 6, USP_EXPR_MUL},
    {"/", 6, USP_EXPR_DIV},      {"%", 6, USP_EXPR_MOD},
};

static const infix *binary(parser *p) {
    char c = next_token(p);
    for (size_t i = 0; i < sizeof operators / sizeof *operators; ++i) {
        const infix *op = &operators[i];
        if (c == op->symbol[0] &&
            (!op->symbol[1] || (p->cursor + 1 < p->length && p->source[p->cursor + 1] == op->symbol[1]))) {
            return op;
        }
    }
    return NULL;
}

static node *expression(parser *p, int minimum, unsigned depth) {
    if (depth > USP_EXPR_MAX_DEPTH) {
        return fail(p, here(p), "expression nesting limit exceeded");
    }
    node *left = prefix(p, depth);
    while (left) {
        const infix *op = binary(p);
        if (!op || op->precedence < minimum) {
            break;
        }
        size_t start = p->cursor;
        p->cursor += strlen(op->symbol);
        span where = range(start, p->cursor);
        bool conditional = op->op == USP_EXPR_IF_FALSE;
        node *right = expression(p, conditional ? 0 : op->precedence + 1, depth + 1);
        if (!right) {
            return NULL;
        }
        node *last = NULL;
        if (conditional) {
            if (!take(p, ':')) {
                return fail(p, here(p), "expected ':' in conditional");
            }
            last = expression(p, 0, depth + 1);
            if (!last) {
                return NULL;
            }
        }
        left = operation(p, where, op->op, left, right, last);
    }
    return left;
}

static usp_expr_instruction *append(parser *p, const node *n, usp_expr_opcode op) {
    if (p->program.count == USP_EXPR_MAX_OPS) {
        fail(p, n->where, "branch exceeds instruction limit");
        return NULL;
    }
    usp_expr_instruction *ins = &p->program.code[p->program.count++];
    ins->op = (uint8_t)op;
    ins->type = (uint8_t)n->value.type;
    ins->offset = n->where.start;
    ins->length = n->where.length;
    return ins;
}

static void dependency(usp_expr *program, uint16_t index) {
    for (size_t i = 0; i < program->dep_count; ++i) {
        if (program->deps[i] == index) {
            return;
        }
    }
    program->deps[program->dep_count++] = index;
}

static bool generate(parser *p, const node *n, size_t depth, bool guarded) {
    if (depth >= USP_EXPR_MAX_STACK) {
        fail(p, n->where, "expression exceeds stack limit");
        return false;
    }
    if (n->fault && !guarded) {
        fail(p, n->where, n->fault);
        return false;
    }
    if (n->constant || n->op == USP_EXPR_LOAD) {
        usp_expr_instruction *ins = append(p, n, n->constant ? USP_EXPR_LITERAL : USP_EXPR_LOAD);
        if (!ins) {
            return false;
        }
        if (!n->constant) {
            ins->index = n->index;
            dependency(&p->program, n->index);
        } else if (n->value.type == USP_EXPR_RGB) {
            ins->rgb = n->value.rgb;
        } else {
            ins->scalar = n->value.type == USP_EXPR_BOOL ? n->value.boolean : n->value.scalar;
        }
        return true;
    }

    if (n->op == USP_EXPR_IF_FALSE || n->op == USP_EXPR_AND || n->op == USP_EXPR_OR) {
        if (!generate(p, n->args[0], depth, guarded)) {
            return false;
        }
        usp_expr_instruction *branch = append(p, n, n->op);
        if (!branch || !generate(p, n->args[1], depth, true)) {
            return false;
        }
        if (n->op == USP_EXPR_IF_FALSE) {
            usp_expr_instruction *end = append(p, n, USP_EXPR_JUMP);
            branch->index = p->program.count;
            if (!end || !generate(p, n->args[2], depth, true)) {
                return false;
            }
            branch = end;
        }
        branch->index = p->program.count;
        return true;
    }

    for (size_t i = 0; i < n->arity; ++i) {
        if (!generate(p, n->args[i], depth + i, guarded)) {
            return false;
        }
    }
    usp_expr_instruction *ins = append(p, n, n->op);
    if (!ins) {
        return false;
    }
    ins->index = n->arity;
    return true;
}

bool usp_expr_compile(const char *source, size_t length, usp_expr_resolve_fn resolve, void *context, usp_expr *out,
                      usp_expr_error *error) {
    parser p = {
        .source = source,
        .length = length,
        .resolve = resolve,
        .context = context,
        .error = error,
    };
    if (!source || !out || length > USP_EXPR_MAX_SOURCE) {
        fail(&p, (span){0}, "invalid arguments or expression source too long");
        return false;
    }
    node *root = expression(&p, 0, 0);
    if (!root) {
        return false;
    }
    if (p.cursor != length) {
        fail(&p, here(&p), "unexpected token after expression");
        return false;
    }
    if (!generate(&p, root, 0, false)) {
        return false;
    }
    p.program.type = root->value.type;
    *out = p.program;
    return true;
}

bool usp_expr_internal_emit_number(FILE *stream, double value) {
    static_assert(FLT_RADIX == 2 && DBL_MANT_DIG <= 64, "C emitter requires binary doubles up to 64 mantissa bits");
    if (!stream || !isfinite(value)) {
        return false;
    }
    /* An integer hexadecimal significand avoids locale-specific decimal points. */
    int exponent = 0;
    double fraction = frexp(fabs(value), &exponent);
    uint64_t bits = (uint64_t)ldexp(fraction, DBL_MANT_DIG);
    return fprintf(stream, "%s0x%" PRIx64 "p%d", signbit(value) ? "-" : "", bits, exponent - DBL_MANT_DIG) > 0;
}

static bool emit_instruction(FILE *stream, const usp_expr_instruction *ins) {
    if (ins->op > USP_EXPR_MAKE_RGB || ins->type > USP_EXPR_RGB ||
        fprintf(stream, "{.offset=%u,.length=%u,.index=%u,.op=%u,.type=%u", (unsigned)ins->offset,
                (unsigned)ins->length, (unsigned)ins->index, (unsigned)ins->op, (unsigned)ins->type) < 0) {
        return false;
    }
    if (ins->op == USP_EXPR_LITERAL) {
        if (ins->type == USP_EXPR_RGB) {
            if (fputs(",.rgb={.r=", stream) == EOF || !usp_expr_internal_emit_number(stream, ins->rgb.r) ||
                fputs(",.g=", stream) == EOF || !usp_expr_internal_emit_number(stream, ins->rgb.g) ||
                fputs(",.b=", stream) == EOF || !usp_expr_internal_emit_number(stream, ins->rgb.b) ||
                fputc('}', stream) == EOF) {
                return false;
            }
        } else if (fputs(",.scalar=", stream) == EOF || !usp_expr_internal_emit_number(stream, ins->scalar)) {
            return false;
        }
    }
    return fputs("},\n", stream) != EOF;
}

bool usp_expr_emit_c(FILE *stream, const usp_expr *program) {
    static const char *const types[] = {
        [USP_EXPR_SCALAR] = "USP_EXPR_SCALAR",
        [USP_EXPR_BOOL] = "USP_EXPR_BOOL",
        [USP_EXPR_RGB] = "USP_EXPR_RGB",
    };
    static_assert(sizeof types / sizeof *types == USP_EXPR_RGB + 1, "type name count");
    if (!stream || !program || !program->count || program->count > USP_EXPR_MAX_OPS ||
        program->dep_count > USP_EXPR_MAX_OPS || (unsigned)program->type > USP_EXPR_RGB) {
        return false;
    }
    if (fprintf(stream, "{.type=%s,.count=%u,.dep_count=%u,.deps={", types[program->type], (unsigned)program->count,
                (unsigned)program->dep_count) < 0) {
        return false;
    }
    if (program->dep_count == 0 && fputc('0', stream) == EOF) {
        return false;
    }
    for (size_t i = 0; i < program->dep_count; ++i) {
        if (fprintf(stream, "%u,", (unsigned)program->deps[i]) < 0) {
            return false;
        }
    }
    if (fputs("},.code={\n", stream) == EOF) {
        return false;
    }
    for (size_t i = 0; i < program->count; ++i) {
        if (!emit_instruction(stream, &program->code[i])) {
            return false;
        }
    }
    return fputs("}}", stream) != EOF && !ferror(stream);
}
