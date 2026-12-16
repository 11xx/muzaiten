#include <ushpar/player_contract.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

static const usp_signal schema[] = {
    {"width", USP_EXPR_SCALAR},      {"height", USP_EXPR_SCALAR},   {"dp", USP_EXPR_SCALAR},
    {"portrait", USP_EXPR_BOOL},     {"reduced", USP_EXPR_BOOL},    {"playing", USP_EXPR_BOOL},
    {"has_spectrum", USP_EXPR_BOOL}, {"position", USP_EXPR_SCALAR}, {"volume", USP_EXPR_SCALAR},
    {"bass", USP_EXPR_SCALAR},       {"mid", USP_EXPR_SCALAR},      {"treble", USP_EXPR_SCALAR},
    {"power", USP_EXPR_SCALAR},      {"clock", USP_EXPR_SCALAR},    {"hover", USP_EXPR_SCALAR},
    {"press", USP_EXPR_SCALAR},      {"dusk", USP_EXPR_RGB},        {"warm", USP_EXPR_RGB},
    {"cool", USP_EXPR_RGB},          {"glint", USP_EXPR_RGB},       {"elapsed", USP_EXPR_SCALAR},
    {"duration", USP_EXPR_SCALAR}};
static const char *const styles[] = {"glasswave", "sleeve", "groove", "aurora"};
_Static_assert(sizeof styles / sizeof styles[0] == GW_STYLES, "all styles have stable IDs");

const usp_signal *gw_signals(size_t *n) {
    if (n) {
        *n = sizeof schema / sizeof schema[0];
    }
    return schema;
}
int gw_signal_index(const char *name) {
    size_t n;
    gw_signals(&n);
    if (name) {
        for (size_t i = 0; i < n; i++) {
            if (!strcmp(schema[i].name, name)) {
                return (int)i;
            }
        }
    }
    return -1;
}
const char *gw_style_id(gw_style style) {
    return (unsigned)style < GW_STYLES ? styles[style] : "";
}
gw_style gw_program_style(const gw_program *p) {
    int root = usp_find_site(p, "scene");
    if (root >= 0) {
        for (int i = 0; i < GW_STYLES; i++) {
            if (!strcmp(styles[i], p->sites[root].kind)) {
                return (gw_style)i;
            }
        }
    }
    return GW_STYLES;
}
static bool has(const char *tokens, const char *name) {
    if (!name[0]) {
        return false;
    }
    size_t n = strlen(name);
    while (*tokens) {
        size_t size = strcspn(tokens, " ");
        if (size == n && !memcmp(tokens, name, n)) {
            return true;
        }
        tokens += size;
        if (*tokens) {
            ++tokens;
        }
    }
    return false;
}
typedef struct role {
    const char *name, *kinds, *props;
    bool transform;
} role;
static const role components[] = {
    {"scene", "glasswave sleeve groove aurora",
     "motion response yaw elevation intensity saturation roughness depth quality", false},
    {"water", "pool", "water reflection caustics", false},
    {"wave", "fins", "bend glow", false},
    {"lens", "crystal", "lens", false},
    {"cover", "print platter", "edge tint turn brush grooves lamp wear rpm gearing friction", true},
    {"play", "sphere disc", "amber material", true},
    {"volume", "bead", "edge tint", true},
    {"title", "text", "", true},
    {"byline", "text", "", true},
    {"timeline", "ruler", "", true},
    {"queue", "strip", "edge tint mode spacing focus", false},
    {"backdrop", "haze silk studio", "relief twist light dust", false},
    {"orbit", "halo", "radius intensity density", false},
    {"transport", "controls", "spread", false},
};
static const role *component(const char *name) {
    for (size_t i = 0; i < sizeof components / sizeof components[0]; i++) {
        if (!strcmp(name, components[i].name)) {
            return components + i;
        }
    }
    return NULL;
}

static bool fail(usp_error *error, const char *why, const char *name) {
    if (error) {
        snprintf(error->message, sizeof error->message, "%s %.80s", why, name);
    }
    return false;
}
static const role *component_at(const usp_program *p, int site) {
    static const role extra[] = {
        {"knob", "knob", "angle brush mount", true},
        {"crystal", "crystal", "lens rim dispersion tint mount", true},
    };
    const usp_site *s = &p->sites[site];
    const role *r = component(s->name);
    if (r && (strcmp(s->name, "lens") || gw_program_style(p) == GW_GLASS)) {
        return r;
    }
    for (size_t i = 0; i < sizeof extra / sizeof *extra; i++) {
        if (!strcmp(s->kind, extra[i].kinds)) {
            return extra + i;
        }
    }
    return NULL;
}
static bool accepted(const usp_program *p, int site, const char *name, usp_expr_type type, usp_error *err) {
    if (site < 0 || site >= p->site_count) {
        return fail(err, "Invalid site for", name);
    }
    const role *r = component_at(p, site);
    if (!r) {
        return fail(err, "Unknown site", p->sites[site].name);
    }
    if (type == USP_EXPR_RGB && !strcmp(r->name, "scene") && has("key fill", name)) {
        return true;
    }
    if (type != USP_EXPR_SCALAR) {
        return fail(err, "Invalid property type for", name);
    }
    if (has(r->props, name) || (r->transform && has("x y scale cx cy size", name))) {
        return true;
    }
    return fail(err, "Unknown property", name);
}

