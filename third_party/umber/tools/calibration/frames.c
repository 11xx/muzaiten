#define _POSIX_C_SOURCE 200809L

#include "autopsy.h"
#include "text.h"
#include "umber.h"
#include "umber_vulkan.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The placement counter alone cannot distinguish a plan hit from row reuse. */
static uint32_t placements, replays;
void __real_umber_text_reuse_frame(umber_text *, uint16_t, uint32_t, uint32_t);
void __wrap_umber_text_reuse_frame(umber_text *, uint16_t, uint32_t, uint32_t);
void __wrap_umber_text_reuse_frame(umber_text *t, uint16_t mask, uint32_t glyphs, uint32_t runs) {
    ++replays;
    __real_umber_text_reuse_frame(t, mask, glyphs, runs);
}

#define PLACE_ARGS                                                                                                     \
    umber_text *t, const char *s, uint32_t n, float size, int w, uint32_t family, const float box[4],                  \
        const float clip[4], bool edge, umber_placed **out, int *capacity, float *right
int __real_umber_text_place(PLACE_ARGS);
int __wrap_umber_text_place(PLACE_ARGS);
int __wrap_umber_text_place(PLACE_ARGS) {
    ++placements;
    return __real_umber_text_place(t, s, n, size, w, family, box, clip, edge, out, capacity, right);
}
#undef PLACE_ARGS

enum { WIDTH = 960, HEIGHT = 540, ROWS = 30, WARM = 8, SAMPLES = 48, ROUNDS = 4 };
static umber_record rec;
static char labels[ROWS][64];
static umber_command cmds[ROWS + 1];

static void fail(const char *why) {
    fprintf(stderr, "calibration failed: %s\n", why ? why : "missing record");
    exit(1);
}

static uint64_t now_ns(void) {
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp))
        fail("clock");
    return (uint64_t)stamp.tv_sec * UINT64_C(1000000000) + (uint64_t)stamp.tv_nsec;
}

static umber_frame scene(void) {
    for (int i = 0; i < ROWS; ++i) {
        cmds[i] = (umber_command){.kind = UMBER_TEXT,
                                  .element = (uint32_t)i + 1,
                                  .x = 12,
                                  .y = 6 + (float)i * 17,
                                  .w = 904,
                                  .h = 17,
                                  .colour = 0xfff3eadeu,
                                  .p = {13, 400, 0},
                                  .text = labels[i],
                                  .length = (uint32_t)strlen(labels[i])};
    }
    cmds[ROWS] = (umber_command){.kind = UMBER_FILL, .x = 0, .y = 0, .w = 1, .h = 1, .colour = 0xff00ffffu};
    return (umber_frame){.commands = cmds, .count = ROWS + 1, .clear = 0xff212121u};
}

typedef struct arm {
    const char *name;
    uint32_t record;
    uint64_t injected;
} arm;

static const arm controls[] = {
    {"same", 0, 0},
    {"delay", 0, 200000},
    {"diagnostics", UMBER_RECORD_DIAGNOSTICS, 0},
    {"autopsy", UMBER_RECORD_ELEMENTS | UMBER_RECORD_PASSES | UMBER_RECORD_LENSES | UMBER_RECORD_KINDS, 0},
};

typedef struct sample {
    uint64_t begin, build, delay, draw, finish, gpu, span[UMBER_SPANS];
    uint32_t recorded, placement, replay, glyphs;
} sample;

