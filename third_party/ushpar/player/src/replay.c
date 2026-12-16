#define _POSIX_C_SOURCE 200809L
#include "replay.h"

#include <assert.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <zlib.h>

#include "gw_snapshot.h"

/* A gzip member carries the frozen shader ABI. The byte-order tag rejects
   foreign float layouts. The source and JSON siblings are for editing only. */
typedef struct replay_header {
    char magic[8];
    uint32_t endian, side, source_size, signal_count;
    uint32_t width, height, quarters, vulkan;
    uint64_t source_hash;
    double clock;
} replay_header;

static_assert(sizeof(replay_header) == 56 && sizeof(double) == 8 && sizeof(float) == 4, "replay header layout");
static_assert(sizeof(gw_uniforms) == (GW_PARAMS + GW_FINS * GW_LAYERS) * 16, "packed shader vectors");

enum { MAX_DIMENSION = 16384, MAX_FILE = 160 * 1024 * 1024 };

typedef struct adjustment {
    char site[USP_NAME], name[USP_NAME];
    double authored, value;
} adjustment;

typedef struct adjustments {
    uint32_t count;
    adjustment items[USP_PARAMS];
} adjustments;

struct gw_replay {
    adjustments live;
    replay_header header;
    gw_uniforms uniforms;
    usp_expr_value signals[USP_SIGNALS];
    char *source;
    uint8_t *atlas, *labels;
};

typedef struct capture {
    replay_header header;
    gw_snapshot image;
    adjustments live;
    const gw_program *program;
    const usp_map *map;
    const usp_values *values;
    const char *source;
    gw_target target;
    int site;
    float u, v;
    bool frozen;
} capture;

static bool fail(usp_error *error, const char *message) {
    if (error) {
        error->where = (usp_span){0};
        snprintf(error->message, sizeof error->message, "%s", message);
    }
    return false;
}

static bool valid_header(const replay_header *h) {
    size_t count;
    gw_signals(&count);
    return !memcmp(h->magic, "USHPIN1", sizeof h->magic) && h->endian == 1 && h->side == GW_ART_SIDE &&
           h->source_size && h->source_size <= USP_PACKAGE_SOURCE_MAX && h->signal_count == count &&
           count <= USP_SIGNALS && h->width && h->height && h->width <= MAX_DIMENSION && h->height <= MAX_DIMENSION &&
           h->width * h->height <= GW_REPLAY_MAX_PIXELS && h->quarters >= 2 && h->quarters <= 4 && h->vulkan <= 1 &&
           isfinite(h->clock);
}

static bool valid_vectors(const float vectors[][4], size_t count) {
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < 4; j++) {
            if (!isfinite(vectors[i][j]) || fabsf(vectors[i][j]) > 1000000.f) {
                return false;
            }
        }
    }
    return true;
}

static bool whole(float value, float max) {
    return value >= 0 && value <= max && value == truncf(value);
}

static bool valid_scene(const replay_header *h, const gw_uniforms *scene) {
    const float (*p)[4] = scene->params;
    if (!valid_vectors(p, GW_PARAMS)) {
        return false;
    }
    for (int i = 0; i < GW_LAYERS; i++) {
        if (!valid_vectors(scene->fins[i], GW_FINS)) {
            return false;
        }
    }
    float visible = p[GW_INFO][2], count = p[GW_FLAGS][0], style = p[GW_STATE][3];
    return p[GW_SIZE][0] == (float)h->width && p[GW_SIZE][1] == (float)h->height &&
           whole(style, (float)(GW_STYLES - 1)) && whole(count, (float)GW_TRACKS) && whole(visible, (float)GW_NEXT) &&
           visible <= fmaxf(0, count - 1) && whole(p[GW_DRAG][2], visible) && whole(p[140][0], 4) &&
           whole(p[140][1], 4);
}

static int tiles(const gw_uniforms *scene) {
    return (int)fminf(scene->params[GW_FLAGS][0], scene->params[GW_INFO][2] + 1.f);
}