bool gw_validate(const gw_program *p, void *context, usp_error *err) {
    (void)context;
    if (err) {
        *err = (usp_error){0};
    }
    if (!p || p->site_count > USP_SITES || p->param_count > USP_PARAMS || p->binding_count > USP_BINDINGS ||
        p->manifest.schema != USP_PACKAGE_SCHEMA || strcmp(p->manifest.surface, "player") ||
        p->manifest.required_count > USP_PACKAGE_CAP_MAX || p->manifest.preferred_count > USP_PACKAGE_CAP_MAX) {
        return fail(err, "Expected a supported player design", "");
    }
    size_t count;
    gw_signals(&count);
    if (p->signal_count != count) {
        return fail(err, "Mismatched signal count", "");
    }
    for (size_t i = 0; i < count; i++) {
        if (p->signal_specs[i].type != schema[i].type || strcmp(p->signal_specs[i].name, schema[i].name)) {
            return fail(err, "Mismatched signal", schema[i].name);
        }
    }
    for (size_t i = 0; i < p->manifest.required_count; i++) {
        const char *req = p->manifest.required[i];
        if (!has("player transport queue covers glass water platter silk knobs crystal", req)) {
            return fail(err, "Missing required capability", req);
        }
    }
    gw_style style = gw_program_style(p);
    if (style == GW_STYLES) {
        return fail(err, "Missing or unsupported scene", "");
    }
    int knobs = 0, lenses = 0;
    for (int i = 0; i < p->site_count; i++) {
        const usp_site *s = p->sites + i;
        const role *r = component_at(p, i);
        if (!r || !has(r->kinds, s->kind)) {
            return fail(err, "Unknown component at", s->name);
        }
        if (!strcmp(r->name, "knob")) {
            int param = usp_find_param(p, i, "angle");
            if (++knobs > 4 || param < 0 || p->params[param].minimum != 0 || p->params[param].maximum != 1) {
                return fail(err, "Allow up to four knobs with angle from 0 to 1 at", s->name);
            }
        }
        if (!strcmp(r->name, "crystal") && ++lenses > 4) {
            return fail(err, "More than four lenses at", s->name);
        }
    }
    const char *const required[] = {"scene",  "cover",    "play",  "volume",   "title",
                                    "byline", "timeline", "queue", "backdrop", "transport"};
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if (usp_find_site(p, required[i]) < 0) {
            return fail(err, "Missing player site", required[i]);
        }
    }
    int cover = usp_find_site(p, "cover");
    if ((style == GW_GROOVE) != (!strcmp(p->sites[cover].kind, "platter"))) {
        return fail(err, "Incompatible cover", p->sites[cover].kind);
    }
    if ((style == GW_AURORA) != (!strcmp(p->sites[usp_find_site(p, "backdrop")].kind, "silk"))) {
        return fail(err, "Incompatible backdrop", "");
    }
    if ((style == GW_AURORA) != (usp_find_site(p, "orbit") >= 0)) {
        return fail(err, "Incompatible orbit", "");
    }
    if ((style == GW_GLASS) != (usp_find_site(p, "water") >= 0) ||
        (style == GW_GLASS) != (usp_find_site(p, "wave") >= 0) || (style == GW_GLASS && usp_find_site(p, "lens") < 0)) {
        return fail(err, "Incompatible glass assembly", "");
    }
    for (int i = 0; i < p->param_count; i++) {
        const usp_param *a = p->params + i;
        if (!accepted(p, a->site, a->name, USP_EXPR_SCALAR, err)) {
            return false;
        }
        if (a->minimum < -8192 || a->maximum > 8192 || a->maximum <= a->minimum || a->value < a->minimum ||
            a->value > a->maximum || !isfinite(a->value) || !isfinite(a->minimum) || !isfinite(a->maximum)) {
            return fail(err, "Invalid adjustment range", a->name);
        }
    }
    for (int i = 0; i < p->binding_count; i++) {
        const usp_binding *b = p->bindings + i;
        if (!accepted(p, b->site, b->name, b->expr.type, err)) {
            return false;
        }
        if (!b->expr.count || b->expr.count > USP_EXPR_MAX_OPS || b->expr.dep_count > USP_EXPR_MAX_OPS) {
            return fail(err, "Invalid expression at", b->name);
        }
        if (has("x y scale size cx cy spread turn motion rpm gearing friction mode spacing focus quality material "
                "mount",
                b->name)) {
            for (int j = 0; j < b->expr.count; j++) {
                if (b->expr.code[j].op != USP_EXPR_LOAD) {
                    continue;
                }
                unsigned k = b->expr.code[j].index;
                if (k >= 5 && k < p->signal_count) {
                    return fail(err, "Only viewport signals can change geometry or timing", b->name);
                }
            }
        }
    }
    return true;
}

const char *gw_choice(const gw_program *p, int param, int value) {
    static const struct {
        const char *site, *key, *labels[4];
    } choices[] = {
        {"play", "material", {"Glass", "Titanium", "Porcelain", "Crystal"}},
        {"scene", "quality", {"Auto", "Full", "75%", "50%"}},
        {"queue", "mode", {"Strip", "Carousel"}},
    };
    if (!p || param < 0 || param >= p->param_count || param >= USP_PARAMS || (unsigned)value >= 4) {
        return NULL;
    }
    const usp_param *a = p->params + param;
    if (a->site >= p->site_count || a->site >= USP_SITES) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof choices / sizeof *choices; i++) {
        if (!strcmp(p->sites[a->site].name, choices[i].site) && !strcmp(a->name, choices[i].key)) {
            return choices[i].labels[value];
        }
    }
    return NULL;
}
