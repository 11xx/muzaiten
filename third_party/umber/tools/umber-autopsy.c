/* Standalone CLI for umber autopsy: run, compare, diff and synth .umbf captures. */
#include "autopsy.h"
#include "umber.h"
#include "umber_vulkan.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RGBA(r, g, b, a) ((uint32_t)(r) | (uint32_t)(g) << 8 | (uint32_t)(b) << 16 | (uint32_t)(a) << 24)

enum {
    MAX_FILTER_IDS = 128,
    MAX_PROFILES = 8,
    MAX_GLASSES = 3,
    MAX_OPTIMIZERS = 8,
    MAX_COMPARE_SLOTS = MAX_PROFILES * MAX_GLASSES,
};

typedef struct opt_spec {
    char name[48];
    uint32_t disable_mask;
} opt_spec;

typedef struct compare_owner {
    umber_backend *backend;
    umber *core;
    umber_target *target;
    char label[64];
} compare_owner;

typedef struct profile_spec {
    char name[32];
    uint32_t compat_flags;
} profile_spec;

typedef struct cli_opts {
    uint32_t rounds;
    uint32_t warmup;
    bool warmup_set;
    uint64_t seed;
    uint32_t top_elements;
    bool all_elements;
    bool no_elements;
    bool no_primitives;
    umber_glass glass;
    bool glass_set;
    uint32_t material_ablation;
    uint32_t optimizer_disable;
    bool verify_pixels;
    bool verify_pixels_set;
    profile_spec profile;
    bool profile_set;
    bool compat_set;
    uint32_t compat_flags;
    bool cpu;
    bool cpu_lenses;
    bool validation;
    uint32_t without_kinds;
    uint32_t only_kinds;
    uint32_t without_elems[MAX_FILTER_IDS];
    uint32_t without_elem_count;
    uint32_t only_elems[MAX_FILTER_IDS];
    uint32_t only_elem_count;
    const char *json_out;
    const char *gpu_clock_path;
    bool sequential;
    profile_spec profiles[MAX_PROFILES];
    uint32_t profile_count;
    umber_glass glasses[MAX_GLASSES];
    uint32_t glass_count;
    opt_spec optimizers[MAX_OPTIMIZERS];
    uint32_t opt_count;
} cli_opts;

static void print_usage(FILE *fp) {
    fprintf(fp,
            "usage:\n"
            "  umber-autopsy run [options] CAPTURE.umbf\n"
            "  umber-autopsy compare [options] CAPTURE.umbf\n"
            "  umber-autopsy diff BASE.json CANDIDATE.json [--json OUT.json]\n"
            "  umber-autopsy synth OUT.umbf [--width W --height H --font FONT.ttf --frames N --with-materials]\n"
            "\noptions (run / compare):\n"
            "  --rounds N                 measurement rounds (default 7)\n"
            "  --warmup N                 warmup iterations (default 3; 0 disables)\n"
            "  --seed U64                 deterministic PRNG seed\n"
            "  --top-elements N           top tagged elements to ablate (default 16; 0 = all)\n"
            "  --no-elements              skip element ablations\n"
            "  --no-primitives            skip primitive-kind ablations\n"
            "  --no-specular              material ablation: zero studio_gain and set ior = 1.0\n"
            "  --no-dome                  material ablation: zero bulge\n"
            "  --no-rim-light             material ablation: zero rim light width and colours\n"
            "  --force-fallback           material ablation: force glass fallback mode\n"
            "  --no-batch                 optimizer ablation: disable cross-pipeline batching\n"
            "  --no-occlusion             optimizer ablation: disable occlusion culling/splitting\n"
            "  --no-coalesce              optimizer ablation: disable lens backdrop coalescing\n"
            "  --no-material-compact      optimizer ablation: disable GPU material row compaction\n"
            "  --verify-pixels            verify rendered pixels match full optimization\n"
            "  --no-verify-pixels         skip automatic pixel verification on optimizer ablation\n"
            "  --glass full|reduced|fallback  (run only)\n"
            "  --profile vk13|vk11|custom Vulkan capability profile (run only)\n"
            "  --compat-flags MASK        override Vulkan compat flags (decimal or 0xHEX)\n"
            "  --profiles P1,P2,...       compare profiles (compare only, e.g. vk13,vk11)\n"
            "  --glasses G1,G2,...        compare glass tiers (compare only, e.g. full,reduced,fallback)\n"
            "  --optimizers O1,O2,...     compare optimizer configs (compare only, e.g. all,no-batch,no-occlusion)\n"
            "  --cpu                      require a CPU Vulkan device\n"
            "  --cpu-lenses               enable glass on CPU Vulkan devices\n"
            "  --validation               enable Khronos validation layer\n"
            "  --without prim=KIND|element=ID  exclude primitive kind or element (repeatable)\n"
            "  --only prim=KIND|element=ID     include only primitive kind or element (repeatable)\n"
            "  --gpu-clock-path PATH      read GPU frequency from PATH instead of sysfs auto-detect\n"
            "  --sequential               run compare profiles sequentially instead of interleaved\n"
            "  --json OUT.json            write JSON report ('-' for stdout)\n");
}

static bool parse_u64(const char *s, uint64_t *out) {
    if (s == NULL || s[0] == '\0' || s[0] == '-' || s[0] == '+' || isspace((unsigned char)s[0])) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static bool parse_u64_opt(int argc, char **argv, int *i, const char *opt, uint64_t lo, uint64_t hi, uint64_t *out) {
    if (*i + 1 >= argc) {
        fprintf(stderr, "error: %s requires a value\n", opt);
        return false;
    }
    uint64_t v = 0;
    if (!parse_u64(argv[++(*i)], &v) || v < lo || v > hi) {
        fprintf(stderr, "error: invalid value '%s' for %s\n", argv[*i], opt);
        return false;
    }
    *out = v;
    return true;
}

static bool flush_stdout_ok(void) {
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "error: write to stdout failed\n");
        return false;
    }
    return true;
}

static bool parse_profile_token(const char *tok, profile_spec *out) {
    memset(out, 0, sizeof *out);
    if (strcmp(tok, "vk13") == 0) {
        snprintf(out->name, sizeof out->name, "vk13");
        out->compat_flags = 0;
        return true;
    }
    if (strcmp(tok, "vk11") == 0) {
        snprintf(out->name, sizeof out->name, "vk11");
        out->compat_flags = UMBER_VULKAN_COMPAT_VK11;
        return true;
    }
    if (strcmp(tok, "custom") == 0) {
        snprintf(out->name, sizeof out->name, "custom");
        out->compat_flags = 0;
        return true;
    }
    uint64_t mask = 0;
    if (parse_u64(tok, &mask) && mask <= UMBER_VULKAN_COMPAT_VK11) {
        snprintf(out->name, sizeof out->name, "compat-0x%x", (unsigned)mask);
        out->compat_flags = (uint32_t)mask;
        return true;
    }
    return false;
}

static bool parse_filter_arg(const char *arg, bool only, cli_opts *o) {
    if (strncmp(arg, "prim=", 5) == 0) {
        uint16_t k = 0;
        if (!umber_autopsy_parse_kind(arg + 5, &k)) {
            fprintf(stderr, "error: unknown primitive kind '%s'\n", arg + 5);
            return false;
        }
        if (only) {
            o->only_kinds |= 1u << k;
        } else {
            o->without_kinds |= 1u << k;
        }
        return true;
    }
    if (strncmp(arg, "element=", 8) == 0) {
        uint64_t id = 0;
        if (!parse_u64(arg + 8, &id) || id > UINT32_MAX) {
            fprintf(stderr, "error: invalid element id '%s'\n", arg + 8);
            return false;
        }
        uint32_t *arr = only ? o->only_elems : o->without_elems;
        uint32_t *cnt = only ? &o->only_elem_count : &o->without_elem_count;
        if (*cnt >= MAX_FILTER_IDS) {
            fprintf(stderr, "error: too many element filters (max %d)\n", MAX_FILTER_IDS);
            return false;
        }
        arr[(*cnt)++] = (uint32_t)id;
        return true;
    }
    fprintf(stderr, "error: filter must be prim=KIND or element=ID (got '%s')\n", arg);
    return false;
}

static bool parse_csv_profiles(const char *csv, cli_opts *o) {
    const char *p = csv;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        char tok[32];
        if (len == 0 || len >= sizeof tok || o->profile_count >= MAX_PROFILES) {
            return false;
        }
        memcpy(tok, p, len);
        tok[len] = '\0';
        if (!parse_profile_token(tok, &o->profiles[o->profile_count])) {
            return false;
        }
        o->profile_count++;
        p = comma != NULL ? comma + 1 : p + len;
    }
    return o->profile_count > 0;
}

static bool parse_csv_glasses(const char *csv, cli_opts *o) {
    const char *p = csv;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        char tok[32];
        if (len == 0 || len >= sizeof tok || o->glass_count >= MAX_GLASSES) {
            return false;
        }
        memcpy(tok, p, len);
        tok[len] = '\0';
        if (!umber_autopsy_parse_glass(tok, &o->glasses[o->glass_count])) {
            return false;
        }
        o->glass_count++;
        p = comma != NULL ? comma + 1 : p + len;
    }
    return o->glass_count > 0;
}

static void format_optimizer_label(uint32_t mask, char out[48]) {
    uint32_t all_dis =
        UMBER_OPT_NO_BATCH | UMBER_OPT_NO_OCCLUSION | UMBER_OPT_NO_COALESCE | UMBER_OPT_NO_MATERIAL_COMPACT;
    if (mask == 0u) {
        snprintf(out, 48, "all");
        return;
    }
    if ((mask & all_dis) == all_dis) {
        snprintf(out, 48, "none");
        return;
    }
    static const struct {
        uint32_t bit;
        const char *name;
    } PARTS[] = {
        {UMBER_OPT_NO_BATCH, "no-batch"},
        {UMBER_OPT_NO_OCCLUSION, "no-occlusion"},
        {UMBER_OPT_NO_COALESCE, "no-coalesce"},
        {UMBER_OPT_NO_MATERIAL_COMPACT, "no-material-compact"},
    };
    size_t pos = 0;
    out[0] = '\0';
    for (size_t i = 0; i < sizeof PARTS / sizeof *PARTS; i++) {
        if ((mask & PARTS[i].bit) != 0u) {
            int w = snprintf(out + pos, 48 - pos, "%s%s", pos > 0 ? "+" : "", PARTS[i].name);
            if (w > 0 && pos + (size_t)w < 48) {
                pos += (size_t)w;
            }
        }
    }
}