static size_t row_offset(int slot, int y) {
    return 4u * ((size_t)(slot / 3 * GW_ART_SIDE + y) * GW_ART_W + (size_t)(slot % 3) * GW_ART_SIDE);
}

static void components(usp_expr_value value, double out[3]) {
    switch (value.type) {
    case USP_EXPR_BOOL:
        out[0] = value.boolean ? 1 : 0;
        break;
    case USP_EXPR_SCALAR:
        out[0] = value.scalar;
        break;
    case USP_EXPR_RGB:
        out[0] = value.rgb.r;
        out[1] = value.rgb.g;
        out[2] = value.rgb.b;
        break;
    }
}

static bool put(gzFile file, const void *bytes, size_t length) {
    return length <= INT_MAX && gzwrite(file, bytes, (unsigned)length) == (int)length;
}

static bool same_number(double a, double b) {
    return a == b && signbit(a) == signbit(b);
}

/* The optional tail records only changed control inputs. Names survive
   declaration reordering in an edited design. */
static bool write_adjustments(gzFile file, const adjustments *live) {
    if (!live->count) {
        return true;
    }
    if (!put(file, &live->count, sizeof live->count)) {
        return false;
    }
    for (size_t i = 0; i < live->count; i++) {
        const adjustment *item = live->items + i;
        if (!put(file, item->site, strlen(item->site) + 1) || !put(file, item->name, strlen(item->name) + 1) ||
            !put(file, &item->authored, sizeof item->authored) || !put(file, &item->value, sizeof item->value)) {
            return false;
        }
    }
    return true;
}

static bool write_frame(gzFile file, const capture *c) {
    const replay_header *h = &c->header;
    if (!put(file, h, sizeof *h) || !put(file, c->source, h->source_size) ||
        !put(file, c->image.uniforms, sizeof *c->image.uniforms)) {
        return false;
    }
    for (size_t i = 0; i < h->signal_count; i++) {
        const usp_signal *signal = &c->program->signal_specs[i];
        double rgb[3] = {0};
        components(c->values->inputs[i], rgb);
        uint8_t type = (uint8_t)signal->type;
        if (!put(file, signal->name, strlen(signal->name) + 1) || !put(file, &type, 1) || !put(file, rgb, sizeof rgb)) {
            return false;
        }
    }
    int count = tiles(c->image.uniforms);
    /* With no current record the platter samples the uniform empty tile. */
    if (!count && !put(file, c->image.atlas, 4)) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        for (int y = 0; y < GW_ART_SIDE; y++) {
            if (!put(file, c->image.atlas + row_offset(i, y), GW_ART_SIDE * 4)) {
                return false;
            }
        }
    }
    return put(file, c->image.labels, h->width * h->height * 4u) && write_adjustments(file, &c->live);
}

static bool get(gzFile file, void *bytes, size_t length) {
    return length <= INT_MAX && gzread(file, bytes, (unsigned)length) == (int)length;
}

static bool read_signal(gzFile file, const usp_signal *signal, usp_expr_value *out) {
    char name[USP_NAME];
    uint8_t type;
    double rgb[3];
    if (!get(file, name, strlen(signal->name) + 1) || memcmp(name, signal->name, strlen(signal->name) + 1) ||
        !get(file, &type, 1) || type != signal->type || !get(file, rgb, sizeof rgb) || !isfinite(rgb[0]) ||
        !isfinite(rgb[1]) || !isfinite(rgb[2])) {
        return false;
    }
    out->type = signal->type;
    switch (signal->type) {
    case USP_EXPR_BOOL:
        out->boolean = rgb[0] != 0;
        return rgb[0] == 0 || rgb[0] == 1;
    case USP_EXPR_SCALAR:
        out->scalar = rgb[0];
        return true;
    case USP_EXPR_RGB:
        out->rgb = (usp_expr_rgb){rgb[0], rgb[1], rgb[2]};
        return true;
    }
    return false;
}