static sample observe(umber *g, umber_target *target, const arm *a) {
    placements = replays = 0;
    uint64_t t0 = now_ns();
    umber_frame f = scene();
    uint64_t t1 = now_ns();
    while (a->injected && now_ns() - t1 < a->injected) {
    }
    uint64_t t2 = now_ns();
    if (!umber_draw(g, target, &f, &rec))
        fail(umber_error(g));
    uint64_t t3 = now_ns();
    if (!umber_finish(g, &rec))
        fail(umber_error(g));
    uint64_t t4 = now_ns();
    if (!(rec.flags & UMBER_RECORD_GPU_TIMED) || rec.gpu_ns == 0 || rec.recorded != a->record ||
        rec.flags & (UMBER_RECORD_SKIPPED | UMBER_RECORD_STALE | UMBER_RECORD_BUSY | UMBER_RECORD_OUT_OF_DATE) ||
        rec.recovered_cpu || rec.recovered_devices || rec.recovered_memory || rec.recovered_surfaces ||
        !rec.glyphs_drawn)
        fail("unusable frame");
    sample row = {.begin = t0,
                  .build = t1 - t0,
                  .delay = t2 - t1,
                  .draw = t3 - t2,
                  .finish = t4 - t3,
                  .gpu = rec.gpu_ns,
                  .recorded = rec.recorded,
                  .placement = placements,
                  .replay = replays,
                  .glyphs = rec.glyphs_drawn};
    memcpy(row.span, rec.cpu_ns, sizeof row.span);
    umber_forget_record(g, &rec);
    return row;
}

int main(int argc, char **argv) {
    if (argc != 4 || (strcmp(argv[3], "cpu") && strcmp(argv[3], "gpu")))
        fail("usage: frames FONT CAPTURE.umbf cpu|gpu");
    char why[512] = {0};
    umber_face face = {.path = argv[1], .weight = 400};
    for (int i = 0; i < ROWS; ++i)
        snprintf(labels[i], sizeof labels[i], "%03d   Frame timing   One One   Library   12:04", i);
    umber_frame f = scene();
    umber_capture cap = {
        .width = WIDTH, .height = HEIGHT, .faces = &face, .face_count = 1, .frames = &f, .frame_count = 1};
    if (!umber_capture_write(argv[2], &cap, why, sizeof why))
        fail(why);
    umber_vulkan_options opts = {.frames_in_flight = 1, .cpu = !strcmp(argv[3], "cpu"), .cpu_retry = false};
    umber_backend *b = umber_vulkan_open(&opts, why, sizeof why);
    if (!b)
        fail(why);
    fprintf(stderr, "%s\n", umber_vulkan_describe(b));
    umber *g = umber_open(b, &face, 1, why, sizeof why);
    if (!g)
        fail(why);
    umber_target *t = umber_offscreen_target(b, WIDTH, HEIGHT, why, sizeof why);
    if (!t)
        fail(why);
    puts("case\tround\torder\tarm\tindex\tphase\tstart_ns\tbuild_ns\tinjected_ns\tdraw_ns\tfinish_ns\tgpu_"
         "ns\tflags\tplacements\tplan_reuse\tglyphs\tintake_ns\tbatch_ns\tupload_ns\trecord_ns\tsubmit_ns\tpresent_"
         "ns\twait_ns");
    for (int round = 0; round < ROUNDS; round++) {
        for (unsigned i = 0; i < sizeof controls / sizeof *controls; i++) {
            unsigned k = (round & 1) ? (unsigned)(sizeof controls / sizeof *controls) - 1 - i : i;
            for (int order = 0; order < 2; order++) {
                bool variant = (order ^ ((round + (int)k) & 1)) != 0;
                const arm *a = variant ? &controls[k] : &controls[0];
                umber_recording(g, a->record);
                sample rows[1 + WARM + SAMPLES];
                for (int j = 0; j < 1 + WARM + SAMPLES; ++j)
                    rows[j] = observe(g, t, a);
                for (int j = 0; j < 1 + WARM + SAMPLES; ++j) {
                    const sample *s = &rows[j];
                    printf("%s\t%d\t%d\t%c\t%d\t%s\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64
                           "\t%" PRIu64 "\t%u\t%u\t%u\t%u",
                           controls[k].name, round, order, variant ? 'B' : 'A', j,
                           j == 0      ? "first"
                           : j <= WARM ? "warmup"
                                       : "steady",
                           s->begin, s->build, s->delay, s->draw, s->finish, s->gpu, s->recorded, s->placement,
                           s->replay, s->glyphs);
                    for (int l = 0; l < UMBER_SPANS; ++l)
                        printf("\t%" PRIu64, s->span[l]);
                    putchar('\n');
                }
            }
        }
    }
    umber_target_close(t);
    umber_close(g);
    umber_backend_close(b);
    return fflush(stdout) || ferror(stdout) ? 1 : 0;
}