static bool parse_csv_optimizers(const char *csv, cli_opts *o) {
    const char *p = csv;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        char tok[48];
        if (len == 0 || len >= sizeof tok || o->opt_count >= MAX_OPTIMIZERS) {
            return false;
        }
        memcpy(tok, p, len);
        tok[len] = '\0';
        uint32_t mask = 0u;
        if (!umber_autopsy_parse_optimizer(tok, &mask)) {
            return false;
        }
        o->optimizers[o->opt_count].disable_mask = mask;
        snprintf(o->optimizers[o->opt_count].name, sizeof o->optimizers[o->opt_count].name, "%s", tok);
        o->opt_count++;
        p = comma != NULL ? comma + 1 : p + len;
    }
    return o->opt_count > 0;
}

static bool parse_optimizer_ablation_flag(const char *a, cli_opts *o) {
    if (strcmp(a, "--no-batch") == 0) {
        o->optimizer_disable |= UMBER_OPT_NO_BATCH;
        return true;
    }
    if (strcmp(a, "--no-occlusion") == 0) {
        o->optimizer_disable |= UMBER_OPT_NO_OCCLUSION;
        return true;
    }
    if (strcmp(a, "--no-coalesce") == 0) {
        o->optimizer_disable |= UMBER_OPT_NO_COALESCE;
        return true;
    }
    if (strcmp(a, "--no-material-compact") == 0) {
        o->optimizer_disable |= UMBER_OPT_NO_MATERIAL_COMPACT;
        return true;
    }
    if (strcmp(a, "--verify-pixels") == 0) {
        o->verify_pixels = true;
        o->verify_pixels_set = true;
        return true;
    }
    if (strcmp(a, "--no-verify-pixels") == 0) {
        o->verify_pixels = false;
        o->verify_pixels_set = true;
        return true;
    }
    return false;
}

static bool parse_material_ablation_flag(const char *a, uint32_t *mask) {
    if (strcmp(a, "--no-specular") == 0) {
        *mask |= UMBER_ABLATE_NO_SPECULAR;
        return true;
    }
    if (strcmp(a, "--no-dome") == 0) {
        *mask |= UMBER_ABLATE_NO_DOME;
        return true;
    }
    if (strcmp(a, "--no-rim-light") == 0) {
        *mask |= UMBER_ABLATE_NO_RIM_LIGHT;
        return true;
    }
    if (strcmp(a, "--force-fallback") == 0) {
        *mask |= UMBER_ABLATE_FORCE_FALLBACK;
        return true;
    }
    return false;
}

static int parse_compare_csv_opt(int argc, char **argv, int *i, cli_opts *o) {
    const char *a = argv[*i];
    if (strcmp(a, "--profiles") == 0) {
        if (*i + 1 >= argc || !parse_csv_profiles(argv[++(*i)], o)) {
            fprintf(stderr, "error: invalid or missing --profiles value\n");
            return -1;
        }
        return 1;
    }
    if (strcmp(a, "--glasses") == 0) {
        if (*i + 1 >= argc || !parse_csv_glasses(argv[++(*i)], o)) {
            fprintf(stderr, "error: invalid or missing --glasses value\n");
            return -1;
        }
        return 1;
    }
    if (strcmp(a, "--optimizers") == 0) {
        if (*i + 1 >= argc || !parse_csv_optimizers(argv[++(*i)], o)) {
            fprintf(stderr, "error: invalid or missing --optimizers value\n");
            return -1;
        }
        return 1;
    }
    return 0;
}

static bool parse_common_opt_item(int argc, char **argv, int *i, cli_opts *o, const char **pos_arg) {
    const char *a = argv[*i];
    uint64_t v = 0;
    if (parse_material_ablation_flag(a, &o->material_ablation) || parse_optimizer_ablation_flag(a, o)) {
        return true;
    }
    int csv = parse_compare_csv_opt(argc, argv, i, o);
    if (csv != 0) {
        return csv > 0;
    }
    if (strcmp(a, "--rounds") == 0) {
        if (!parse_u64_opt(argc, argv, i, a, 1, 10000, &v)) {
            return false;
        }
        o->rounds = (uint32_t)v;
    } else if (strcmp(a, "--warmup") == 0) {
        if (!parse_u64_opt(argc, argv, i, a, 0, 10000, &v)) {
            return false;
        }
        o->warmup = (uint32_t)v;
        o->warmup_set = true;
    } else if (strcmp(a, "--seed") == 0) {
        if (!parse_u64_opt(argc, argv, i, a, 0, UINT64_MAX, &v)) {
            return false;
        }
        o->seed = v;
    } else if (strcmp(a, "--top-elements") == 0) {
        if (!parse_u64_opt(argc, argv, i, a, 0, 65536, &v)) {
            return false;
        }
        o->top_elements = (uint32_t)v;
        o->all_elements = v == 0;
    } else if (strcmp(a, "--no-elements") == 0) {
        o->no_elements = true;
    } else if (strcmp(a, "--no-primitives") == 0) {
        o->no_primitives = true;
    } else if (strcmp(a, "--glass") == 0) {
        if (*i + 1 >= argc || !umber_autopsy_parse_glass(argv[++(*i)], &o->glass)) {
            fprintf(stderr, "error: invalid or missing --glass value\n");
            return false;
        }
        o->glass_set = true;
    } else if (strcmp(a, "--profile") == 0) {
        if (*i + 1 >= argc || !parse_profile_token(argv[++(*i)], &o->profile)) {
            fprintf(stderr, "error: invalid or missing --profile value\n");
            return false;
        }
        o->profile_set = true;
    } else if (strcmp(a, "--compat-flags") == 0) {
        if (!parse_u64_opt(argc, argv, i, a, 0, UMBER_VULKAN_COMPAT_VK11, &v)) {
            return false;
        }
        o->compat_flags = (uint32_t)v;
        o->compat_set = true;
    } else if (strcmp(a, "--cpu") == 0) {
        o->cpu = true;
    } else if (strcmp(a, "--cpu-lenses") == 0) {
        o->cpu_lenses = true;
    } else if (strcmp(a, "--validation") == 0) {
        o->validation = true;
    } else if (strcmp(a, "--without") == 0) {
        if (*i + 1 >= argc || !parse_filter_arg(argv[++(*i)], false, o)) {
            return false;
        }
    } else if (strcmp(a, "--only") == 0) {
        if (*i + 1 >= argc || !parse_filter_arg(argv[++(*i)], true, o)) {
            return false;
        }
    } else if (strcmp(a, "--gpu-clock-path") == 0) {
        if (*i + 1 >= argc) {
            fprintf(stderr, "error: --gpu-clock-path requires a file path\n");
            return false;
        }
        o->gpu_clock_path = argv[++(*i)];
    } else if (strcmp(a, "--sequential") == 0) {
        o->sequential = true;
    } else if (strcmp(a, "--json") == 0) {
        if (*i + 1 >= argc) {
            fprintf(stderr, "error: --json requires an output path\n");
            return false;
        }
        o->json_out = argv[++(*i)];
    } else if (a[0] != '-' && *pos_arg == NULL) {
        *pos_arg = a;
    } else {
        fprintf(stderr, "error: unrecognized or unexpected argument '%s'\n", a);
        return false;
    }
    return true;
}

static bool parse_common_opts(int argc, char **argv, int start, cli_opts *o, const char **pos_arg) {
    *pos_arg = NULL;
    snprintf(o->profile.name, sizeof o->profile.name, "vk13");
    for (int i = start; i < argc; i++) {
        if (!parse_common_opt_item(argc, argv, &i, o, pos_arg)) {
            return false;
        }
    }
    if (o->compat_set) {
        if (o->profile_set && strcmp(o->profile.name, "custom") != 0) {
            fprintf(stderr, "error: --compat-flags cannot be combined with fixed --profile '%s'\n", o->profile.name);
            return false;
        }
        o->profile.compat_flags = o->compat_flags;
        if (!o->profile_set) {
            snprintf(o->profile.name, sizeof o->profile.name, "custom");
        }
    }
    return *pos_arg != NULL;
}

static bool write_text_file(const char *path, const char *data, size_t len) {
    if (strcmp(path, "-") == 0) {
        bool ok = fwrite(data, 1, len, stdout) == len && fputc('\n', stdout) != EOF && flush_stdout_ok();
        return ok;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        fprintf(stderr, "error: open %s: %s\n", path, strerror(errno));
        return false;
    }
    bool wrote = fwrite(data, 1, len, fp) == len && fputc('\n', fp) != EOF;
    bool closed = fclose(fp) == 0;
    if (!wrote || !closed) {
        fprintf(stderr, "error: write %s failed\n", path);
        return false;
    }
    return true;
}

static double us(double ns) {
    return ns / 1000.0;
}

static void format_effective_profile(const char *req_name, const char *backend_desc, umber_glass glass, char out[64]) {
    const char *gname = umber_autopsy_glass_name(glass);
    if (strcmp(req_name, "vk13") == 0 && backend_desc != NULL) {
        bool dyn = strstr(backend_desc, "rendering=dynamic") != NULL;
        bool s2 = strstr(backend_desc, "sync=sync2") != NULL;
        bool bl = strstr(backend_desc, "textures=bindless") != NULL;
        bool pd = strstr(backend_desc, "lens_descriptors=push") != NULL;
        if (!dyn && !s2 && !bl && !pd) {
            snprintf(out, 64, "vk11(req:vk13)/%s", gname);
            return;
        }
        if (!(dyn && s2 && bl && pd)) {
            snprintf(out, 64, "vk-compat(req:vk13)/%s", gname);
            return;
        }
    }
    snprintf(out, 64, "%s/%s", req_name, gname);
}