static bool read_name(gzFile file, char name[USP_NAME]) {
    for (size_t i = 0; i < USP_NAME; i++) {
        int ch = gzgetc(file);
        if (ch == 0) {
            name[i] = 0;
            return i != 0;
        }
        if (!(ch >= 'a' && ch <= 'z') && !(i && (ch == '_' || (ch >= '0' && ch <= '9')))) {
            return false;
        }
        name[i] = (char)ch;
    }
    return false;
}

static bool read_adjustments(gzFile file, adjustments *live) {
    int bytes = gzread(file, &live->count, sizeof live->count);
    if (!bytes) {
        return gzeof(file);
    }
    if (bytes != (int)sizeof live->count || !live->count || live->count > USP_PARAMS) {
        return false;
    }
    for (size_t i = 0; i < live->count; i++) {
        adjustment *item = live->items + i;
        if (!read_name(file, item->site) || !read_name(file, item->name) ||
            !get(file, &item->authored, sizeof item->authored) || !get(file, &item->value, sizeof item->value) ||
            !isfinite(item->authored) || !isfinite(item->value) || same_number(item->authored, item->value)) {
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(item->site, live->items[j].site) && !strcmp(item->name, live->items[j].name)) {
                return false;
            }
        }
    }
    uint8_t extra;
    return gzread(file, &extra, 1) == 0 && gzeof(file);
}

static bool read_frame(gzFile file, gw_replay *r) {
    replay_header *h = &r->header;
    if (gzdirect(file) || !get(file, h, sizeof *h) || !valid_header(h)) {
        return false;
    }
    r->source = malloc(h->source_size + 1u);
    if (!r->source || !get(file, r->source, h->source_size) || memchr(r->source, 0, h->source_size) ||
        usp_hash(r->source, h->source_size) != h->source_hash || !get(file, &r->uniforms, sizeof r->uniforms) ||
        !valid_scene(h, &r->uniforms)) {
        return false;
    }
    r->source[h->source_size] = 0;
    size_t count;
    const usp_signal *signals = gw_signals(&count);
    for (size_t i = 0; i < count; i++) {
        if (!read_signal(file, signals + i, r->signals + i)) {
            return false;
        }
    }
    r->atlas = calloc(GW_ART_W * GW_ART_H, 4);
    if (!r->atlas) {
        return false;
    }
    int visible = tiles(&r->uniforms);
    if (!visible) {
        uint8_t empty[4];
        if (!get(file, empty, sizeof empty)) {
            return false;
        }
        for (size_t i = 0; i < GW_ART_W * GW_ART_H; i++) {
            memcpy(r->atlas + i * 4, empty, sizeof empty);
        }
    }
    for (int i = 0; i < visible; i++) {
        for (int y = 0; y < GW_ART_SIDE; y++) {
            if (!get(file, r->atlas + row_offset(i, y), GW_ART_SIDE * 4)) {
                return false;
            }
        }
    }
    size_t size = h->width * h->height * 4u;
    r->labels = malloc(size);
    return r->labels && get(file, r->labels, size) && read_adjustments(file, &r->live);
}

gw_replay *gw_replay_open(const char *path, usp_error *error) {
    int fd = path ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK) : -1;
    struct stat st;
    gzFile file = NULL;
    if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= MAX_FILE) {
        file = gzdopen(fd, "rb");
    }
    if (!file) {
        if (fd >= 0) {
            close(fd);
        }
        fail(error, "Cannot open replay. Select a regular .replay file up to 160 MiB.");
        return NULL;
    }
    gw_replay *r = calloc(1, sizeof *r);
    bool ok = r && read_frame(file, r);
    if (gzclose(file) != Z_OK || !ok) {
        gw_replay_close(r);
        fail(error, "Incomplete, damaged or incompatible replay.");
        return NULL;
    }
    return r;
}