static void format_slot_label(const char *req_name, const char *backend_desc, umber_glass glass, const opt_spec *opt,
                              bool show_opt, char out[64]) {
    char base[64];
    format_effective_profile(req_name, backend_desc, glass, base);
    if (opt != NULL && (show_opt || opt->disable_mask != 0u)) {
        snprintf(out, 64, "%.38s/%.24s", base, opt->name);
    } else {
        snprintf(out, 64, "%s", base);
    }
}

static void print_report_summary(const umber_autopsy_report *r) {
    double vp_px = (r->width > 0 && r->height > 0) ? (double)r->width * (double)r->height : 0.0;
    printf("umber-autopsy  profile=%s  glass=%s  viewport=%dx%d  frames=%u  rounds=%u  warmup=%u\n", r->profile,
           umber_autopsy_glass_name(r->glass), r->width, r->height, r->frame_count, r->rounds, r->warmup);
    if (r->backend[0] != '\0') {
        printf("backend: %s\n", r->backend);
    }
    if (r->optimizer_disable != 0u || r->optimizer_pixels_verified) {
        char opt_label[48];
        format_optimizer_label(r->optimizer_disable, opt_label);
        printf("optimizer: %s  pixels=%s\n", opt_label, r->optimizer_pixels_verified ? "verified" : "unverified");
    }
    printf("\nBaseline (per frame):\n");
    if (r->gpu_available) {
        printf("  full   GPU %8.1f us (p95 %7.1f  IQR %6.1f  MAD %6.1f)  CPU %7.1f us\n", us(r->full.gpu.p50_ns),
               us(r->full.gpu.p95_ns), us(r->full.gpu.iqr_ns), us(r->full.gpu.mad_ns), us(r->full.cpu.p50_ns));
        printf("  floor  GPU %8.1f us (p95 %7.1f  IQR %6.1f  MAD %6.1f)  CPU %7.1f us\n", us(r->floor.gpu.p50_ns),
               us(r->floor.gpu.p95_ns), us(r->floor.gpu.iqr_ns), us(r->floor.gpu.mad_ns), us(r->floor.cpu.p50_ns));
        printf("  scene  GPU %8.1f us                                      CPU %7.1f us\n", us(r->audit.scene_gpu_ns),
               us(r->audit.scene_cpu_ns));
    } else {
        printf("  full   GPU      n/a (timestamps unavailable)               CPU %7.1f us\n", us(r->full.cpu.p50_ns));
        printf("  floor  GPU      n/a                                        CPU %7.1f us\n", us(r->floor.cpu.p50_ns));
        printf("  scene  GPU      n/a                                        CPU %7.1f us\n",
               us(r->audit.scene_cpu_ns));
    }
    if (r->clock_available) {
        printf("  clock  GPU p50=%.1f MHz (min=%.1f  max=%.1f)", r->gpu_clock_p50_mhz, r->gpu_clock_min_mhz,
               r->gpu_clock_max_mhz);
        if (r->gpu_available) {
            if (r->scene_cycles_available) {
                printf("  full=%.1f kcyc  scene=%.1f kcyc", r->full_gpu_cycles / 1000.0, r->scene_gpu_cycles / 1000.0);
            } else {
                printf("  full=%.1f kcyc  scene=n/a", r->full_gpu_cycles / 1000.0);
            }
        }
        printf("%s\n", r->dvfs_drift ? "  [DVFS DRIFT WARNING]" : "");
    }
    printf("  counts cmds=%u inst=%u draws=%u pipe=%u desc=%u breaks=%u lenses=%u fb=%u px=%llu ", r->full.commands,
           r->full.instances, r->full.draws, r->full.pipeline_binds, r->full.descriptor_binds, r->full.pass_breaks,
           r->full.lenses, r->full.lens_fallbacks, (unsigned long long)r->full.total_pixels);
    if (r->full.viewport_pixels_available && vp_px > 0.0) {
        double overdraw = (double)r->full.viewport_total_pixels / vp_px;
        printf("vp_px=%llu (%.2fx vp-quad est) ", (unsigned long long)r->full.viewport_total_pixels, overdraw);
    } else if (r->full.viewport_pixels_available) {
        printf("vp_px=%llu (n/a) ", (unsigned long long)r->full.viewport_total_pixels);
    } else {
        printf("vp_px=n/a (n/a) ");
    }
    printf("up=%lluB", (unsigned long long)r->full.bytes_uploaded);
    if (r->full.material_bytes > 0) {
        printf(" (mat=%lluB)", (unsigned long long)r->full.material_bytes);
    }
    printf("\n");
    if (r->gpu_available) {
        printf("\nGPU Passes (p50 / p95 us):\n");
        for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
            if (r->full.passes[p].p50_ns > 0.0 || r->full.passes[p].max_ns > 0.0) {
                printf("  %-12s %8.1f / %8.1f us  (MAD %5.1f)\n", umber_autopsy_pass_name((umber_autopsy_pass_kind)p),
                       us(r->full.passes[p].p50_ns), us(r->full.passes[p].p95_ns), us(r->full.passes[p].mad_ns));
            }
        }
    }
    static const char *const SPANS[UMBER_SPANS] = {"intake", "batch", "upload", "record", "submit", "present", "wait"};
    printf("\nCPU Spans (p50 us):\n ");
    for (int s = 0; s < UMBER_SPANS; s++) {
        printf(" %s=%.1f", SPANS[s], us(r->full.cpu_spans[s].p50_ns));
    }
    printf("\n");
}

static void print_lens_breakdown(const umber_autopsy_report *r) {
    if (!r->gpu_available) {
        return;
    }
    const umber_autopsy_primitive *lp = NULL;
    for (uint32_t i = 0; i < r->primitive_count; i++) {
        if (r->primitives[i].kind == UMBER_LENS) {
            lp = &r->primitives[i];
            break;
        }
    }
    if (lp == NULL) {
        return;
    }
    double down = lp->pass_delta_gpu_ns[UMBER_AUTOPSY_PASS_LENS_DOWN];
    double bx = lp->pass_delta_gpu_ns[UMBER_AUTOPSY_PASS_LENS_BLUR_X];
    double by = lp->pass_delta_gpu_ns[UMBER_AUTOPSY_PASS_LENS_BLUR_Y];
    double blur_sum = down + bx + by;
    double main_d = lp->pass_delta_gpu_ns[UMBER_AUTOPSY_PASS_MAIN];
    const char *gname = umber_autopsy_glass_name(r->glass);
    if (r->frame_count == 1) {
        const char *scope = "";
        if (r->full.lenses == 0 && r->full.lens_fallbacks > 0) {
            scope = ", fallback-only";
        } else if (r->full.lenses > 0 && r->full.lens_fallbacks > 0) {
            scope = ", mixed";
        }
        printf("\nLens Leave-One-Out Ablation (1 frame, glass=%s, full lenses=%u, counted fallbacks=%u, break "
               "delta=%+d%s):\n",
               gname, r->full.lenses, r->full.lens_fallbacks, lp->pass_breaks_delta, scope);
    } else {
        printf("\nLens Leave-One-Out Ablation (%u frames, glass=%s, rounded per-frame: full lenses=%u, counted "
               "fallbacks=%u, break delta=%+d):\n",
               r->frame_count, gname, r->full.lenses, r->full.lens_fallbacks, lp->pass_breaks_delta);
    }
    printf("  Lens pass deltas     %8.1f us  (sum of 3 paired medians: down=%.1f  blur-x=%.1f  blur-y=%.1f)\n",
           us(blur_sum), us(down), us(bx), us(by));
    printf("  Main pass delta      %8.1f us  (break/composite attribution unavailable; removing lens and fallback "
           "block can change other draws)\n",
           us(main_d));
    printf("  Total ablation delta %8.1f us  (paired full-minus-without GPU median; pass medians need not sum to "
           "total)\n",
           us(lp->delta_gpu_ns));
}

static void print_primitive_row(const umber_autopsy_primitive *p, double vp_px, double scene_g, bool gpu_available) {
    char vcol[24] = "n/a", ovcol[24] = "n/a", kcol[24] = "n/a", ucol[24] = "n/a";
    if (p->viewport_pixels_available) {
        snprintf(vcol, sizeof vcol, "%llu", (unsigned long long)p->viewport_pixels);
        if (vp_px > 0.0) {
            snprintf(ovcol, sizeof ovcol, "%.2fx", (double)p->viewport_pixels / vp_px);
        }
        if (p->instances > 0) {
            snprintf(kcol, sizeof kcol, "%.1f", ((double)p->viewport_pixels / 1000.0) / (double)p->instances);
        }
        if (gpu_available && p->viewport_pixels > 0) {
            snprintf(ucol, sizeof ucol, "%.1f", us(p->delta_gpu_ns) / ((double)p->viewport_pixels / 1e6));
        }
    }
    if (gpu_available) {
        double pct = scene_g > 0.0 ? 100.0 * p->delta_gpu_ns / scene_g : 0.0;
        printf("  %-10s %6u %10llu %10s %6s %7s %10.1f %7.1f %6.1f%% %7s %10.1f %+6d\n",
               umber_autopsy_kind_name(p->kind), p->instances, (unsigned long long)p->pixels, vcol, ovcol, kcol,
               us(p->delta_gpu_ns), us(p->delta_gpu_mad_ns), pct, ucol, us(p->delta_cpu_ns), p->draws_delta);
    } else {
        printf("  %-10s %6u %10llu %10s %6s %7s %10s %7s %7s %7s %10.1f %+6d\n", umber_autopsy_kind_name(p->kind),
               p->instances, (unsigned long long)p->pixels, vcol, ovcol, kcol, "n/a", "n/a", "n/a", "n/a",
               us(p->delta_cpu_ns), p->draws_delta);
    }
}