void gw_replay_close(gw_replay *r) {
    if (r) {
        free(r->source);
        free(r->atlas);
        free(r->labels);
        free(r);
    }
}

int gw_replay_width(const gw_replay *r) {
    return (int)r->header.width;
}

int gw_replay_height(const gw_replay *r) {
    return (int)r->header.height;
}

bool gw_replay_vulkan(const gw_replay *r) {
    return r->header.vulkan != 0;
}

const char *gw_replay_source(const gw_replay *r, size_t *length) {
    if (length) {
        *length = r->header.source_size;
    }
    return r->source;
}

bool gw_replay_render(const gw_replay *r, gw_gpu *gpu, const gw_program *patch, uint8_t *rgba, usp_error *error) {
    if (!r || !rgba) {
        return fail(error, "Missing replay or output buffer.");
    }
    gw_uniforms scene = r->uniforms;
    if (patch) {
        if (!gw_validate(patch, NULL, error)) {
            return false;
        }
        if ((float)gw_program_style(patch) != scene.params[GW_STATE][3]) {
            return fail(error, "Use a material from the captured style.");
        }
        double parameters[USP_PARAMS];
        for (size_t i = 0; i < patch->param_count; i++) {
            parameters[i] = patch->params[i].value;
        }
        for (size_t i = 0; i < r->live.count; i++) {
            const adjustment *a = r->live.items + i;
            int index = usp_find_param(patch, usp_find_site(patch, a->site), a->name);
            if (index >= 0 && same_number(patch->params[index].value, a->authored)) {
                parameters[index] = a->value;
            }
        }
        if (!gw_apply_captured_optics(&scene, patch, r->signals, parameters, error)) {
            return false;
        }
        if (!valid_scene(&r->header, &scene)) {
            return fail(error, "Patched scene is outside replay limits.");
        }
    }
    int w = gw_replay_width(r), h = gw_replay_height(r);
    if (gpu) {
        if (!gw_gpu_set_scale(gpu, (float)r->header.quarters * .25f) ||
            !gw_gpu_capture(gpu, w, h, &scene, r->labels, r->atlas, rgba)) {
            return fail(error, SDL_GetError());
        }
        return true;
    }
    return gw_software(w, h, &scene, r->labels, r->atlas, rgba) || fail(error, "Software replay failed.");
}

static bool expression_matches(const usp_expr *x, const usp_expr *y) {
    if (x->type != y->type || x->count != y->count) {
        return false;
    }
    for (size_t i = 0; i < x->count; i++) {
        const usp_expr_instruction *a = x->code + i, *b = y->code + i;
        if (a->op != b->op || a->index != b->index || a->type != b->type || a->offset != b->offset ||
            a->length != b->length) {
            return false;
        }
        if (a->op == USP_EXPR_LITERAL) {
            if (a->type == USP_EXPR_RGB) {
                if (a->rgb.r != b->rgb.r || a->rgb.g != b->rgb.g || a->rgb.b != b->rgb.b) {
                    return false;
                }
            } else if (a->scalar != b->scalar) {
                return false;
            }
        }
    }
    return true;
}

static bool matches(const gw_program *a, const gw_program *b) {
    if (!a || !b || !usp_manifest_equal(&a->manifest, &b->manifest) || a->signal_count != b->signal_count ||
        a->site_count != b->site_count || a->param_count != b->param_count || a->binding_count != b->binding_count) {
        return false;
    }
    for (size_t i = 0; i < a->signal_count; i++) {
        if (a->signal_specs[i].type != b->signal_specs[i].type || strcmp(a->signal_specs[i].name, b->signal_specs[i].name)) {
            return false;
        }
    }
    for (size_t i = 0; i < a->site_count; i++) {
        if (strcmp(a->sites[i].name, b->sites[i].name) || strcmp(a->sites[i].kind, b->sites[i].kind)) {
            return false;
        }
    }
    for (size_t i = 0; i < a->param_count; i++) {
        const usp_param *x = a->params + i, *y = b->params + i;
        if (x->site != y->site || !same_number(x->value, y->value) || x->minimum != y->minimum ||
            x->maximum != y->maximum || strcmp(x->name, y->name)) {
            return false;
        }
    }
    for (size_t i = 0; i < a->binding_count; i++) {
        const usp_binding *x = a->bindings + i, *y = b->bindings + i;
        if (x->site != y->site || strcmp(x->name, y->name) || !expression_matches(&x->expr, &y->expr)) {
            return false;
        }
    }
    return true;
}

static bool prepare(capture *c, const gw_view *view, const usp_editor *editor, const gw_target *target,
                    usp_error *error) {
    if (!view || !editor || !target || !(c->u >= 0 && c->u <= 1 && c->v >= 0 && c->v <= 1) ||
        !gw_last_snapshot(view, &c->image) || !gw_resolve(view, target->id, &c->target)) {
        return fail(error, "Wait for the target to appear before capturing.");
    }
    c->program = usp_editor_program(editor);
    c->map = usp_editor_map(editor);
    c->values = gw_evaluated(view);
    if (!c->values || !matches(c->program, gw_active(view))) {
        return fail(error, "The editor and rendered design differ. Finish editing and retry.");
    }
    for (size_t i = 0; i < c->program->param_count; i++) {
        const usp_param *param = c->program->params + i;
        double value = c->values->inputs[c->program->signal_count + i].scalar;
        if (!same_number(value, param->value)) {
            adjustment *item = c->live.items + c->live.count++;
            SDL_strlcpy(item->site, c->program->sites[param->site].name, sizeof item->site);
            SDL_strlcpy(item->name, param->name, sizeof item->name);
            item->authored = param->value;
            item->value = value;
        }
    }
    c->site = usp_find_site(c->program, gw_target_site(&c->target));
    if (c->site < 0) {
        c->site = usp_find_site(c->program, "scene");
    }
    size_t n;
    c->source = usp_editor_source(editor, &n);
    c->frozen = gw_frozen(view);
    const gw_layout *layout = gw_controls(view);
    float scale = c->image.device ? gw_current_scale(view) : 1.f;
    if (c->site < 0 || n > USP_PACKAGE_SOURCE_MAX || !(layout->width > 0 && layout->width <= (float)MAX_DIMENSION) ||
        !(layout->height > 0 && layout->height <= (float)MAX_DIMENSION) ||
        !(scale == 1 || scale == .75f || scale == .5f)) {
        return fail(error, "Unsupported replay dimensions, scale or design.");
    }
    c->header = (replay_header){
        .magic = "USHPIN1",
        .endian = 1,
        .side = GW_ART_SIDE,
        .source_size = (uint32_t)n,
        .signal_count = c->program->signal_count,
        .width = (uint32_t)layout->width,
        .height = (uint32_t)layout->height,
        .quarters = (uint32_t)(scale * 4),
        .vulkan = c->image.device != NULL,
        .source_hash = c->map->hash,
        .clock = c->image.clock,
    };
    if (!valid_header(&c->header) || !valid_scene(&c->header, c->image.uniforms) ||
        c->image.uniforms->params[GW_STATE][3] != (float)gw_program_style(c->program)) {
        return fail(error, "Scene is incompatible or exceeds the 32 megapixel replay limit.");
    }
    return true;
}

static void json_value(FILE *stream, usp_expr_value v) {
    switch (v.type) {
    case USP_EXPR_BOOL:
        fputs(v.boolean ? "true" : "false", stream);
        break;
    case USP_EXPR_SCALAR:
        fprintf(stream, "%.17g", v.scalar);
        break;
    case USP_EXPR_RGB:
        fprintf(stream, "[%.17g,%.17g,%.17g]", v.rgb.r, v.rgb.g, v.rgb.b);
        break;
    }
}