static void print_report_ablations(const umber_autopsy_report *r, bool no_elements) {
    double scene_g = r->audit.scene_gpu_ns;
    double vp_px = (r->width > 0 && r->height > 0) ? (double)r->width * (double)r->height : 0.0;
    if (r->primitive_count > 0) {
        printf("\nPrimitive-Kind Leave-One-Out Ablation (ovdrw, kpx/i, us/Mpx: viewport-intersected quad-area "
               "estimate):\n");
        printf("  %-10s %6s %10s %10s %6s %7s %10s %7s %7s %7s %10s %6s\n", "kind", "inst", "pixels", "vp_px", "ovdrw",
               "kpx/i", "dGPU(us)", "MAD", "%scene", "us/Mpx", "dCPU(us)", "dDraw");
        for (uint32_t i = 0; i < r->primitive_count; i++) {
            print_primitive_row(&r->primitives[i], vp_px, scene_g, r->gpu_available);
        }
    }
    print_lens_breakdown(r);
    if (r->element_count > 0) {
        printf("\nElement Leave-One-Out Ablation (top %u%s):\n", r->element_count,
               r->elements_truncated ? ", overflow scanned" : "");
        printf("  %-6s %-18s %6s %10s %10s %7s %7s %10s\n", "id", "name", "inst", "pixels", "dGPU(us)", "MAD", "%scene",
               "dCPU(us)");
        for (uint32_t i = 0; i < r->element_count; i++) {
            const umber_autopsy_element *e = &r->elements[i];
            if (r->gpu_available) {
                double pct = scene_g > 0.0 ? 100.0 * e->delta_gpu_ns / scene_g : 0.0;
                printf("  #%-5u %-18.18s %6u %10llu %10.1f %7.1f %6.1f%% %10.1f\n", e->element,
                       e->name[0] != '\0' ? e->name : "-", e->instances, (unsigned long long)e->pixels,
                       us(e->delta_gpu_ns), us(e->delta_gpu_mad_ns), pct, us(e->delta_cpu_ns));
            } else {
                printf("  #%-5u %-18.18s %6u %10llu %10s %7s %7s %10.1f\n", e->element,
                       e->name[0] != '\0' ? e->name : "-", e->instances, (unsigned long long)e->pixels, "n/a", "n/a",
                       "n/a", us(e->delta_cpu_ns));
            }
        }
    } else if (!no_elements && !r->has_tagged_elements) {
        printf("\nElements: none (capture has 0 tagged elements; record with element owner IDs for per-widget "
               "attribution)\n");
    }
    if (!r->has_tagged_elements && r->element_count == 0) {
        printf("\nAudit: prim_gpu=%.1f%% prim_cpu=%.1f%% elem_gpu=n/a(untagged) elem_cpu=n/a(untagged) rel_mad=%.1f%% "
               "noisy=%s\n",
               100.0 * r->audit.prim_accounted_gpu, 100.0 * r->audit.prim_accounted_cpu,
               100.0 * (r->gpu_available ? r->audit.median_rel_mad_gpu : r->audit.median_rel_mad_cpu),
               r->audit.noisy ? "yes" : "no");
    } else {
        printf("\nAudit: prim_gpu=%.1f%% prim_cpu=%.1f%% elem_gpu=%.1f%% elem_cpu=%.1f%% rel_mad=%.1f%% noisy=%s\n",
               100.0 * r->audit.prim_accounted_gpu, 100.0 * r->audit.prim_accounted_cpu,
               100.0 * r->audit.elem_accounted_gpu, 100.0 * r->audit.elem_accounted_cpu,
               100.0 * (r->gpu_available ? r->audit.median_rel_mad_gpu : r->audit.median_rel_mad_cpu),
               r->audit.noisy ? "yes" : "no");
    }
}

static void print_diff_row(const char *label, const umber_autopsy_delta *d, bool in_base, bool in_cand, bool base_avail,
                           bool cand_avail) {
    char bcol[16], ccol[16];
    if (!in_base) {
        snprintf(bcol, sizeof bcol, "-");
    } else if (!base_avail) {
        snprintf(bcol, sizeof bcol, "n/a");
    } else {
        snprintf(bcol, sizeof bcol, "%.1f", us(d->base_ns));
    }
    if (!in_cand) {
        snprintf(ccol, sizeof ccol, "-");
    } else if (!cand_avail) {
        snprintf(ccol, sizeof ccol, "n/a");
    } else {
        snprintf(ccol, sizeof ccol, "%.1f", us(d->candidate_ns));
    }
    if (in_base && in_cand && base_avail && cand_avail) {
        if (d->has_pct) {
            printf("  %-18s %10s %10s %+10.1f %+8.1f%%\n", label, bcol, ccol, us(d->delta_ns), d->delta_pct);
        } else {
            printf("  %-18s %10s %10s %+10.1f %9s\n", label, bcol, ccol, us(d->delta_ns), "n/a");
        }
    } else if (in_base && !in_cand) {
        printf("  %-18s %10s %10s %10s %9s\n", label, bcol, ccol, "base-only", "-");
    } else if (!in_base && in_cand) {
        printf("  %-18s %10s %10s %10s %9s\n", label, bcol, ccol, "cand-only", "-");
    } else {
        printf("  %-18s %10s %10s %10s %9s\n", label, bcol, ccol, "n/a", "n/a");
    }
}

static void print_diff_table(const umber_autopsy_diff_report *d) {
    bool bg = d->base_gpu_available;
    bool cg = d->candidate_gpu_available;
    bool gpu = d->gpu_available;
    printf("Diff: %s -> %s\n", d->base_profile, d->candidate_profile);
    printf("  %-18s %10s %10s %10s %9s\n", "metric", "base(us)", "cand(us)", "delta(us)", "delta%");
    print_diff_row("full GPU", &d->full_gpu, true, true, bg, cg);
    print_diff_row("floor GPU", &d->floor_gpu, true, true, bg, cg);
    print_diff_row("scene GPU", &d->scene_gpu, true, true, bg, cg);
    print_diff_row("full CPU", &d->full_cpu, true, true, true, true);
    print_diff_row("floor CPU", &d->floor_cpu, true, true, true, true);
    print_diff_row("scene CPU", &d->scene_cpu, true, true, true, true);
    printf("  counts delta: draws=%+lld pipe=%+lld desc=%+lld breaks=%+lld\n", (long long)d->draws_delta,
           (long long)d->pipeline_binds_delta, (long long)d->descriptor_binds_delta, (long long)d->pass_breaks_delta);
    if (d->clock_available) {
        printf("  clock: %.1f -> %.1f MHz (%+.1f%%)%s\n", d->clock_base_mhz, d->clock_candidate_mhz, d->clock_drift_pct,
               d->dvfs_warning ? "  [DVFS WARNING]" : "");
        if (gpu && ((d->full_cycles_available && d->full_gpu_cycles.has_pct) ||
                    (d->scene_cycles_available && d->scene_gpu_cycles.has_pct))) {
            printf("  cycles (freq-norm): full=");
            if (d->full_cycles_available && d->full_gpu_cycles.has_pct) {
                printf("%+.1f%%", d->full_gpu_cycles.delta_pct);
            } else {
                printf("n/a");
            }
            printf("  scene=");
            if (d->scene_cycles_available && d->scene_gpu_cycles.has_pct) {
                printf("%+.1f%%\n", d->scene_gpu_cycles.delta_pct);
            } else {
                printf("n/a\n");
            }
        }
    }
    if (bg || cg) {
        printf("\nPasses:\n");
        for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
            if ((bg && d->passes[p].base_ns > 0.0) || (cg && d->passes[p].candidate_ns > 0.0)) {
                print_diff_row(umber_autopsy_pass_name((umber_autopsy_pass_kind)p), &d->passes[p], true, true, bg, cg);
            }
        }
    }
    static const char *const SPANS[UMBER_SPANS] = {"intake", "batch", "upload", "record", "submit", "present", "wait"};
    printf("\nCPU Spans:\n");
    for (int s = 0; s < UMBER_SPANS; s++) {
        if (d->cpu_spans[s].base_ns > 0.0 || d->cpu_spans[s].candidate_ns > 0.0) {
            print_diff_row(SPANS[s], &d->cpu_spans[s], true, true, true, true);
        }
    }
    if (d->primitive_count > 0) {
        printf("\nPrimitives (%s delta):\n", gpu ? "GPU" : "CPU");
        for (uint32_t i = 0; i < d->primitive_count; i++) {
            const umber_autopsy_prim_diff *pd = &d->primitives[i];
            print_diff_row(umber_autopsy_kind_name(pd->kind), gpu ? &pd->gpu : &pd->cpu, pd->in_base, pd->in_candidate,
                           true, true);
        }
    }
    if (d->element_count > 0) {
        printf("\nElements (%s delta):\n", gpu ? "GPU" : "CPU");
        for (uint32_t i = 0; i < d->element_count; i++) {
            const umber_autopsy_elem_diff *ed = &d->elements[i];
            char label[48];
            snprintf(label, sizeof label, "#%u %.18s", ed->element, ed->name);
            print_diff_row(label, gpu ? &ed->gpu : &ed->cpu, ed->in_base, ed->in_candidate, true, true);
        }
    }
}

static bool run_single_profile(const umber_capture *cap, const cli_opts *o, const profile_spec *prof, umber_glass glass,
                               const opt_spec *opt, bool show_opt, umber_autopsy_report *out) {
    char why[512] = "";
    umber_vulkan_options vopts = {
        .frames_in_flight = 2,
        .validation = o->validation,
        .cpu = o->cpu,
        .cpu_lenses = o->cpu_lenses,
        .compat_flags = prof->compat_flags,
    };
    umber_backend *b = umber_vulkan_open(&vopts, why, sizeof why);
    if (b == NULL) {
        fprintf(stderr, "error: umber_vulkan_open (%s): %s\n", prof->name, why);
        return false;
    }
    umber *g = umber_open(b, NULL, 0, why, sizeof why);
    umber_target *t = g != NULL ? umber_offscreen_target(b, cap->width, cap->height, why, sizeof why) : NULL;
    if (g == NULL || t == NULL) {
        fprintf(stderr, "error: core/target open: %s\n", why);
        if (t != NULL) {
            umber_target_close(t);
        }
        if (g != NULL) {
            umber_close(g);
        }
        umber_backend_close(b);
        return false;
    }
    const char *bdesc = umber_vulkan_describe(b);
    umber_glass eff_glass = (o->material_ablation & UMBER_ABLATE_FORCE_FALLBACK) != 0 ? UMBER_GLASS_FALLBACK : glass;
    uint32_t opt_mask = opt != NULL ? opt->disable_mask : 0u;
    bool verify_px = o->verify_pixels_set ? o->verify_pixels : (opt_mask != 0u);
    char label[64];
    format_slot_label(prof->name, bdesc, eff_glass, opt, show_opt, label);
    umber_autopsy_options aopts = {
        .rounds = o->rounds,
        .warmup = o->warmup,
        .warmup_disabled = o->warmup_set && o->warmup == 0,
        .top_elements = o->top_elements,
        .all_elements = o->all_elements,
        .no_primitives = o->no_primitives,
        .no_elements = o->no_elements,
        .seed = o->seed,
        .glass = glass,
        .material_ablation = o->material_ablation,
        .optimizer_disable = opt_mask,
        .verify_optimizer_pixels = verify_px,
        .filter =
            {
                .without_kinds = o->without_kinds,
                .only_kinds = o->only_kinds,
                .without_elements = o->without_elems,
                .without_element_count = o->without_elem_count,
                .only_elements = o->only_elems,
                .only_element_count = o->only_elem_count,
            },
        .profile_name = label,
        .backend_desc = bdesc,
        .gpu_clock_path = o->gpu_clock_path,
    };
    bool ok = umber_autopsy_run(g, t, cap, &aopts, out, why, sizeof why) == 1;
    if (!ok) {
        fprintf(stderr, "error: autopsy run (%s): %s\n", label, why);
    }
    umber_target_close(t);
    umber_close(g);
    uint32_t errs = 0, warns = 0;
    umber_vulkan_validation(b, &errs, &warns);
    umber_backend_close(b);
    if (o->validation && (errs > 0 || warns > 0)) {
        fprintf(stderr, "error: Vulkan validation reported %u errors, %u warnings\n", errs, warns);
        umber_autopsy_free(out);
        return false;
    }
    return ok;
}

static bool write_report_json(const char *path, const umber_autopsy_report *r) {
    size_t need = umber_autopsy_json(r, NULL, 0);
    char *buf = malloc(need + 1);
    if (buf == NULL) {
        fprintf(stderr, "error: out of memory formatting JSON\n");
        return false;
    }
    umber_autopsy_json(r, buf, need + 1);
    bool ok = write_text_file(path, buf, need);
    free(buf);
    return ok;
}

static int cmd_run(int argc, char **argv) {
    cli_opts o = {0};
    const char *path = NULL;
    if (!parse_common_opts(argc, argv, 2, &o, &path)) {
        print_usage(stderr);
        return 2;
    }
    if (o.profile_count > 0 || o.glass_count > 0 || o.opt_count > 0) {
        fprintf(stderr, "error: --profiles, --glasses and --optimizers are only valid with 'compare'\n");
        print_usage(stderr);
        return 2;
    }
    umber_capture cap = {0};
    char why[512] = "";
    if (!umber_capture_read(path, &cap, why, sizeof why)) {
        fprintf(stderr, "error: %s\n", why);
        return 1;
    }
    opt_spec run_opt = {.disable_mask = o.optimizer_disable};
    format_optimizer_label(o.optimizer_disable, run_opt.name);
    umber_autopsy_report rep = {0};
    bool ok = run_single_profile(&cap, &o, &o.profile, o.glass, &run_opt, false, &rep);
    umber_capture_free(&cap);
    if (!ok) {
        return 1;
    }
    if (o.json_out == NULL || strcmp(o.json_out, "-") != 0) {
        print_report_summary(&rep);
        print_report_ablations(&rep, o.no_elements);
        if (!flush_stdout_ok()) {
            umber_autopsy_free(&rep);
            return 1;
        }
    }
    if (o.json_out != NULL && !write_report_json(o.json_out, &rep)) {
        umber_autopsy_free(&rep);
        return 1;
    }
    umber_autopsy_free(&rep);
    return 0;
}

static bool write_compare_json(const char *path, const umber_autopsy_report *runs, uint32_t count,
                               const umber_autopsy_diff_report *diffs) {
    size_t total = 64;
    for (uint32_t i = 0; i < count; i++) {
        total += umber_autopsy_json(&runs[i], NULL, 0) + 2;
    }
    for (uint32_t i = 1; i < count; i++) {
        total += umber_autopsy_diff_json(&diffs[i - 1], NULL, 0) + 2;
    }
    char *buf = malloc(total + 1);
    if (buf == NULL) {
        return false;
    }
    size_t pos = (size_t)snprintf(buf, total + 1, "{\"format\":\"umber-autopsy-compare/2\",\"runs\":[");
    for (uint32_t i = 0; i < count; i++) {
        if (i > 0) {
            buf[pos++] = ',';
        }
        pos += umber_autopsy_json(&runs[i], buf + pos, total + 1 - pos);
    }
    pos += (size_t)snprintf(buf + pos, total + 1 - pos, "],\"diffs\":[");
    for (uint32_t i = 1; i < count; i++) {
        if (i > 1) {
            buf[pos++] = ',';
        }
        pos += umber_autopsy_diff_json(&diffs[i - 1], buf + pos, total + 1 - pos);
    }
    pos += (size_t)snprintf(buf + pos, total + 1 - pos, "]}");
    bool ok = write_text_file(path, buf, pos);
    free(buf);
    return ok;
}

static bool resolve_compare_matrix(cli_opts *o) {
    if (o->profile_set || o->glass_set) {
        fprintf(stderr, "error: --profile and --glass are only valid with 'run' (use --profiles / --glasses)\n");
        return false;
    }
    if (o->opt_count > 0 && o->optimizer_disable != 0u) {
        fprintf(stderr, "error: --no-batch/--no-occlusion/--no-coalesce/--no-material-compact cannot be combined "
                        "with --optimizers\n");
        return false;
    }
    if (o->profile_count == 0 && o->glass_count == 0 && o->opt_count == 0) {
        parse_csv_profiles(o->compat_set ? "vk13,custom" : "vk13,vk11", o);
    } else if (o->profile_count == 0) {
        o->profiles[0] = o->profile;
        o->profile_count = 1;
    }
    if (o->compat_set) {
        uint32_t applied = 0;
        for (uint32_t i = 0; i < o->profile_count; i++) {
            if (strcmp(o->profiles[i].name, "custom") == 0) {
                o->profiles[i].compat_flags = o->compat_flags;
                applied++;
            }
        }
        if (applied == 0) {
            fprintf(stderr, "error: --compat-flags requires a 'custom' profile in --profiles\n");
            return false;
        }
    }
    if (o->glass_count == 0) {
        o->glasses[0] = o->glass;
        o->glass_count = 1;
    }
    if (o->opt_count == 0) {
        o->optimizers[0].disable_mask = o->optimizer_disable;
        format_optimizer_label(o->optimizer_disable, o->optimizers[0].name);
        o->opt_count = 1;
    }
    if (o->profile_count * o->glass_count * o->opt_count > MAX_COMPARE_SLOTS) {
        fprintf(stderr, "error: compare matrix exceeds maximum of %d slots\n", MAX_COMPARE_SLOTS);
        return false;
    }
    return true;
}

static bool open_compare_owner(const umber_capture *cap, const cli_opts *o, const profile_spec *prof, umber_glass glass,
                               const opt_spec *opt, bool show_opt, compare_owner *owner, umber_autopsy_slot *slot) {
    char why[512] = "";
    umber_vulkan_options vopts = {
        .frames_in_flight = 2,
        .validation = o->validation,
        .cpu = o->cpu,
        .cpu_lenses = o->cpu_lenses,
        .compat_flags = prof->compat_flags,
    };
    owner->backend = umber_vulkan_open(&vopts, why, sizeof why);
    if (owner->backend == NULL) {
        fprintf(stderr, "error: umber_vulkan_open (%s/%s): %s\n", prof->name, umber_autopsy_glass_name(glass), why);
        return false;
    }
    owner->core = umber_open(owner->backend, NULL, 0, why, sizeof why);
    owner->target =
        owner->core != NULL ? umber_offscreen_target(owner->backend, cap->width, cap->height, why, sizeof why) : NULL;
    if (owner->core == NULL || owner->target == NULL) {
        fprintf(stderr, "error: core/target open (%s/%s): %s\n", prof->name, umber_autopsy_glass_name(glass), why);
        return false;
    }
    const char *bdesc = umber_vulkan_describe(owner->backend);
    umber_glass eff_glass = (o->material_ablation & UMBER_ABLATE_FORCE_FALLBACK) != 0 ? UMBER_GLASS_FALLBACK : glass;
    uint32_t opt_mask = opt != NULL ? opt->disable_mask : 0u;
    bool verify_px = o->verify_pixels_set ? o->verify_pixels : (opt_mask != 0u);
    format_slot_label(prof->name, bdesc, eff_glass, opt, show_opt, owner->label);
    *slot = (umber_autopsy_slot){
        .core = owner->core,
        .target = owner->target,
        .options =
            {
                .rounds = o->rounds,
                .warmup = o->warmup,
                .warmup_disabled = o->warmup_set && o->warmup == 0,
                .top_elements = o->top_elements,
                .all_elements = o->all_elements,
                .no_primitives = o->no_primitives,
                .no_elements = o->no_elements,
                .seed = o->seed,
                .glass = glass,
                .material_ablation = o->material_ablation,
                .optimizer_disable = opt_mask,
                .verify_optimizer_pixels = verify_px,
                .filter =
                    {
                        .without_kinds = o->without_kinds,
                        .only_kinds = o->only_kinds,
                        .without_elements = o->without_elems,
                        .without_element_count = o->without_elem_count,
                        .only_elements = o->only_elems,
                        .only_element_count = o->only_elem_count,
                    },
                .profile_name = owner->label,
                .backend_desc = bdesc,
                .gpu_clock_path = o->gpu_clock_path,
            },
    };
    return true;
}