static void json_string(FILE *stream, const char *text, size_t length) {
    fputc('"', stream);
    for (size_t i = 0; i < length; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 32) {
            fprintf(stream, "\\u%04x", (unsigned)ch);
        } else {
            if (ch == '"' || ch == '\\') {
                fputc('\\', stream);
            }
            fputc(ch, stream);
        }
    }
    fputc('"', stream);
}

static void json_span(FILE *stream, const char *source, usp_span span) {
    fprintf(stream, "\"line\":%u,\"column\":%u,\"offset\":%u,\"length\":%u,\"source\":", span.line, span.column,
            span.offset, span.length);
    json_string(stream, source + span.offset, span.length);
}

#if SDL_VERSION_ATLEAST(3, 4, 0)
static void json_device(FILE *stream, SDL_GPUDevice *device) {
    static const struct {
        const char *key, *property;
    } fields[] = {
        {"adapter", SDL_PROP_GPU_DEVICE_NAME_STRING},
        {"driver", SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING},
        {"driver_version", SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING},
    };
    SDL_PropertiesID properties = SDL_GetGPUDeviceProperties(device);
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        const char *value = SDL_GetStringProperty(properties, fields[i].property, NULL);
        if (value && *value) {
            fprintf(stream, "  \"%s\": ", fields[i].key);
            json_string(stream, value, strlen(value));
            fputs(",\n", stream);
        }
    }
}
#endif

static void json_properties(FILE *stream, const capture *c, int site) {
    const gw_program *p = c->program;
    const char *comma = "";
    fputc('[', stream);
    for (size_t i = 0; i < p->param_count; i++) {
        const usp_param *param = p->params + i;
        if (param->site == site) {
            fprintf(stream, "%s\n    {\"param\":\"%s\",\"min\":%.17g,\"max\":%.17g,\"value\":%.17g,", comma,
                    param->name, param->minimum, param->maximum, c->values->inputs[p->signal_count + i].scalar);
            json_span(stream, c->source, c->map->params[i]);
            fputc('}', stream);
            comma = ",";
        }
    }
    for (size_t i = 0; i < p->binding_count; i++) {
        const usp_binding *binding = p->bindings + i;
        if (binding->site != site) {
            continue;
        }
        fprintf(stream, "%s\n    {\"bind\":\"%s\",\"value\":", comma, binding->name);
        json_value(stream, c->values->outputs[i]);
        fputc(',', stream);
        json_span(stream, c->source, c->map->bindings[i]);
        fputs(",\"inputs\":{", stream);
        for (size_t j = 0; j < binding->expr.dep_count; j++) {
            size_t index = binding->expr.deps[j];
            const char *sep = j ? "," : "";
            if (index < p->signal_count) {
                fprintf(stream, "%s\"%s\":", sep, p->signal_specs[index].name);
            } else {
                const usp_param *param = p->params + (index - p->signal_count);
                fprintf(stream, "%s\"%s.%s\":", sep, p->sites[param->site].name, param->name);
            }
            json_value(stream, c->values->inputs[index]);
        }
        fputs("}}", stream);
        comma = ",";
    }
    fputs("\n  ]", stream);
}