static void close_compare_owners(compare_owner *owners, uint32_t count, bool check_validation, bool *ok) {
    for (uint32_t i = 0; i < count; i++) {
        if (owners[i].target != NULL) {
            umber_target_close(owners[i].target);
        }
        if (owners[i].core != NULL) {
            umber_close(owners[i].core);
        }
        if (owners[i].backend != NULL) {
            uint32_t errs = 0, warns = 0;
            umber_vulkan_validation(owners[i].backend, &errs, &warns);
            umber_backend_close(owners[i].backend);
            if (check_validation && (errs > 0 || warns > 0)) {
                fprintf(stderr, "error: Vulkan validation reported %u errors, %u warnings\n", errs, warns);
                *ok = false;
            }
        }
    }
}

static bool run_compare_interleaved(const umber_capture *cap, const cli_opts *o, umber_autopsy_report *runs,
                                    uint32_t *done_out) {
    uint32_t total = o->profile_count * o->glass_count * o->opt_count;
    bool show_opt = o->opt_count > 1;
    compare_owner owners[MAX_COMPARE_SLOTS] = {0};
    umber_autopsy_slot slots[MAX_COMPARE_SLOTS];
    char why[512] = "";
    bool ok = true;
    uint32_t idx = 0;
    for (uint32_t pi = 0; ok && pi < o->profile_count; pi++) {
        for (uint32_t gi = 0; ok && gi < o->glass_count; gi++) {
            for (uint32_t oi = 0; ok && oi < o->opt_count; oi++) {
                ok = open_compare_owner(cap, o, &o->profiles[pi], o->glasses[gi], &o->optimizers[oi], show_opt,
                                        &owners[idx], &slots[idx]);
                idx++;
            }
        }
    }
    if (ok) {
        ok = umber_autopsy_run_interleaved(slots, total, cap, runs, why, sizeof why) == 1;
        if (!ok) {
            fprintf(stderr, "error: interleaved autopsy run: %s\n", why);
        }
    }
    close_compare_owners(owners, total, o->validation, &ok);
    *done_out = ok ? total : 0;
    if (!ok) {
        for (uint32_t i = 0; i < total; i++) {
            umber_autopsy_free(&runs[i]);
        }
    }
    return ok;
}

static int cmd_compare(int argc, char **argv) {
    cli_opts o = {0};
    const char *path = NULL;
    if (!parse_common_opts(argc, argv, 2, &o, &path) || !resolve_compare_matrix(&o)) {
        print_usage(stderr);
        return 2;
    }
    umber_capture cap = {0};
    char why[512] = "";
    if (!umber_capture_read(path, &cap, why, sizeof why)) {
        fprintf(stderr, "error: %s\n", why);
        return 1;
    }
    uint32_t total = o.profile_count * o.glass_count * o.opt_count;
    bool show_opt = o.opt_count > 1;
    umber_autopsy_report *runs = calloc(total, sizeof *runs);
    umber_autopsy_diff_report *diffs = total > 1 ? calloc(total - 1, sizeof *diffs) : NULL;
    if (runs == NULL || (total > 1 && diffs == NULL)) {
        free(runs);
        free(diffs);
        umber_capture_free(&cap);
        return 1;
    }
    uint32_t done = 0;
    bool ok = true;
    if (o.sequential) {
        for (uint32_t pi = 0; ok && pi < o.profile_count; pi++) {
            for (uint32_t gi = 0; ok && gi < o.glass_count; gi++) {
                for (uint32_t oi = 0; ok && oi < o.opt_count; oi++) {
                    ok = run_single_profile(&cap, &o, &o.profiles[pi], o.glasses[gi], &o.optimizers[oi], show_opt,
                                            &runs[done]);
                    if (ok) {
                        done++;
                    }
                }
            }
        }
    } else {
        ok = run_compare_interleaved(&cap, &o, runs, &done);
    }
    umber_capture_free(&cap);
    for (uint32_t i = 1; ok && i < done; i++) {
        ok = umber_autopsy_diff(&runs[0], &runs[i], &diffs[i - 1], why, sizeof why) == 1;
    }
    if (ok && (o.json_out == NULL || strcmp(o.json_out, "-") != 0)) {
        printf("Comparison (%u profiles):\n", done);
        printf("  %-18s %9s %9s %9s %9s %6s %6s %6s\n", "profile", "fullGPU", "floorGPU", "sceneGPU", "fullCPU",
               "draws", "desc", "breaks");
        for (uint32_t i = 0; i < done; i++) {
            if (runs[i].gpu_available) {
                printf("  %-18s %9.1f %9.1f %9.1f %9.1f %6u %6u %6u\n", runs[i].profile, us(runs[i].full.gpu.p50_ns),
                       us(runs[i].floor.gpu.p50_ns), us(runs[i].audit.scene_gpu_ns), us(runs[i].full.cpu.p50_ns),
                       runs[i].full.draws, runs[i].full.descriptor_binds, runs[i].full.pass_breaks);
            } else {
                printf("  %-18s %9s %9s %9s %9.1f %6u %6u %6u\n", runs[i].profile, "n/a", "n/a", "n/a",
                       us(runs[i].full.cpu.p50_ns), runs[i].full.draws, runs[i].full.descriptor_binds,
                       runs[i].full.pass_breaks);
            }
        }
        for (uint32_t i = 1; i < done; i++) {
            printf("\n");
            print_diff_table(&diffs[i - 1]);
        }
        ok = flush_stdout_ok();
    }
    if (ok && o.json_out != NULL) {
        ok = write_compare_json(o.json_out, runs, done, diffs);
    }
    for (uint32_t i = 0; i < done; i++) {
        umber_autopsy_free(&runs[i]);
    }
    for (uint32_t i = 1; i < done; i++) {
        umber_autopsy_diff_free(&diffs[i - 1]);
    }
    free(runs);
    free(diffs);
    return ok ? 0 : 1;
}

static char *read_text_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "error: open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > (64l << 20)) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    char *buf = malloc((size_t)sz + 1);
    if (buf == NULL || (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz)) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    buf[sz] = '\0';
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static int cmd_diff(int argc, char **argv) {
    const char *base_path = NULL, *cand_path = NULL, *json_out = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --json requires an output path\n");
                return 2;
            }
            json_out = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "error: unrecognized option '%s'\n", argv[i]);
            return 2;
        } else if (base_path == NULL) {
            base_path = argv[i];
        } else if (cand_path == NULL) {
            cand_path = argv[i];
        } else {
            print_usage(stderr);
            return 2;
        }
    }
    if (base_path == NULL || cand_path == NULL) {
        print_usage(stderr);
        return 2;
    }
    size_t blen = 0, clen = 0;
    char *btxt = read_text_file(base_path, &blen);
    char *ctxt = btxt != NULL ? read_text_file(cand_path, &clen) : NULL;
    if (btxt == NULL || ctxt == NULL) {
        free(btxt);
        free(ctxt);
        return 1;
    }
    umber_autopsy_report base = {0}, cand = {0};
    umber_autopsy_diff_report diff = {0};
    char why[512] = "";
    bool ok = umber_autopsy_parse_json(btxt, blen, &base, why, sizeof why) &&
              umber_autopsy_parse_json(ctxt, clen, &cand, why, sizeof why) &&
              umber_autopsy_diff(&base, &cand, &diff, why, sizeof why);
    free(btxt);
    free(ctxt);
    if (!ok) {
        fprintf(stderr, "error: %s\n", why);
        umber_autopsy_free(&base);
        umber_autopsy_free(&cand);
        return 1;
    }
    if (json_out == NULL || strcmp(json_out, "-") != 0) {
        print_diff_table(&diff);
        ok = flush_stdout_ok();
    }
    if (ok && json_out != NULL) {
        size_t need = umber_autopsy_diff_json(&diff, NULL, 0);
        char *out = malloc(need + 1);
        if (out == NULL) {
            ok = false;
        } else {
            umber_autopsy_diff_json(&diff, out, need + 1);
            ok = write_text_file(json_out, out, need);
            free(out);
        }
    }
    umber_autopsy_diff_free(&diff);
    umber_autopsy_free(&base);
    umber_autopsy_free(&cand);
    return ok ? 0 : 1;
}

static void fill_synth_image(uint8_t *rgba, int side, uint32_t seed) {
    for (int y = 0; y < side; y++) {
        for (int x = 0; x < side; x++) {
            uint8_t *p = rgba + ((size_t)y * (size_t)side + (size_t)x) * 4;
            p[0] = (uint8_t)((x * 4 + seed * 53) & 0xffu);
            p[1] = (uint8_t)((y * 4 + seed * 97) & 0xffu);
            p[2] = (uint8_t)(((x ^ y) * 3 + seed * 29) & 0xffu);
            p[3] = 255;
        }
    }
}