static void metadata(FILE *stream, const capture *c) {
    const gw_program *p = c->program;
    const replay_header *h = &c->header;
    const gw_uniforms *scene = c->image.uniforms;
    gw_box b = c->target.box;
    fprintf(stream,
            "{\n  \"format\": \"ushpar-replay/1\",\n"
            "  \"package\": \"%s\", \"version\": %u, \"style\": \"%s\",\n"
            "  \"source_hash\": \"%016" PRIx64 "\", \"uniform_hash\": \"%016" PRIx64 "\",\n"
            "  \"width\": %u, \"height\": %u, \"renderer\": \"%s\", \"scale\": %.2f,\n"
            "  \"clock\": %.17g, \"frozen\": %s, \"visible_tiles\": %d,\n"
            "  \"site\": \"%s\", \"kind\": \"%s\", \"node_id\": \"%" PRIu64 "\",\n"
            "  \"box\": [%.9g,%.9g,%.9g,%.9g], \"u\": %.9g, \"v\": %.9g,\n",
            p->manifest.id, p->manifest.version, gw_style_id(gw_program_style(p)), h->source_hash,
            usp_hash(scene, sizeof *scene), h->width, h->height, h->vulkan ? "vulkan" : "cpu", h->quarters * .25,
            h->clock, c->frozen ? "true" : "false", tiles(scene), p->sites[c->site].name, p->sites[c->site].kind,
            c->target.id, b.x, b.y, b.w, b.h, c->u, c->v);
#if SDL_VERSION_ATLEAST(3, 4, 0)
    if (c->image.device) {
        json_device(stream, c->image.device);
    }
#endif
    fputs("  \"signals\": {", stream);
    for (size_t i = 0; i < p->signal_count; i++) {
        fprintf(stream, "%s\n    \"%s\": ", i ? "," : "", p->signal_specs[i].name);
        json_value(stream, c->values->inputs[i]);
    }
    fputs("\n  },\n", stream);
    fputs("  \"overrides\": [", stream);
    for (size_t i = 0; i < c->live.count; i++) {
        const adjustment *a = c->live.items + i;
        fprintf(stream, "%s{\"site\":\"%s\",\"param\":\"%s\",\"authored\":%.17g,\"value\":%.17g}", i ? "," : "",
                a->site, a->name, a->authored, a->value);
    }
    fputs("],\n", stream);
    int scene_site = usp_find_site(p, "scene");
    if (scene_site >= 0 && c->site != scene_site) {
        fputs("  \"scene_properties\": ", stream);
        json_properties(stream, c, scene_site);
        fputs(",\n", stream);
    }
    fputs("  \"properties\": ", stream);
    json_properties(stream, c, c->site);
    fputs("\n}\n", stream);
}

static bool write_metadata(FILE *stream, const capture *c) {
    locale_t locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!locale) {
        return false;
    }
    locale_t saved = uselocale(locale);
    if (saved) {
        metadata(stream, c);
        uselocale(saved);
    }
    freelocale(locale);
    return saved && !ferror(stream);
}

typedef enum part { SOURCE, METADATA, FRAME } part;

static bool write_part(int fd, part which, const capture *c) {
    if (which == FRAME) {
        gzFile file = gzdopen(fd, "wb1");
        if (!file) {
            close(fd);
            return false;
        }
        bool ok = write_frame(file, c);
        return gzclose(file) == Z_OK && ok;
    }
    FILE *file = fdopen(fd, "wb");
    if (!file) {
        close(fd);
        return false;
    }
    size_t size = c->header.source_size;
    bool ok = which == SOURCE ? fwrite(c->source, 1, size, file) == size : write_metadata(file, c);
    return fclose(file) == 0 && ok;
}

bool gw_replay_save(const char *base, const gw_view *view, const usp_editor *editor, const gw_target *target, float u,
                    float v, usp_error *error) {
    capture c = {.u = u, .v = v};
    if (!base || !*base) {
        return fail(error, "Missing replay destination.");
    }
    if (!prepare(&c, view, editor, target, error)) {
        return false;
    }
    static const char *const suffix[] = {[SOURCE] = ".ush", [METADATA] = ".replay.json", [FRAME] = ".replay"};
    char paths[FRAME + 1][PATH_MAX];
    int created = 0;
    for (int i = SOURCE; i <= FRAME; i++) {
        int n = snprintf(paths[i], sizeof paths[i], "%s%s", base, suffix[i]);
        int fd =
            n > 0 && (size_t)n < sizeof paths[i] ? open(paths[i], O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : -1;
        if (fd < 0) {
            break;
        }
        created++;
        if (!write_part(fd, (part)i, &c)) {
            break;
        }
        if (i == FRAME) {
            return true;
        }
    }
    while (created > 0) {
        unlink(paths[--created]);
    }
    return fail(error, "Cannot write replay. Check available space and choose an unused name.");
}