static uint32_t add_synth_hero(umber_command *cmds, uint32_t n, float fw, float fh, bool has_font) {
    cmds[n++] = (umber_command){.kind = UMBER_GRADIENT,
                                .element = 1,
                                .w = fw,
                                .h = fh,
                                .colour = RGBA(24, 34, 62, 255),
                                .colour2 = RGBA(66, 36, 84, 255),
                                .p = {135.0f}};
    cmds[n++] = (umber_command){.kind = UMBER_SHADOW,
                                .element = 2,
                                .x = 24,
                                .y = 24,
                                .w = fw - 48,
                                .h = 120,
                                .radii = {18, 18, 18, 18},
                                .colour = RGBA(0, 0, 0, 140),
                                .p = {20.0f}};
    cmds[n++] = (umber_command){.kind = UMBER_FILL,
                                .element = 3,
                                .x = 24,
                                .y = 24,
                                .w = fw - 48,
                                .h = 120,
                                .radii = {18, 18, 18, 18},
                                .colour = RGBA(36, 46, 72, 235)};
    cmds[n++] = (umber_command){.kind = UMBER_BORDER,
                                .element = 3,
                                .x = 24,
                                .y = 24,
                                .w = fw - 48,
                                .h = 120,
                                .radii = {18, 18, 18, 18},
                                .colour = RGBA(255, 255, 255, 50),
                                .p = {1.5f}};
    if (has_font && fw > 56.0f) {
        const char *title = "Umber Autopsy Benchmark Scene";
        float tx = fw > 112.0f ? 48.0f : 8.0f;
        cmds[n++] = (umber_command){.kind = UMBER_TEXT,
                                    .element = 4,
                                    .x = tx,
                                    .y = 58,
                                    .w = fw - 2.0f * tx,
                                    .h = 44,
                                    .colour = RGBA(244, 248, 255, 255),
                                    .p = {26.0f, 700.0f, 0.0f},
                                    .length = (uint32_t)strlen(title),
                                    .text = title};
    }
    return n;
}

static uint32_t add_synth_rows(umber_command *cmds, uint32_t n, float fw, float scroll, bool has_font) {
    for (int i = 0; i < 6; i++) {
        float cy = 168.0f + (float)i * 96.0f - scroll;
        uint32_t el = (uint32_t)(10 + i);
        cmds[n++] = (umber_command){.kind = UMBER_SHADOW,
                                    .clip = 1,
                                    .element = el,
                                    .x = 28,
                                    .y = cy,
                                    .w = fw - 56,
                                    .h = 80,
                                    .radii = {14, 14, 14, 14},
                                    .colour = RGBA(0, 0, 0, 110),
                                    .p = {14.0f}};
        cmds[n++] = (umber_command){.kind = UMBER_FILL,
                                    .clip = 1,
                                    .element = el,
                                    .x = 28,
                                    .y = cy,
                                    .w = fw - 56,
                                    .h = 80,
                                    .radii = {14, 14, 14, 14},
                                    .colour = RGBA(44, 52, 74, 240)};
        cmds[n++] = (umber_command){.kind = UMBER_BORDER,
                                    .clip = 1,
                                    .element = el,
                                    .x = 28,
                                    .y = cy,
                                    .w = fw - 56,
                                    .h = 80,
                                    .radii = {14, 14, 14, 14},
                                    .colour = RGBA(180, 200, 240, 48),
                                    .p = {1.0f}};
        cmds[n++] = (umber_command){.kind = UMBER_IMAGE,
                                    .clip = 1,
                                    .element = el,
                                    .x = 42,
                                    .y = cy + 12,
                                    .w = 56,
                                    .h = 56,
                                    .radii = {10, 10, 10, 10},
                                    .colour = RGBA(255, 255, 255, 255),
                                    .ref = (uint32_t)(1 + (i % 4))};
        cmds[n++] = (umber_command){.kind = UMBER_ARC,
                                    .clip = 1,
                                    .element = el,
                                    .x = fw - 92,
                                    .y = cy + 20,
                                    .w = 40,
                                    .h = 40,
                                    .colour = RGBA(80, 220, 160, 255),
                                    .p = {5.0f, 0.0f, 0.72f}};
        if (has_font && fw > 232.0f) {
            const char *row = "Card item telemetry row 0123456789";
            cmds[n++] = (umber_command){.kind = UMBER_TEXT,
                                        .clip = 1,
                                        .element = el,
                                        .x = 114,
                                        .y = cy + 24,
                                        .w = fw - 224,
                                        .h = 32,
                                        .colour = RGBA(230, 236, 246, 255),
                                        .p = {16.0f, 400.0f, 0.0f},
                                        .length = (uint32_t)strlen(row),
                                        .text = row};
        }
    }
    return n;
}

static uint32_t add_synth_chrome(umber_command *cmds, umber_lens *lenses, uint32_t n, float fw, float fh) {
    cmds[n++] = (umber_command){
        .kind = UMBER_TURN, .element = 20, .x = fw - 160, .y = 180, .w = 96, .h = 96, .p = {12.0f}, .ref = 2};
    cmds[n++] = (umber_command){.kind = UMBER_IMAGE,
                                .element = 20,
                                .x = fw - 160,
                                .y = 180,
                                .w = 96,
                                .h = 96,
                                .radii = {12, 12, 12, 12},
                                .colour = RGBA(255, 255, 255, 255),
                                .ref = 1};
    cmds[n++] = (umber_command){.kind = UMBER_BORDER,
                                .element = 20,
                                .x = fw - 160,
                                .y = 180,
                                .w = 96,
                                .h = 96,
                                .radii = {12, 12, 12, 12},
                                .colour = RGBA(255, 255, 255, 160),
                                .p = {2.0f}};
    uint32_t bd = n;
    lenses[0] = (umber_lens){.deviation = 10.0f,
                             .reach = 10.0f,
                             .band = 18.0f,
                             .scatter = 2.0f,
                             .vivid = 0.2f,
                             .opacity = 1.0f,
                             .tint = {0.95f, 0.97f, 1.0f, 0.20f},
                             .backdrop = bd,
                             .fallbacks = 1};
    lenses[1] = (umber_lens){.deviation = 8.0f,
                             .reach = 8.0f,
                             .band = 14.0f,
                             .scatter = 1.5f,
                             .vivid = 0.15f,
                             .opacity = 1.0f,
                             .tint = {0.92f, 0.96f, 1.0f, 0.24f},
                             .backdrop = bd,
                             .fallbacks = 1};
    cmds[n++] = (umber_command){.kind = UMBER_LENS,
                                .element = 30,
                                .x = 24,
                                .y = fh - 84,
                                .w = fw - 48,
                                .h = 64,
                                .radii = {24, 24, 24, 24},
                                .ref = 0};
    cmds[n++] = (umber_command){.kind = UMBER_FILL,
                                .element = 30,
                                .x = 24,
                                .y = fh - 84,
                                .w = fw - 48,
                                .h = 64,
                                .radii = {24, 24, 24, 24},
                                .colour = RGBA(36, 44, 62, 220)};
    cmds[n++] = (umber_command){.kind = UMBER_LENS,
                                .element = 31,
                                .x = fw * 0.5f - 110,
                                .y = fh - 148,
                                .w = 220,
                                .h = 48,
                                .radii = {24, 24, 24, 24},
                                .ref = 1};
    cmds[n++] = (umber_command){.kind = UMBER_FILL,
                                .element = 31,
                                .x = fw * 0.5f - 110,
                                .y = fh - 148,
                                .w = 220,
                                .h = 48,
                                .radii = {24, 24, 24, 24},
                                .colour = RGBA(46, 54, 74, 220)};
    cmds[n++] = (umber_command){
        .kind = UMBER_PUNCH, .element = 40, .x = fw - 36, .y = 8, .w = 24, .h = 24, .radii = {12, 12, 12, 12}};
    return n;
}

static void init_synth_materials(umber_material mats[2]) {
    umber_material opaque = umber_default_material();
    memcpy(opaque.base_colour, (float[4]){0.22f, 0.28f, 0.42f, 0.96f}, sizeof opaque.base_colour);
    opaque.metallic = 0.75f;
    opaque.roughness = 0.24f;
    opaque.studio_gain = 1.15f;
    opaque.elevation = 6.0f;
    opaque.bulge = 0.35f;
    opaque.rim_light_width = 2.0f;
    opaque.rim_light_angle = 135.0f;
    opaque.rim_light_tail = 0.40f;
    memcpy(opaque.rim_light_colour, (float[4]){1.0f, 1.0f, 1.0f, 0.55f}, sizeof opaque.rim_light_colour);
    memcpy(opaque.rim_light_colour2, (float[4]){0.65f, 0.82f, 1.0f, 0.35f}, sizeof opaque.rim_light_colour2);

    umber_material glass = umber_default_material();
    memcpy(glass.base_colour, (float[4]){0.92f, 0.96f, 1.0f, 0.12f}, sizeof glass.base_colour);
    glass.roughness = 0.12f;
    glass.transmission = 0.92f;
    glass.frost = 8.0f;
    glass.frost_space = UMBER_FROST_EXACT;
    glass.refraction = 7.0f;
    glass.ior = 1.52f;
    glass.rim_band = 14.0f;
    glass.rim_curve = 0.60f;
    glass.edge_gain = 0.35f;
    glass.rim_scatter = 1.5f;
    glass.vivid = 0.18f;
    memcpy(glass.tint, (float[4]){0.93f, 0.97f, 1.0f, 0.22f}, sizeof glass.tint);
    glass.studio_gain = 1.0f;
    glass.elevation = 4.0f;
    glass.bulge = 0.40f;
    glass.rim_light_width = 1.5f;
    glass.rim_light_angle = 145.0f;
    glass.rim_light_tail = 0.50f;
    memcpy(glass.rim_light_colour, (float[4]){1.0f, 1.0f, 1.0f, 0.65f}, sizeof glass.rim_light_colour);
    memcpy(glass.rim_light_colour2, (float[4]){0.75f, 0.88f, 1.0f, 0.40f}, sizeof glass.rim_light_colour2);
    memcpy(glass.fallback_colour, (float[4]){0.16f, 0.22f, 0.34f, 0.88f}, sizeof glass.fallback_colour);
    glass.flags = UMBER_MATERIAL_FLAG_EXACT;

    mats[0] = opaque;
    mats[1] = glass;
}

static uint32_t add_synth_materials(umber_command *cmds, umber_material *mats, umber_material_placement *pls,
                                    uint32_t n, float fw, float fh) {
    init_synth_materials(mats);
    pls[0] = umber_default_placement(0);
    pls[0].flags = UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE;
    memcpy(pls[0].rim_light_colour, (float[4]){1.0f, 0.96f, 0.88f, 0.60f}, sizeof pls[0].rim_light_colour);
    memcpy(pls[0].rim_light_colour2, (float[4]){0.60f, 0.78f, 1.0f, 0.30f}, sizeof pls[0].rim_light_colour2);
    pls[0].rim_light_angle = 120.0f;

    float cw = fw > 160.0f ? 120.0f : fw * 0.40f;
    float ch = fh > 160.0f ? 48.0f : fh * 0.30f;
    cmds[n++] = (umber_command){
        .kind = UMBER_MATERIAL, .element = 50, .x = 12, .y = 12, .w = cw, .h = ch, .radii = {10, 10, 10, 10}, .ref = 0};

    pls[1] = umber_default_placement(1);
    pls[1].backdrop = n;
    pls[1].fallbacks = 1;
    pls[1].flags = UMBER_MATERIAL_FLAG_TINT_OVERRIDE | UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE;
    memcpy(pls[1].tint, (float[4]){0.90f, 0.95f, 1.0f, 0.26f}, sizeof pls[1].tint);
    memcpy(pls[1].rim_light_colour, (float[4]){1.0f, 1.0f, 1.0f, 0.70f}, sizeof pls[1].rim_light_colour);
    memcpy(pls[1].rim_light_colour2, (float[4]){0.70f, 0.85f, 1.0f, 0.42f}, sizeof pls[1].rim_light_colour2);
    pls[1].rim_light_angle = 150.0f;

    float gw = fw > 160.0f ? 140.0f : fw * 0.50f;
    float gh = fh > 160.0f ? 44.0f : fh * 0.35f;
    float gy = fh > 160.0f ? fh - 136.0f : fh * 0.50f;
    cmds[n++] = (umber_command){
        .kind = UMBER_MATERIAL, .element = 51, .x = 12, .y = gy, .w = gw, .h = gh, .radii = {12, 12, 12, 12}, .ref = 1};
    cmds[n++] = (umber_command){.kind = UMBER_FILL,
                                .element = 51,
                                .x = 12,
                                .y = gy,
                                .w = gw,
                                .h = gh,
                                .radii = {12, 12, 12, 12},
                                .colour = RGBA(36, 48, 72, 224)};
    return n;
}

static uint32_t build_synth_commands(umber_command *cmds, umber_lens *lenses, umber_material *mats,
                                     umber_material_placement *pls, int w, int h, float scroll, bool has_font,
                                     bool with_materials) {
    float fw = (float)w, fh = (float)h;
    uint32_t n = add_synth_hero(cmds, 0, fw, fh, has_font);
    n = add_synth_rows(cmds, n, fw, scroll, has_font);
    n = add_synth_chrome(cmds, lenses, n, fw, fh);
    if (with_materials) {
        n = add_synth_materials(cmds, mats, pls, n, fw, fh);
    }
    return n;
}

static bool parse_synth_opts(int argc, char **argv, const char **out_path, const char **font_path, int *width,
                             int *height, uint32_t *frame_count, bool *with_materials) {
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        uint64_t v = 0;
        if (strcmp(a, "--width") == 0) {
            if (!parse_u64_opt(argc, argv, &i, a, 64, 8192, &v)) {
                return false;
            }
            *width = (int)v;
        } else if (strcmp(a, "--height") == 0) {
            if (!parse_u64_opt(argc, argv, &i, a, 64, 8192, &v)) {
                return false;
            }
            *height = (int)v;
        } else if (strcmp(a, "--font") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --font requires a path\n");
                return false;
            }
            *font_path = argv[++i];
        } else if (strcmp(a, "--frames") == 0) {
            if (!parse_u64_opt(argc, argv, &i, a, 1, 120, &v)) {
                return false;
            }
            *frame_count = (uint32_t)v;
        } else if (strcmp(a, "--with-materials") == 0) {
            *with_materials = true;
        } else if (a[0] == '-') {
            fprintf(stderr, "error: unrecognized option '%s'\n", a);
            return false;
        } else if (*out_path == NULL) {
            *out_path = a;
        } else {
            fprintf(stderr, "error: unexpected argument '%s'\n", a);
            return false;
        }
    }
    return *out_path != NULL;
}

static int cmd_synth(int argc, char **argv) {
    const char *out_path = NULL;
    const char *font_path = NULL;
    int width = 1280, height = 800;
    uint32_t frame_count = 1;
    bool with_materials = false;
    if (!parse_synth_opts(argc, argv, &out_path, &font_path, &width, &height, &frame_count, &with_materials)) {
        print_usage(stderr);
        return 2;
    }
    enum { IMG_SIDE = 64, MAX_SYNTH_CMDS = 80 };
    uint8_t *pixels = malloc(4u * IMG_SIDE * IMG_SIDE * 4u);
    umber_frame *frames = calloc(frame_count, sizeof *frames);
    umber_command *all_cmds = calloc((size_t)frame_count * MAX_SYNTH_CMDS, sizeof *all_cmds);
    umber_lens *all_lenses = calloc((size_t)frame_count * 2, sizeof *all_lenses);
    umber_material *all_mats = with_materials ? calloc((size_t)frame_count * 2, sizeof *all_mats) : NULL;
    umber_material_placement *all_pls = with_materials ? calloc((size_t)frame_count * 2, sizeof *all_pls) : NULL;
    if (pixels == NULL || frames == NULL || all_cmds == NULL || all_lenses == NULL ||
        (with_materials && (all_mats == NULL || all_pls == NULL))) {
        free(pixels);
        free(frames);
        free(all_cmds);
        free(all_lenses);
        free(all_mats);
        free(all_pls);
        return 1;
    }
    umber_capture_image images[4];
    for (int i = 0; i < 4; i++) {
        uint8_t *buf = pixels + (size_t)i * IMG_SIDE * IMG_SIDE * 4;
        fill_synth_image(buf, IMG_SIDE, (uint32_t)(i + 1));
        images[i] = (umber_capture_image){.ref = (uint32_t)(i + 1), .width = IMG_SIDE, .height = IMG_SIDE, .rgba = buf};
    }
    int32_t clip[4] = {16, 156, width - 32, height - 252};
    if (clip[3] < 32) {
        clip[3] = height;
    }
    umber_studio studio = umber_default_studio();
    studio.shadow_alpha = 0.28f;
    studio.ambient_zenith[2] = 0.26f;
    for (uint32_t f = 0; f < frame_count; f++) {
        umber_command *cmds = all_cmds + (size_t)f * MAX_SYNTH_CMDS;
        umber_lens *lns = all_lenses + (size_t)f * 2;
        umber_material *mats = with_materials ? all_mats + (size_t)f * 2 : NULL;
        umber_material_placement *pls = with_materials ? all_pls + (size_t)f * 2 : NULL;
        uint32_t cnt = build_synth_commands(cmds, lns, mats, pls, width, height, (float)f * 12.0f, font_path != NULL,
                                            with_materials);
        frames[f] = (umber_frame){
            .commands = cmds,
            .count = cnt,
            .clips = clip,
            .clip_count = 1,
            .lenses = lns,
            .lens_count = 2,
            .clear = RGBA(14, 18, 28, 255),
            .materials = mats,
            .material_count = with_materials ? 2u : 0u,
            .placements = pls,
            .placement_count = with_materials ? 2u : 0u,
            .studio = with_materials ? &studio : NULL,
        };
    }
    static const umber_capture_name NAMES[] = {
        {1, "bg-gradient"}, {2, "hero-shadow"}, {3, "hero-card"},      {4, "hero-title"},
        {10, "row-0"},      {11, "row-1"},      {12, "row-2"},         {13, "row-3"},
        {14, "row-4"},      {15, "row-5"},      {20, "tilted-art"},    {30, "glass-nav"},
        {31, "glass-pill"}, {40, "punch-dot"},  {50, "material-card"}, {51, "material-glass"},
    };
    uint32_t name_count = (uint32_t)(sizeof NAMES / sizeof *NAMES) - (with_materials ? 0u : 2u);
    umber_face face = {.path = font_path, .weight = 400, .family = 0};
    umber_capture cap = {
        .width = width,
        .height = height,
        .faces = font_path != NULL ? &face : NULL,
        .face_count = font_path != NULL ? 1 : 0,
        .images = images,
        .image_count = 4,
        .names = NAMES,
        .name_count = name_count,
        .frames = frames,
        .frame_count = frame_count,
    };
    char why[512] = "";
    int ok = umber_capture_write(out_path, &cap, why, sizeof why);
    free(pixels);
    free(frames);
    free(all_cmds);
    free(all_lenses);
    free(all_mats);
    free(all_pls);
    if (!ok) {
        fprintf(stderr, "error: synth write %s: %s\n", out_path, why);
        return 1;
    }
    printf("wrote %s (%dx%d, %u frame%s%s%s)\n", out_path, width, height, frame_count, frame_count == 1 ? "" : "s",
           font_path != NULL ? ", with font" : "", with_materials ? ", with materials" : "");
    return flush_stdout_ok() ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        print_usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    if (strcmp(argv[1], "run") == 0) {
        return cmd_run(argc, argv);
    }
    if (strcmp(argv[1], "compare") == 0) {
        return cmd_compare(argc, argv);
    }
    if (strcmp(argv[1], "diff") == 0) {
        return cmd_diff(argc, argv);
    }
    if (strcmp(argv[1], "synth") == 0) {
        return cmd_synth(argc, argv);
    }
    fprintf(stderr, "error: unknown subcommand '%s'\n", argv[1]);
    print_usage(stderr);
    return 2;
}
