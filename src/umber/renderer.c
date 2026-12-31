#include "renderer.h"
#include "studio_bridge.h"
#if MUZAITEN_UMBER_DEV_TOOLS
#include "ui.h"
#endif

#include <SDL3/SDL_vulkan.h>
#if defined(MUZAITEN_HAVE_FONTCONFIG) && MUZAITEN_HAVE_FONTCONFIG
#include <fontconfig/fontconfig.h>
#endif
#include <dlfcn.h>
#if defined(MUZAITEN_HAVE_JXL) && MUZAITEN_HAVE_JXL
#include <jxl/encode.h>
#include <jxl/resizable_parallel_runner.h>
#endif
#include <png.h>
#include <pthread.h>
#include <umber-shell/host.h>
#if MUZAITEN_UMBER_DEV_TOOLS
#include <umber/autopsy.h>
#include <umber/inspector.h>
#endif
#include <umber/cpu.h>
#include <umber/gate.h>
#include <umber_vulkan.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

double mzt_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

void mzt_format_wall_ts(char out[24]) {
    if (out == NULL) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        snprintf(out, 24U, "00:00:00.000");
        return;
    }
    struct tm tmv;
    if (localtime_r(&ts.tv_sec, &tmv) == NULL) {
        snprintf(out, 24U, "00:00:00.000");
        return;
    }
    snprintf(out, 24U, "%02d:%02d:%02d.%03ld",
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000L);
}

static float optics_override(const char *name, float lo, float hi, float fallback) {
    const char *env = getenv(name);
    if (env == NULL) return fallback;
    char *end = NULL;
    errno = 0;
    float value = strtof(env, &end);
    if (end == env || errno == ERANGE || !isfinite(value) || value < lo || value > hi) return fallback;
    while (isspace((unsigned char)*end)) ++end;
    return *end == '\0' ? value : fallback;
}

static umber_text_optics resolve_text_optics(void) {
    return (umber_text_optics){
        .gamma = optics_override("MUZAITEN_TEXT_GAMMA", 1.0f, 3.0f, 1.6f),
        .contrast = optics_override("MUZAITEN_TEXT_CONTRAST", 0.0f, 1.0f, 0.35f),
    };
}

static void init_core_text(umber *core, umber_text_optics optics) {
    umber_set_text_optics(core, optics);
#if defined(UMBER_HAS_TEXT_QUARTER) && UMBER_HAS_TEXT_QUARTER
    umber_set_text_quarter(core, true);
#endif
}

static void init_cpu_text(umber_cpu *cpu, umber_text_optics optics) {
    umber_cpu_set_text_optics(cpu, optics);
#if defined(UMBER_CPU_HAS_TEXT_QUARTER) && UMBER_CPU_HAS_TEXT_QUARTER
    umber_cpu_set_text_quarter(cpu, true);
#endif
}

static ush_present_mode resolve_present_mode(void) {
    const char *pm = getenv("MUZAITEN_VK_PRESENT_MODE");
    if (pm != NULL && pm[0] != '\0') {
        if (strcasecmp(pm, "mailbox") == 0) return USH_PRESENT_MAILBOX;
        if (strcasecmp(pm, "fifo") == 0) return USH_PRESENT_FIFO;
    }
    const char *vsync = getenv("MUZAITEN_VK_VSYNC");
    if (vsync != NULL && strcmp(vsync, "0") == 0) {
        return USH_PRESENT_MAILBOX;
    }
    return USH_PRESENT_FIFO;
}

static bool resolve_governor_enabled(void) {
    const char *env = getenv("MUZAITEN_ADAPTIVE_GLASS");
    if (env == NULL || env[0] == '\0') return false;
    return strcmp(env, "1") == 0 || strcasecmp(env, "on") == 0 ||
           strcasecmp(env, "true") == 0 || strcasecmp(env, "yes") == 0;
}

static const char *glass_mode_label(int mode) {
    switch (mode) {
    case UMBER_GLASS_FULL:     return "full";
    case UMBER_GLASS_REDUCED:  return "reduced";
    case UMBER_GLASS_FALLBACK: return "fallback";
    default:                   return "unknown";
    }
}

static bool file_exists(const char *path) {
    return path != NULL && path[0] != '\0' && access(path, R_OK) == 0;
}

static const char *first_existing(const char *const *paths, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (file_exists(paths[i])) return paths[i];
    }
    return NULL;
}

static void mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0U || len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1U);
    for (size_t i = 1U; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void resolve_cache_dir(const mzt_paths *paths, char *out, size_t cap) {
    mzt_paths fallback;
    if (paths == NULL) {
        (void)mzt_paths_resolve(NULL, &fallback);
        paths = &fallback;
    }
    mzt_paths_vk_cache_dir(paths, out, cap);
    (void)mzt_paths_mkdir_p(out, 0700);
}

enum {
    MZT_MAX_FACES = 48,
    MZT_FALLBACK_CJK_FAMILY = 4,
    MZT_STUDIO_UI_CJK_FAMILY = 5,
    MZT_STUDIO_MONO_CJK_FAMILY = 6,
    MZT_FALLBACK_THAI_FAMILY = 7,
    MZT_FALLBACK_ARABIC_FAMILY = 8,
    MZT_FALLBACK_DEVANAGARI_FAMILY = 9,
    MZT_FALLBACK_HEBREW_FAMILY = 10,
    MZT_FALLBACK_SYMBOLS_FAMILY = 11,
    MZT_FALLBACK_SYMBOLS2_FAMILY = 12,
    MZT_FALLBACK_EMOJI_FAMILY = 13,
};

enum {
    MZT_SCRIPT_BASE = 0U,
    MZT_SCRIPT_CJK = 1U << 0,
    MZT_SCRIPT_THAI = 1U << 1,
    MZT_SCRIPT_ARABIC = 1U << 2,
    MZT_SCRIPT_DEVANAGARI = 1U << 3,
    MZT_SCRIPT_HEBREW = 1U << 4,
    MZT_SCRIPT_SYMBOLS = 1U << 5,
    MZT_SCRIPT_EMOJI = 1U << 6,
};

#if defined(MUZAITEN_HAVE_FONTCONFIG) && MUZAITEN_HAVE_FONTCONFIG
static bool fc_match_script_font_cfg(FcConfig *cfg, const char *family_or_empty,
                                     const char *lang_or_empty, bool bold,
                                     char out_path[PATH_MAX], long *out_index) {
    out_path[0] = '\0';
    *out_index = 0L;
    if (cfg == NULL) return false;

    FcPattern *pat = FcPatternCreate();
    if (pat == NULL) return false;
    if (family_or_empty != NULL && family_or_empty[0] != '\0') {
        FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)family_or_empty);
    }
    if (lang_or_empty != NULL && lang_or_empty[0] != '\0') {
        FcPatternAddString(pat, FC_LANG, (const FcChar8 *)lang_or_empty);
    }
    FcPatternAddInteger(pat, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
    FcConfigSubstitute(cfg, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);

    bool found = false;
    FcResult res = FcResultNoMatch;
    FcPattern *match = FcFontMatch(cfg, pat, &res);
    if (match != NULL) {
        FcChar8 *file = NULL;
        int idx = 0;
        if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch &&
            file != NULL && file_exists((const char *)file)) {
            (void)FcPatternGetInteger(match, FC_INDEX, 0, &idx);
            snprintf(out_path, PATH_MAX, "%s", (const char *)file);
            *out_index = (long)(idx >= 0 ? idx : 0);
            found = true;
        }
        FcPatternDestroy(match);
    }
    FcPatternDestroy(pat);
    return found;
}

/* The generic names cover systems that keep fonts outside the paths below. */
static const char *fc_match_ui_font_cfg(FcConfig *cfg, const char *family, bool bold,
                                        char buf[PATH_MAX], long *out_index) {
    return fc_match_script_font_cfg(cfg, family, "", bold, buf, out_index) ? buf : NULL;
}

static bool fc_match_cjk_font_cfg(FcConfig *cfg, bool bold, char out_path[PATH_MAX], long *out_index) {
    static const char *const langs[3] = {"ja", "zh-cn", "ko"};
    for (size_t li = 0U; li < 3U; ++li) {
        if (fc_match_script_font_cfg(cfg, "sans-serif", langs[li], bold, out_path, out_index)) {
            return true;
        }
    }
    return false;
}
#endif

static void append_face_dedup(umber_face out_faces[MZT_MAX_FACES],
                              char paths_storage[MZT_MAX_FACES][PATH_MAX],
                              uint32_t out_script_masks[MZT_MAX_FACES],
                              int *io_count, const char *path, long index,
                              int family, int weight, int group, uint32_t script_bit) {
    if (path == NULL || path[0] == '\0' || io_count == NULL) return;
    int count = *io_count;
    for (int i = 0; i < count; ++i) {
        if (out_faces[i].group == group &&
            out_faces[i].weight == weight &&
            out_faces[i].index == index &&
            strcmp(paths_storage[i], path) == 0) {
            if (out_script_masks[i] != MZT_SCRIPT_BASE) {
                if (script_bit == MZT_SCRIPT_BASE) {
                    out_script_masks[i] = MZT_SCRIPT_BASE;
                } else {
                    out_script_masks[i] |= script_bit;
                }
            }
            return;
        }
    }
    if (count >= MZT_MAX_FACES) return;
    snprintf(paths_storage[count], PATH_MAX, "%s", path);
    memset(&out_faces[count], 0, sizeof(out_faces[count]));
    out_faces[count].path = paths_storage[count];
    out_faces[count].index = index;
    out_faces[count].family = family;
    out_faces[count].weight = weight;
    out_faces[count].group = group;
    out_script_masks[count] = script_bit;
    *io_count = count + 1;
}

static int resolve_faces(const char *font_override, umber_face out_faces[MZT_MAX_FACES],
                         char paths_storage[MZT_MAX_FACES][PATH_MAX],
                         uint32_t out_script_masks[MZT_MAX_FACES]) {
    static const char *const sans_reg[] = {
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    };
    static const char *const sans_med[] = {
        "/usr/share/fonts/noto/NotoSans-Medium.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    };
    static const char *const sans_semi[] = {
        "/usr/share/fonts/noto/NotoSans-SemiBold.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
    };
    static const char *const sans_bold[] = {
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
    };
    static const char *const mono_reg[] = {
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    };
    static const char *const mono_bold[] = {
        "/usr/share/fonts/TTF/DejaVuSansMono-Bold.ttf",
        "/usr/share/fonts/noto/NotoSansMono-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
    };
    static const char *const cjk_reg[] = {
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJKjp-Regular.otf",
        "/usr/share/fonts/OTF/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc",
    };
    static const char *const cjk_bold[] = {
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJKjp-Bold.otf",
        "/usr/share/fonts/OTF/NotoSansCJK-Bold.ttc",
    };
    static const char *const thai_reg[] = {
        "/usr/share/fonts/noto/NotoSansThai-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansThai-Regular.ttf",
    };
    static const char *const thai_bold[] = {
        "/usr/share/fonts/noto/NotoSansThai-Bold.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansThai-Bold.ttf",
    };
    static const char *const arabic_reg[] = {
        "/usr/share/fonts/noto/NotoSansArabic-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    };
    static const char *const arabic_bold[] = {
        "/usr/share/fonts/noto/NotoSansArabic-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    };
    static const char *const deva_reg[] = {
        "/usr/share/fonts/noto/NotoSansDevanagari-Regular.ttf",
        "/usr/share/fonts/gnu-free/FreeSans.otf",
    };
    static const char *const deva_bold[] = {
        "/usr/share/fonts/noto/NotoSansDevanagari-Bold.ttf",
        "/usr/share/fonts/gnu-free/FreeSansBold.otf",
    };
    static const char *const hebrew_reg[] = {
        "/usr/share/fonts/noto/NotoSansHebrew-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    };
    static const char *const hebrew_bold[] = {
        "/usr/share/fonts/noto/NotoSansHebrew-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    };
    static const char *const sym1_reg[] = {
        "/usr/share/fonts/noto/NotoSansSymbols-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    };
    static const char *const sym2_reg[] = {
        "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
    };
    static const char *const emoji_reg[] = {
        "/usr/share/fonts/noto/NotoColorEmoji.ttf",
        "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf",
    };

    const char *sys_sr = first_existing(sans_reg, sizeof(sans_reg) / sizeof(*sans_reg));
    const bool has_override = file_exists(font_override);
    const char *p_sr = has_override ? font_override : sys_sr;
    const char *p_sm = has_override ? p_sr : first_existing(sans_med, sizeof(sans_med) / sizeof(*sans_med));
    const char *p_ss = has_override ? p_sr : first_existing(sans_semi, sizeof(sans_semi) / sizeof(*sans_semi));
    const char *p_sb = first_existing(sans_bold, sizeof(sans_bold) / sizeof(*sans_bold));
    const char *p_mr = first_existing(mono_reg, sizeof(mono_reg) / sizeof(*mono_reg));
    const char *p_mb = first_existing(mono_bold, sizeof(mono_bold) / sizeof(*mono_bold));
    const char *p_cr = first_existing(cjk_reg, sizeof(cjk_reg) / sizeof(*cjk_reg));
    const char *p_cb = first_existing(cjk_bold, sizeof(cjk_bold) / sizeof(*cjk_bold));
    const char *p_thr = first_existing(thai_reg, sizeof(thai_reg) / sizeof(*thai_reg));
    const char *p_thb = first_existing(thai_bold, sizeof(thai_bold) / sizeof(*thai_bold));
    const char *p_arr = first_existing(arabic_reg, sizeof(arabic_reg) / sizeof(*arabic_reg));
    const char *p_arb = first_existing(arabic_bold, sizeof(arabic_bold) / sizeof(*arabic_bold));
    const char *p_dvr = first_existing(deva_reg, sizeof(deva_reg) / sizeof(*deva_reg));
    const char *p_dvb = first_existing(deva_bold, sizeof(deva_bold) / sizeof(*deva_bold));
    const char *p_her = first_existing(hebrew_reg, sizeof(hebrew_reg) / sizeof(*hebrew_reg));
    const char *p_heb = first_existing(hebrew_bold, sizeof(hebrew_bold) / sizeof(*hebrew_bold));
    const char *p_s1r = first_existing(sym1_reg, sizeof(sym1_reg) / sizeof(*sym1_reg));
    const char *p_s2r = first_existing(sym2_reg, sizeof(sym2_reg) / sizeof(*sym2_reg));
    const char *p_emr = first_existing(emoji_reg, sizeof(emoji_reg) / sizeof(*emoji_reg));

    long idx_sr = 0L, idx_sb = 0L;
    long idx_mr = 0L, idx_mb = 0L;
    long idx_cr = 0L, idx_cb = 0L;
    long idx_thr = 0L, idx_thb = 0L;
    long idx_arr = 0L, idx_arb = 0L;
    long idx_dvr = 0L, idx_dvb = 0L;
    long idx_her = 0L, idx_heb = 0L;
    long idx_s1r = 0L, idx_s2r = 0L, idx_emr = 0L;

#if defined(MUZAITEN_HAVE_FONTCONFIG) && MUZAITEN_HAVE_FONTCONFIG
    char fc_sr_buf[PATH_MAX], fc_sb_buf[PATH_MAX];
    char fc_mr_buf[PATH_MAX], fc_mb_buf[PATH_MAX];
    char fc_cr_buf[PATH_MAX] = "", fc_cb_buf[PATH_MAX] = "";
    char fc_thr_buf[PATH_MAX] = "", fc_thb_buf[PATH_MAX] = "";
    char fc_arr_buf[PATH_MAX] = "", fc_arb_buf[PATH_MAX] = "";
    char fc_dvr_buf[PATH_MAX] = "", fc_dvb_buf[PATH_MAX] = "";
    char fc_her_buf[PATH_MAX] = "", fc_heb_buf[PATH_MAX] = "";
    char fc_s1r_buf[PATH_MAX] = "", fc_s2r_buf[PATH_MAX] = "";
    char fc_emr_buf[PATH_MAX] = "";
    FcConfig *cfg = FcInitLoadConfigAndFonts();
    if (cfg != NULL) {
        if (sys_sr == NULL) {
            sys_sr = fc_match_ui_font_cfg(cfg, "sans-serif", false, fc_sr_buf, &idx_sr);
            if (p_sb == NULL) p_sb = fc_match_ui_font_cfg(cfg, "sans-serif", true, fc_sb_buf, &idx_sb);
        }
        if (p_mr == NULL) {
            p_mr = fc_match_ui_font_cfg(cfg, "monospace", false, fc_mr_buf, &idx_mr);
            if (p_mb == NULL) p_mb = fc_match_ui_font_cfg(cfg, "monospace", true, fc_mb_buf, &idx_mb);
        }

        if (p_cr == NULL && fc_match_cjk_font_cfg(cfg, false, fc_cr_buf, &idx_cr)) p_cr = fc_cr_buf;
        if (p_cb == NULL && fc_match_cjk_font_cfg(cfg, true, fc_cb_buf, &idx_cb)) p_cb = fc_cb_buf;

        if (fc_match_script_font_cfg(cfg, "sans-serif", "th", false, fc_thr_buf, &idx_thr)) p_thr = fc_thr_buf;
        if (fc_match_script_font_cfg(cfg, "sans-serif", "th", true, fc_thb_buf, &idx_thb)) p_thb = fc_thb_buf;

        if (fc_match_script_font_cfg(cfg, "sans-serif", "ar", false, fc_arr_buf, &idx_arr)) p_arr = fc_arr_buf;
        if (fc_match_script_font_cfg(cfg, "sans-serif", "ar", true, fc_arb_buf, &idx_arb)) p_arb = fc_arb_buf;

        if (fc_match_script_font_cfg(cfg, "sans-serif", "hi", false, fc_dvr_buf, &idx_dvr)) p_dvr = fc_dvr_buf;
        if (fc_match_script_font_cfg(cfg, "sans-serif", "hi", true, fc_dvb_buf, &idx_dvb)) p_dvb = fc_dvb_buf;

        if (fc_match_script_font_cfg(cfg, "sans-serif", "he", false, fc_her_buf, &idx_her)) p_her = fc_her_buf;
        if (fc_match_script_font_cfg(cfg, "sans-serif", "he", true, fc_heb_buf, &idx_heb)) p_heb = fc_heb_buf;

        if (fc_match_script_font_cfg(cfg, "Noto Sans Symbols", "", false, fc_s1r_buf, &idx_s1r)) {
            p_s1r = fc_s1r_buf;
        } else if (p_s1r == NULL && fc_match_script_font_cfg(cfg, "DejaVu Sans", "", false, fc_s1r_buf, &idx_s1r)) {
            p_s1r = fc_s1r_buf;
        }
        if (fc_match_script_font_cfg(cfg, "Noto Sans Symbols 2", "", false, fc_s2r_buf, &idx_s2r)) {
            p_s2r = fc_s2r_buf;
        }
        if (fc_match_script_font_cfg(cfg, "Noto Color Emoji", "", false, fc_emr_buf, &idx_emr)) {
            p_emr = fc_emr_buf;
        }
        FcConfigDestroy(cfg);
    }
#endif

    const long idx_sys = idx_sr;
    if (has_override) idx_sr = 0L;
    else p_sr = sys_sr;
    if (sys_sr == NULL) sys_sr = p_sr;
    /* Every label is drawn from these faces. Without them the window is blank. */
    if (p_sr == NULL) return 0;
    long idx_sm = 0L, idx_ss = 0L;
    if (p_sm == NULL) { p_sm = p_sr; idx_sm = idx_sr; }
    if (p_sb == NULL) { p_sb = p_sr; idx_sb = idx_sr; }
    if (p_ss == NULL) { p_ss = p_sb; idx_ss = idx_sb; }
    if (p_mr == NULL) { p_mr = sys_sr; idx_mr = idx_sys; }
    if (p_mb == NULL) { p_mb = p_mr; idx_mb = idx_mr; }
    if (p_cb == NULL) { p_cb = p_cr; idx_cb = idx_cr; }
    if (p_thb == NULL) { p_thb = p_thr; idx_thb = idx_thr; }
    if (p_arb == NULL) { p_arb = p_arr; idx_arb = idx_arr; }
    if (p_dvb == NULL) { p_dvb = p_dvr; idx_dvb = idx_dvr; }
    if (p_heb == NULL) { p_heb = p_her; idx_heb = idx_her; }

    /* Dedicated font group isolation with higher-numbered script fallback families per group:
     * - Group 0: app sans (0), app mono (1), CJK (4), Thai (7), Arabic (8), Devanagari (9),
     *            Hebrew (10), Symbols (11, 12), Emoji (13)
     * - Group 1: Studio proportional UI (2), Studio UI CJK fallback (5)
     * - Group 2: Studio tabular mono & inspector (3), Studio Mono CJK fallback (6) */
    const struct {
        const char *path;
        long index;
        int family;
        int weight;
        int group;
        uint32_t script_bit;
    } specs[] = {
        {p_sr,   idx_sr,  0,                              400, 0, MZT_SCRIPT_BASE},
        {p_sm,   idx_sm,  0,                              500, 0, MZT_SCRIPT_BASE},
        {p_ss,   idx_ss,  0,                              600, 0, MZT_SCRIPT_BASE},
        {p_sb,   idx_sb,  0,                              700, 0, MZT_SCRIPT_BASE},
        {p_mr,   idx_mr,  1,                              400, 0, MZT_SCRIPT_BASE},
        {p_mb,   idx_mb,  1,                              700, 0, MZT_SCRIPT_BASE},
        {p_cr,   idx_cr,  MZT_FALLBACK_CJK_FAMILY,        400, 0, MZT_SCRIPT_CJK},
        {p_cb,   idx_cb,  MZT_FALLBACK_CJK_FAMILY,        700, 0, MZT_SCRIPT_CJK},
        {p_thr,  idx_thr, MZT_FALLBACK_THAI_FAMILY,       400, 0, MZT_SCRIPT_THAI},
        {p_thb,  idx_thb, MZT_FALLBACK_THAI_FAMILY,       700, 0, MZT_SCRIPT_THAI},
        {p_arr,  idx_arr, MZT_FALLBACK_ARABIC_FAMILY,     400, 0, MZT_SCRIPT_ARABIC},
        {p_arb,  idx_arb, MZT_FALLBACK_ARABIC_FAMILY,     700, 0, MZT_SCRIPT_ARABIC},
        {p_dvr,  idx_dvr, MZT_FALLBACK_DEVANAGARI_FAMILY, 400, 0, MZT_SCRIPT_DEVANAGARI},
        {p_dvb,  idx_dvb, MZT_FALLBACK_DEVANAGARI_FAMILY, 700, 0, MZT_SCRIPT_DEVANAGARI},
        {p_her,  idx_her, MZT_FALLBACK_HEBREW_FAMILY,     400, 0, MZT_SCRIPT_HEBREW},
        {p_heb,  idx_heb, MZT_FALLBACK_HEBREW_FAMILY,     700, 0, MZT_SCRIPT_HEBREW},
        {p_s1r,  idx_s1r, MZT_FALLBACK_SYMBOLS_FAMILY,    400, 0, MZT_SCRIPT_SYMBOLS},
        {p_s2r,  idx_s2r, MZT_FALLBACK_SYMBOLS2_FAMILY,   400, 0, MZT_SCRIPT_SYMBOLS},
        {p_emr,  idx_emr, MZT_FALLBACK_EMOJI_FAMILY,      400, 0, MZT_SCRIPT_EMOJI},
#if MUZAITEN_UMBER_DEV_TOOLS
        {sys_sr, idx_sys, (int)MZT_STUDIO_UI_FAMILY,      400, MZT_STUDIO_UI_GROUP, MZT_SCRIPT_BASE},
        {p_sb,   idx_sb,  (int)MZT_STUDIO_UI_FAMILY,      700, MZT_STUDIO_UI_GROUP, MZT_SCRIPT_BASE},
        {p_cr,   idx_cr,  MZT_STUDIO_UI_CJK_FAMILY,       400, MZT_STUDIO_UI_GROUP, MZT_SCRIPT_CJK},
        {p_cb,   idx_cb,  MZT_STUDIO_UI_CJK_FAMILY,       700, MZT_STUDIO_UI_GROUP, MZT_SCRIPT_CJK},
        {p_mr,   idx_mr,  (int)MZT_STUDIO_MONO_FAMILY,    400, MZT_STUDIO_MONO_GROUP, MZT_SCRIPT_BASE},
        {p_mb,   idx_mb,  (int)MZT_STUDIO_MONO_FAMILY,    700, MZT_STUDIO_MONO_GROUP, MZT_SCRIPT_BASE},
        {p_cr,   idx_cr,  MZT_STUDIO_MONO_CJK_FAMILY,     400, MZT_STUDIO_MONO_GROUP, MZT_SCRIPT_CJK},
        {p_cb,   idx_cb,  MZT_STUDIO_MONO_CJK_FAMILY,     700, MZT_STUDIO_MONO_GROUP, MZT_SCRIPT_CJK},
#endif
    };
    const size_t spec_count = sizeof(specs) / sizeof(*specs);
    int count = 0;
    for (size_t i = 0U; i < spec_count; ++i) {
        append_face_dedup(out_faces, paths_storage, out_script_masks, &count,
                          specs[i].path, specs[i].index, specs[i].family,
                          specs[i].weight, specs[i].group, specs[i].script_bit);
    }
    return count;
}

typedef struct vk_async_state {
    pthread_mutex_t mu;
    bool started;
    bool done;
    bool ok;
    double ready_ms;
    umber_backend *backend;
    umber *core;
    umber_target *target;
    char desc[256];
    char err[256];
    /* Inputs */
    umber_face faces[MZT_MAX_FACES];
    int face_count;
    int width;
    int height;
    char cache_dir[PATH_MAX];
} vk_async_state;

typedef struct mzt_renderer_image {
    int width;
    int height;
    uint8_t *rgba;
    uint64_t version;
    uint32_t flags;
    bool valid;
} mzt_renderer_image;

#define MZT_IMAGE_FLAG_MASK \
    ((uint32_t)UMBER_IMAGE_OPAQUE | (uint32_t)UMBER_IMAGE_TRANSPARENT | (uint32_t)UMBER_IMAGE_VOLATILE)

static inline bool is_cover_image_slot(uint32_t slot) {
    return slot >= (uint32_t)MZT_RENDERER_COVER_BASE &&
           slot <= (uint32_t)MZT_RENDERER_COVER_MAX;
}

#define MZT_STUDIO_IDLE_NS UINT64_C(3000000)
#define MZT_CAPTURE_TIMEOUT_NS UINT64_C(5000000000)
#define MZT_FINISH_TIMEOUT_NS UINT64_C(100000000)

#if MUZAITEN_UMBER_DEV_TOOLS
typedef enum mzt_overlay_state {
    MZT_OVERLAY_CLOSED,
    MZT_OVERLAY_ARMED,
    MZT_OVERLAY_DRAWING,
} mzt_overlay_state;

typedef struct mzt_host_studio_overlay {
    _Atomic mzt_overlay_state state;
    struct mzt_renderer *renderer;
} mzt_host_studio_overlay;
#endif

struct mzt_renderer {
    mzt_backend_pref pref;
    bool offscreen_only;
    bool verbose;
    bool owns_sdl_video;

    /* Logical window dimensions, physical target dimensions, and 1/120-lattice isotropic viewport. */
    int logical_w;
    int logical_h;
    int pixel_w;
    int pixel_h;
    float scale_x;
    float scale_y;
    float text_scale;
    float viewport_w;
    float viewport_h;
    uint64_t geometry_gen;
    bool text_scale_reset_pending;

    /* Interactive umber-shell host (owns SDL3 HighDPI window, render thread, governor, visibility). */
    ush_host *host;
    ush_present_mode present_mode;
    umber_text_optics text_optics;
    bool image_backpressured;
    bool studio_retry;
    double recovered_ms;
    int failures_in_a_row;

    SDL_Window *window;
    bool window_is_vulkan_wsi;
    bool hidden_by_app;

    /* Presentation state for the direct-WSI renderer. */
    uint64_t direct_window_submissions;
    bool direct_last_presented;
    bool direct_last_busy;
    bool direct_pending_retry;

    /* Stats tracking for verbose busy-skip, recovery, stale drops, pacing, and governor diagnostics. */
    uint64_t last_seen_busy_skips;
    uint64_t last_seen_presented;
    uint64_t last_seen_stale_drops;
    uint64_t last_seen_present_wait_timeouts;
    bool in_busy_streak;
    int last_logged_glass_mode;
    umber_gate_governor direct_governor;
    bool direct_governor_init;
    bool governor_enabled;
    bool explicit_glass_override;
    umber_record direct_gov_records[2];
    umber_record direct_wsi_record;
    bool direct_gov_pending[2];
    uint32_t direct_gov_lenses[2];
    int direct_gov_next;

    char face_paths[MZT_MAX_FACES][PATH_MAX];
    umber_face faces[MZT_MAX_FACES];
    uint32_t face_script_masks[MZT_MAX_FACES];
    int face_count;
    char cache_dir[PATH_MAX];

    /* Measurement-only Umber core (borrowed from host when host != NULL). */
    umber *measure_core;

    /* CPU rasterizer from libumber_cpu (borrowed from host when host != NULL). */
    umber_cpu *cpu;
    uint8_t *rgba_buf;
    size_t rgba_cap;
    int captured_width;
    int captured_height;

    /* Image slot table: UI icons keep straight-RGBA CPU mirrors; cover slots keep metadata
     * only (rgba == NULL) and rehydrate on demand via cover_rehydrate during replay/UMBF. */
    mzt_renderer_image images[MZT_RENDERER_MAX_IMAGES + 1];
    bool host_slot_lost[MZT_RENDERER_MAX_IMAGES + 1];
    mzt_cover_rehydrate_fn cover_rehydrate;
    void *cover_rehydrate_ctx;

    /* Active Vulkan backend + core + target (vk_core borrowed from host when host != NULL). */
    umber_backend *vk_backend;
    umber *vk_core;
    umber_target *vk_target;
    bool vk_active;
    bool vk_target_is_window;
    bool vk_vsync;

    /* Background async Vulkan init for MZT_BACKEND_AUTO offscreen */
    pthread_t vk_thread;
    vk_async_state vk_async;

    /* Native Umber Studio + Inspector + Pins overlay hooks */
    bool suppress_overlay;
    umber_glass glass_mode;
#if MUZAITEN_UMBER_DEV_TOOLS
    const mzt_ui *hook_ui;
    mzt_studio_bridge *hook_studio;
    umber_cpu *studio_cpu;
    umber_record last_record;
    mzt_host_studio_overlay *host_overlay;
    bool studio_recording_pending;
#endif

    char badge[96];
    char device_desc[256];
    mzt_render_timings timings;
};

static void rnd_vlog(const mzt_renderer *r, const char *fmt, ...) {
    if (r == NULL || !r->verbose) return;
    char ts[24];
    mzt_format_wall_ts(ts);
    fprintf(stderr, "[%s] muzaiten-umber: renderer: ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void update_direct_text_scale_and_viewport(mzt_renderer *r, float fallback_density,
                                                  bool reset_previous, bool has_measured_axis) {
    if (r == NULL) return;
    bool valid_axis = has_measured_axis && r->logical_w > 0 && r->logical_h > 0 &&
                      r->pixel_w > 0 && r->pixel_h > 0;
    if (!valid_axis) {
        if (reset_previous) {
            r->text_scale_reset_pending = true;
        }
        float ts = (isfinite(r->text_scale) && r->text_scale > 0.0f)
                   ? r->text_scale
                   : ((isfinite(fallback_density) && fallback_density > 0.0f) ? fallback_density : 1.0f);
        r->text_scale = ts;
        r->viewport_w = r->pixel_w > 0 ? (float)r->pixel_w / ts : (float)r->logical_w;
        r->viewport_h = r->pixel_h > 0 ? (float)r->pixel_h / ts : (float)r->logical_h;
        return;
    }
    float max_logical = 0.0f;
    float raw_density = 1.0f;
    if (r->logical_w >= r->logical_h) {
        max_logical = (float)r->logical_w;
        raw_density = (float)r->pixel_w / (float)r->logical_w;
    } else {
        max_logical = (float)r->logical_h;
        raw_density = (float)r->pixel_h / (float)r->logical_h;
    }
    bool do_reset = reset_previous || r->text_scale_reset_pending;
    r->text_scale_reset_pending = false;
    float prev_scale = do_reset ? 0.0f : r->text_scale;
    float ts = ush_snap_text_scale(raw_density, max_logical, prev_scale);
    if (!isfinite(ts) || ts <= 0.0f) ts = 1.0f;
    r->text_scale = ts;
    r->viewport_w = (float)r->pixel_w / ts;
    r->viewport_h = (float)r->pixel_h / ts;
}

static void refresh_window_metrics_opts(mzt_renderer *r, bool reset_text_scale) {
    if (r == NULL) return;
    if (r->host != NULL) {
        ush_geometry_snapshot snap = ush_host_geometry(r->host);
        if (snap.logical_w > 0 && snap.logical_h > 0) {
            r->logical_w = snap.logical_w;
            r->logical_h = snap.logical_h;
        }
        if (snap.pixel_w > 0 && snap.pixel_h > 0) {
            r->pixel_w = snap.pixel_w;
            r->pixel_h = snap.pixel_h;
        }
        r->scale_x = (isfinite(snap.scale_x) && snap.scale_x > 0.0f) ? snap.scale_x : 1.0f;
        r->scale_y = (isfinite(snap.scale_y) && snap.scale_y > 0.0f) ? snap.scale_y : 1.0f;
        r->text_scale = (isfinite(snap.text_scale) && snap.text_scale > 0.0f) ? snap.text_scale : 1.0f;
        r->viewport_w = (isfinite(snap.viewport_w) && snap.viewport_w > 0.0f)
            ? snap.viewport_w : (r->pixel_w > 0 ? (float)r->pixel_w / r->text_scale : (float)r->logical_w);
        r->viewport_h = (isfinite(snap.viewport_h) && snap.viewport_h > 0.0f)
            ? snap.viewport_h : (r->pixel_h > 0 ? (float)r->pixel_h / r->text_scale : (float)r->logical_h);
        r->geometry_gen = snap.geometry_gen;
        return;
    }
    if (r->window != NULL) {
        int prev_lw = r->logical_w, prev_lh = r->logical_h;
        int prev_pw = r->pixel_w, prev_ph = r->pixel_h;
        float prev_ts = r->text_scale;
        int lw = 0, lh = 0, pw = 0, ph = 0;
        bool has_l = SDL_GetWindowSize(r->window, &lw, &lh) && lw > 0 && lh > 0;
        bool has_p = SDL_GetWindowSizeInPixels(r->window, &pw, &ph) && pw > 0 && ph > 0;
        float dens = SDL_GetWindowPixelDensity(r->window);
        if (!isfinite(dens) || dens <= 0.0f) dens = 1.0f;
        if (has_l) {
            r->logical_w = lw;
            r->logical_h = lh;
        }
        if (has_p) {
            r->pixel_w = pw;
            r->pixel_h = ph;
        } else {
            r->pixel_w = (int)lroundf((float)r->logical_w * dens);
            r->pixel_h = (int)lroundf((float)r->logical_h * dens);
            if (r->pixel_w < 1) r->pixel_w = 1;
            if (r->pixel_h < 1) r->pixel_h = 1;
        }
        r->scale_x = (r->logical_w > 0 && r->pixel_w > 0)
            ? (float)r->pixel_w / (float)r->logical_w : dens;
        r->scale_y = (r->logical_h > 0 && r->pixel_h > 0)
            ? (float)r->pixel_h / (float)r->logical_h : dens;
        update_direct_text_scale_and_viewport(r, dens, reset_text_scale, has_l && has_p);
        if (reset_text_scale || r->logical_w != prev_lw || r->logical_h != prev_lh ||
            r->pixel_w != prev_pw || r->pixel_h != prev_ph || r->text_scale != prev_ts) {
            r->geometry_gen++;
        }
    }
}

static void refresh_window_metrics(mzt_renderer *r) {
    refresh_window_metrics_opts(r, false);
}

void mzt_renderer_set_verbose(mzt_renderer *r, bool verbose) {
    if (r != NULL) r->verbose = verbose;
}

void mzt_renderer_size(const mzt_renderer *r, int *out_logical_w, int *out_logical_h,
                       int *out_pixel_w, int *out_pixel_h) {
    if (r == NULL) {
        if (out_logical_w != NULL) *out_logical_w = 0;
        if (out_logical_h != NULL) *out_logical_h = 0;
        if (out_pixel_w != NULL) *out_pixel_w = 0;
        if (out_pixel_h != NULL) *out_pixel_h = 0;
        return;
    }
    if (r->host != NULL) {
        int lw = 0, lh = 0, pw = 0, ph = 0;
        ush_host_size(r->host, &lw, &lh, &pw, &ph);
        if (out_logical_w != NULL) *out_logical_w = lw > 0 ? lw : r->logical_w;
        if (out_logical_h != NULL) *out_logical_h = lh > 0 ? lh : r->logical_h;
        if (out_pixel_w != NULL) *out_pixel_w = pw > 0 ? pw : r->pixel_w;
        if (out_pixel_h != NULL) *out_pixel_h = ph > 0 ? ph : r->pixel_h;
        return;
    }
    if (out_logical_w != NULL) *out_logical_w = r->logical_w;
    if (out_logical_h != NULL) *out_logical_h = r->logical_h;
    if (out_pixel_w != NULL) *out_pixel_w = r->pixel_w;
    if (out_pixel_h != NULL) *out_pixel_h = r->pixel_h;
}

ush_geometry_snapshot mzt_renderer_geometry(const mzt_renderer *r) {
    if (r == NULL) {
        return (ush_geometry_snapshot){
            .scale_x = 1.0f,
            .scale_y = 1.0f,
            .text_scale = 1.0f,
        };
    }
    if (r->host != NULL) {
        return ush_host_geometry(r->host);
    }
    float ts = (isfinite(r->text_scale) && r->text_scale > 0.0f) ? r->text_scale : 1.0f;
    float vw = (isfinite(r->viewport_w) && r->viewport_w > 0.0f)
        ? r->viewport_w : (r->pixel_w > 0 ? (float)r->pixel_w / ts : (float)r->logical_w);
    float vh = (isfinite(r->viewport_h) && r->viewport_h > 0.0f)
        ? r->viewport_h : (r->pixel_h > 0 ? (float)r->pixel_h / ts : (float)r->logical_h);
    return (ush_geometry_snapshot){
        .logical_w = r->logical_w,
        .logical_h = r->logical_h,
        .pixel_w = r->pixel_w,
        .pixel_h = r->pixel_h,
        .scale_x = (isfinite(r->scale_x) && r->scale_x > 0.0f) ? r->scale_x : 1.0f,
        .scale_y = (isfinite(r->scale_y) && r->scale_y > 0.0f) ? r->scale_y : 1.0f,
        .geometry_gen = r->geometry_gen,
        .text_scale = ts,
        .viewport_w = vw,
        .viewport_h = vh,
    };
}

void mzt_renderer_scale(const mzt_renderer *r, float *out_scale_x, float *out_scale_y) {
    ush_geometry_snapshot snap = mzt_renderer_geometry(r);
    float ts = (isfinite(snap.text_scale) && snap.text_scale > 0.0f) ? snap.text_scale : 1.0f;
    if (out_scale_x != NULL) *out_scale_x = ts;
    if (out_scale_y != NULL) *out_scale_y = ts;
}

bool mzt_renderer_begin_frame(mzt_renderer *r, ush_geometry_snapshot *out_geom) {
    if (r != NULL && r->host != NULL) {
        bool drawable = ush_host_begin_frame(r->host, out_geom);
        return drawable && !r->hidden_by_app;
    }
    if (out_geom != NULL) *out_geom = mzt_renderer_geometry(r);
    return mzt_renderer_is_drawable(r);
}

void mzt_renderer_set_wake_callback(mzt_renderer *r, ush_host_wake_typed_fn fn, void *user_data) {
    if (r != NULL && r->host != NULL) {
        ush_host_set_typed_wake_callback(r->host, fn, user_data);
    }
}

bool mzt_renderer_service_host(mzt_renderer *r) {
    if (r == NULL || r->host == NULL) return false;
    uint32_t flags = ush_host_take_wake_flags(r->host);
    if ((flags & USH_WAKE_PRESENT) != 0U) {
        (void)ush_host_present_pending(r->host);
    }
    bool redraw = ush_host_take_redraw_needed(r->host) || (flags & USH_WAKE_REDRAW) != 0U;
    if ((flags & USH_WAKE_RETIREMENT) != 0U && r->image_backpressured) {
        r->image_backpressured = false;
        redraw = true;
    }
    if ((flags & USH_WAKE_FAILURE) != 0U) {
        char error[256];
        bool backend_lost = false, surface_lost = false;
        while (ush_host_take_worker_failure(r->host, error, sizeof(error), &backend_lost, &surface_lost)) {
            fprintf(stderr, "muzaiten-umber: render worker failed (backend_lost=%d, surface_lost=%d): %s\n",
                    backend_lost, surface_lost, error);
            if (backend_lost || surface_lost) {
                for (uint32_t s = 1U; s <= (uint32_t)MZT_RENDERER_MAX_IMAGES; ++s) {
                    if (r->images[s].valid &&
                        (is_cover_image_slot(s) || (r->images[s].flags & (uint32_t)UMBER_IMAGE_VOLATILE) != 0U)) {
                        r->images[s].valid = false;
                        r->host_slot_lost[s] = true;
                    }
                }
                redraw = true;
            }
        }
        uint32_t slot;
        while (ush_host_take_image_error(r->host, &slot, error, sizeof(error))) {
            fprintf(stderr, "muzaiten-umber: image upload failed (slot=%u): %s\n", slot, error);
            if (slot >= 1U && slot <= (uint32_t)MZT_RENDERER_MAX_IMAGES) {
                r->images[slot].valid = false;
                r->host_slot_lost[slot] = true;
                redraw = true;
            }
        }
    }
    return redraw || r->studio_retry;
}

bool mzt_renderer_image_backpressured(const mzt_renderer *r) {
    return r != NULL && r->image_backpressured;
}

bool mzt_renderer_studio_ready(const mzt_renderer *r) {
#if MUZAITEN_UMBER_DEV_TOOLS
    return r == NULL || r->host_overlay == NULL ||
           atomic_load(&r->host_overlay->state) != MZT_OVERLAY_DRAWING;
#else
    (void)r;
    return true;
#endif
}

bool mzt_renderer_host_stats(const mzt_renderer *r, ush_host_stats *out_stats) {
    if (out_stats != NULL) memset(out_stats, 0, sizeof(*out_stats));
    if (r == NULL || out_stats == NULL || r->host == NULL) return false;
    ush_host_stats_get(r->host, out_stats);
    return true;
}

ush_host_config mzt_renderer_default_host_config(int width, int height, mzt_backend_pref pref) {
    ush_host_config hcfg = ush_host_config_default();
    hcfg.title = "Muzaiten";
    hcfg.width = width > 0 ? width : 1280;
    hcfg.height = height > 0 ? height : 760;
    hcfg.backend = (pref == MZT_BACKEND_VULKAN) ? USH_BACKEND_VULKAN
                 : (pref == MZT_BACKEND_CPU ? USH_BACKEND_CPU : USH_BACKEND_AUTO);
    hcfg.present_mode = resolve_present_mode();
    hcfg.offscreen = false;
    hcfg.resizable = true;
    hcfg.use_render_thread = true;
    /* Preserve ush_host_config_default().enable_governor == false unless explicitly opted in. */
    if (resolve_governor_enabled()) {
        hcfg.enable_governor = true;
    }
    hcfg.frame_budget_ns = UINT64_C(1000000);
    hcfg.text_optics = resolve_text_optics();
    return hcfg;
}

double mzt_renderer_refresh_hz(const mzt_renderer *r) {
    const char *env_hz = getenv("MUZAITEN_TARGET_HZ");
    if (env_hz != NULL && env_hz[0] != '\0') {
        char *end = NULL;
        double parsed = strtod(env_hz, &end);
        if (end != env_hz && isfinite(parsed) && parsed > 0.0) {
            if (parsed > 360.0) parsed = 360.0;
            return parsed;
        }
    }
    double hz = 60.0;
    if (r != NULL && r->host != NULL) {
        double h = ush_host_refresh_hz(r->host);
        if (isfinite(h) && h > 0.0) hz = h;
    } else if (r != NULL && r->window != NULL) {
        SDL_DisplayID disp = SDL_GetDisplayForWindow(r->window);
        if (disp != 0U) {
            const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(disp);
            if (mode != NULL && isfinite((double)mode->refresh_rate) && mode->refresh_rate > 0.0f) {
                hz = (double)mode->refresh_rate;
            }
        }
    }
    if (hz > 360.0) hz = 360.0;
    return hz;
}

umber_text_optics mzt_renderer_text_optics(const mzt_renderer *r) {
    if (r == NULL) return umber_text_optics_default();
    if (r->host == NULL && r->vk_active && r->vk_core != NULL) {
        return umber_text_optics_get(r->vk_core);
    }
    if (r->host == NULL && r->cpu != NULL) {
        return umber_cpu_text_optics_get(r->cpu);
    }
    return r->text_optics;
}

int mzt_renderer_face_count(const mzt_renderer *r) {
    return r != NULL ? r->face_count : 0;
}

const umber_face *mzt_renderer_faces(const mzt_renderer *r, size_t *out_count) {
    if (out_count != NULL) {
        *out_count = (r != NULL && r->face_count > 0) ? (size_t)r->face_count : 0U;
    }
    return (r != NULL && r->face_count > 0) ? r->faces : NULL;
}

struct ush_host *mzt_renderer_host(mzt_renderer *r) {
    return r != NULL ? r->host : NULL;
}

umber_backend *mzt_renderer_vk_backend(mzt_renderer *r) {
    if (r == NULL) return NULL;
    if (r->host != NULL) return ush_host_vk_backend(r->host);
    return r->vk_active ? r->vk_backend : NULL;
}

umber *mzt_renderer_vk_core(mzt_renderer *r) {
    if (r == NULL) return NULL;
    if (r->host != NULL) return ush_host_vk_core(r->host);
    return r->vk_active ? r->vk_core : NULL;
}

struct umber_cpu *mzt_renderer_cpu(mzt_renderer *r) {
    if (r == NULL) return NULL;
    if (r->host != NULL) return ush_host_cpu(r->host);
    return r->cpu;
}

#if MUZAITEN_UMBER_DEV_TOOLS
umber_cpu *mzt_renderer_studio_cpu(mzt_renderer *r) {
    if (!r) return NULL;
    if (r->host == NULL && r->cpu) return r->cpu;
    /* A pop-out may fall back to CPU even on Vulkan. Give it an owner-thread
     * core so theme changes reach it without sharing the host worker's CPU. */
    if (!r->studio_cpu) {
        r->studio_cpu = umber_cpu_open(r->faces, r->face_count, NULL, 0);
        if (r->studio_cpu) init_cpu_text(r->studio_cpu, r->text_optics);
    }
    return r->studio_cpu;
}
#endif

bool mzt_renderer_captured_rgba(const mzt_renderer *r, const uint8_t **out_rgba, int *out_w, int *out_h) {
    if (r == NULL || r->rgba_buf == NULL || r->captured_width <= 0 || r->captured_height <= 0) {
        if (out_rgba != NULL) *out_rgba = NULL;
        if (out_w != NULL) *out_w = 0;
        if (out_h != NULL) *out_h = 0;
        return false;
    }
    if (out_rgba != NULL) *out_rgba = r->rgba_buf;
    if (out_w != NULL) *out_w = r->captured_width;
    if (out_h != NULL) *out_h = r->captured_height;
    return true;
}

bool mzt_renderer_last_record(const mzt_renderer *r, umber_record *out_rec) {
#if MUZAITEN_UMBER_DEV_TOOLS
    if (r == NULL || out_rec == NULL || r->last_record.draws == 0U) return false;
    *out_rec = r->last_record;
    return true;
#else
    (void)r;
    (void)out_rec;
    return false;
#endif
}

const char *mzt_renderer_present_mode_name(const mzt_renderer *r) {
    if (r == NULL) return "offscreen";
    if (!r->vk_target_is_window) return r->offscreen_only ? "offscreen" : "surface";
    return r->present_mode == USH_PRESENT_MAILBOX ? "mailbox" : "fifo";
}

#if MUZAITEN_UMBER_DEV_TOOLS
static void mzt_combined_overlay(void *data, const umber_overlay_view *view, umber_overlay_sink *sink) {
    mzt_renderer *r = (mzt_renderer *)data;
    if (r == NULL || r->suppress_overlay || r->hook_studio == NULL) return;
    mzt_studio_bridge_draw_vk_overlay(r->hook_studio, r->hook_ui, view, sink);
}

static void mzt_host_overlay(void *data, const umber_overlay_view *view, umber_overlay_sink *sink) {
    mzt_host_studio_overlay *overlay = data;
    mzt_overlay_state expected = MZT_OVERLAY_ARMED;
    if (!atomic_compare_exchange_strong(&overlay->state, &expected, MZT_OVERLAY_DRAWING)) return;
    mzt_renderer *r = overlay->renderer;
    mzt_studio_bridge_draw_vk_overlay(r->hook_studio, r->hook_ui, view, sink);
    atomic_store(&overlay->state, MZT_OVERLAY_CLOSED);
}
#endif

static void replay_images_to_vk(mzt_renderer *r) {
    if (r == NULL || !r->vk_active || r->vk_core == NULL) return;
    for (uint32_t s = 1U; s <= (uint32_t)MZT_RENDERER_MAX_IMAGES; ++s) {
        const mzt_renderer_image *img = &r->images[s];
        if (!img->valid || img->width <= 0 || img->height <= 0) continue;
        if (img->rgba != NULL) {
            (void)umber_image_ex(r->vk_core, s, img->width, img->height, img->rgba, img->flags);
        } else if ((is_cover_image_slot(s) || (img->flags & (uint32_t)UMBER_IMAGE_VOLATILE) != 0U) &&
                   r->cover_rehydrate != NULL) {
            int rw = 0, rh = 0;
            uint8_t *tmp = r->cover_rehydrate(r->cover_rehydrate_ctx, s, &rw, &rh);
            if (!tmp || rw != img->width || rh != img->height ||
                !umber_image_ex(r->vk_core, s, rw, rh, tmp, img->flags)) {
                r->images[s].valid = false;
            }
            free(tmp);
        }
    }
}

void mzt_renderer_set_cover_rehydrator(mzt_renderer *r, mzt_cover_rehydrate_fn fn, void *ctx) {
    if (r == NULL) return;
    r->cover_rehydrate = fn;
    r->cover_rehydrate_ctx = ctx;
}

static bool renderer_upload_slot_pixels(mzt_renderer *r, uint32_t slot, int w, int h,
                                        const uint8_t *rgba, uint32_t flags) {
    if ((flags & ~MZT_IMAGE_FLAG_MASK) != 0U) return false;
    bool ok = true;
    if (r->host != NULL) {
        ush_status status = ush_host_set_image(r->host, slot, w, h, rgba);
        if (status == USH_ERR_BUSY) r->image_backpressured = true;
        if (status == USH_OK && slot <= (uint32_t)MZT_RENDERER_MAX_IMAGES) {
            r->host_slot_lost[slot] = false;
        }
        ok = status == USH_OK;
    } else {
        if (r->cpu != NULL) {
            ok = umber_cpu_set_image_ex(r->cpu, slot, w, h, rgba, flags) && ok;
        }
        if (r->vk_active && r->vk_core != NULL) {
            ok = (umber_image_ex(r->vk_core, slot, w, h, rgba, flags) != 0) && ok;
        }
    }
    return ok;
}

bool mzt_renderer_image_was_lost(const mzt_renderer *r, uint32_t slot) {
    if (r == NULL || slot < 1U || slot > (uint32_t)MZT_RENDERER_MAX_IMAGES) return false;
    if (r->host != NULL) {
        return r->host_slot_lost[slot];
    }
    if (r->vk_active && r->vk_core != NULL) {
        return umber_image_was_lost(r->vk_core, slot) != 0;
    }
    return false;
}

bool mzt_renderer_set_cover_image_ex(mzt_renderer *r, uint32_t slot, int w, int h,
                                     const uint8_t *rgba, uint64_t version, uint32_t flags) {
    if (r == NULL || slot < 1U || slot > (uint32_t)MZT_RENDERER_MAX_IMAGES || w <= 0 || h <= 0 || rgba == NULL ||
        (flags & ~MZT_IMAGE_FLAG_MASK) != 0U) {
        return false;
    }
    if (!is_cover_image_slot(slot)) {
        return mzt_renderer_set_image_ex(r, slot, w, h, rgba, flags);
    }
    if ((size_t)w > SIZE_MAX / 4U / (size_t)h) return false;
    mzt_renderer_image *image = &r->images[slot];
    if (image->valid && version != 0ULL && image->version == version &&
        image->width == w && image->height == h && image->flags == flags &&
        !mzt_renderer_image_was_lost(r, slot)) {
        return true;
    }
    if (!renderer_upload_slot_pixels(r, slot, w, h, rgba, flags)) {
        return false;
    }
    free(image->rgba);
    *image = (mzt_renderer_image){
        .width = w,
        .height = h,
        .rgba = NULL,
        .version = version,
        .flags = flags,
        .valid = true,
    };
    return true;
}

bool mzt_renderer_set_cover_image(mzt_renderer *r, uint32_t slot, int w, int h,
                                  const uint8_t *rgba, uint64_t version) {
    return mzt_renderer_set_cover_image_ex(r, slot, w, h, rgba, version, (uint32_t)UMBER_IMAGE_VOLATILE);
}

bool mzt_renderer_set_image_ex(mzt_renderer *r, uint32_t slot, int w, int h,
                               const uint8_t *rgba, uint32_t flags) {
    if (r == NULL || slot < 1U || slot > (uint32_t)MZT_RENDERER_MAX_IMAGES || w <= 0 || h <= 0 || rgba == NULL ||
        (flags & ~MZT_IMAGE_FLAG_MASK) != 0U) {
        return false;
    }
    if ((size_t)w > SIZE_MAX / 4U / (size_t)h) return false;
    if (is_cover_image_slot(slot)) {
        uint64_t next_ver = r->images[slot].version + 1ULL;
        if (next_ver == 0ULL) next_ver = 1ULL;
        return mzt_renderer_set_cover_image_ex(r, slot, w, h, rgba, next_ver, flags);
    }
    mzt_renderer_image *image = &r->images[slot];
    if ((flags & (uint32_t)UMBER_IMAGE_VOLATILE) != 0U) {
        if (!renderer_upload_slot_pixels(r, slot, w, h, rgba, flags)) {
            return false;
        }
        uint64_t next_ver = image->version + 1ULL;
        free(image->rgba);
        *image = (mzt_renderer_image){
            .width = w,
            .height = h,
            .rgba = NULL,
            .version = next_ver,
            .flags = flags,
            .valid = true,
        };
        return true;
    }
    size_t bytes = (size_t)w * (size_t)h * 4U;
    if (r->host != NULL && image->rgba != NULL && image->width == w && image->height == h &&
        image->flags == flags && !mzt_renderer_image_was_lost(r, slot) &&
        memcmp(image->rgba, rgba, bytes) == 0) {
        return true;
    }
    uint8_t *copy = (uint8_t *)malloc(bytes);
    if (copy == NULL) return false;
    memcpy(copy, rgba, bytes);
    bool ok = renderer_upload_slot_pixels(r, slot, w, h, copy, flags);
    if (!ok) {
        free(copy);
        return false;
    }
    uint64_t next_ver = image->version + 1ULL;
    free(image->rgba);
    *image = (mzt_renderer_image){
        .width = w,
        .height = h,
        .rgba = copy,
        .version = next_ver,
        .flags = flags,
        .valid = true,
    };
    return true;
}

bool mzt_renderer_set_image(mzt_renderer *r, uint32_t slot, int w, int h, const uint8_t *rgba) {
    return mzt_renderer_set_image_ex(r, slot, w, h, rgba, 0U);
}

void mzt_renderer_drop_image(mzt_renderer *r, uint32_t slot) {
    if (r == NULL || slot < 1U || slot > (uint32_t)MZT_RENDERER_MAX_IMAGES) return;
    if (r->host != NULL) {
        ush_host_drop_image(r->host, slot);
    } else {
        if (r->cpu != NULL) umber_cpu_drop_image(r->cpu, slot);
        if (r->vk_active && r->vk_core != NULL) umber_image_drop(r->vk_core, slot);
    }
    free(r->images[slot].rgba);
    r->images[slot] = (mzt_renderer_image){0};
}

bool mzt_renderer_get_image(const mzt_renderer *r, uint32_t slot,
                            int *out_w, int *out_h, const uint8_t **out_rgba) {
    if (r == NULL || slot < 1U || slot > (uint32_t)MZT_RENDERER_MAX_IMAGES) return false;
    if (mzt_renderer_image_was_lost(r, slot)) return false;
    const mzt_renderer_image *img = &r->images[slot];
    if (!img->valid || img->width <= 0 || img->height <= 0) return false;
    if (out_rgba != NULL && img->rgba == NULL) return false;
    if (out_w != NULL) *out_w = img->width;
    if (out_h != NULL) *out_h = img->height;
    if (out_rgba != NULL) *out_rgba = img->rgba;
    return true;
}

static void attach_vk_overlay(mzt_renderer *r) {
    if (r == NULL || r->vk_core == NULL) return;
    if (r->explicit_glass_override) {
        if (r->host != NULL) {
            ush_host_set_glass_mode(r->host, r->glass_mode);
        } else {
            umber_glass_mode(r->vk_core, r->glass_mode);
        }
    }
#if MUZAITEN_UMBER_DEV_TOOLS
    if (r->hook_studio != NULL) {
        mzt_studio_bridge_set_overlay_target(r->hook_studio, r->host != NULL ? NULL : r->vk_target);
    }
    mzt_renderer_sync_studio_recording(r);
    if (r->host == NULL) {
        (void)umber_overlay(r->vk_core, mzt_combined_overlay, r);
    } else if (r->host_overlay == NULL) {
        mzt_host_studio_overlay *overlay = calloc(1, sizeof(*overlay));
        if (overlay != NULL) {
            atomic_init(&overlay->state, MZT_OVERLAY_CLOSED);
            overlay->renderer = r;
            if (umber_overlay(r->vk_core, mzt_host_overlay, overlay)) {
                r->host_overlay = overlay;
            } else {
                free(overlay);
            }
        }
    }
#endif
}

static bool ensure_rgba_buf(mzt_renderer *r, int w, int h) {
    size_t need = (size_t)w * (size_t)h * 4U;
    if (need <= r->rgba_cap && r->rgba_buf != NULL) return true;
    uint8_t *nb = (uint8_t *)realloc(r->rgba_buf, need);
    if (nb == NULL) return false;
    r->rgba_buf = nb;
    r->rgba_cap = need;
    return true;
}

static void swizzle_bgra_to_rgba(uint8_t *buf, int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; ++i) {
        uint8_t *p = buf + i * 4U;
        uint8_t tmp = p[0];
        p[0] = p[2];
        p[2] = tmp;
    }
}

static void unpremultiply_rgba(uint8_t *rgba, int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; ++i) {
        uint8_t *p = rgba + i * 4U;
        uint8_t a = p[3];
        if (a > 0U && a < 255U) {
            uint32_t r = ((uint32_t)p[0] * 255U + (uint32_t)a / 2U) / (uint32_t)a;
            uint32_t g = ((uint32_t)p[1] * 255U + (uint32_t)a / 2U) / (uint32_t)a;
            uint32_t b = ((uint32_t)p[2] * 255U + (uint32_t)a / 2U) / (uint32_t)a;
            p[0] = (uint8_t)(r > 255U ? 255U : r);
            p[1] = (uint8_t)(g > 255U ? 255U : g);
            p[2] = (uint8_t)(b > 255U ? 255U : b);
        }
    }
}

static void extract_short_device(const char *desc, char *out, size_t cap) {
    if (desc == NULL || desc[0] == '\0') {
        snprintf(out, cap, "Vulkan");
        return;
    }
    const char *p = desc;
    if (strncmp(p, "device=", 7U) == 0) p += 7;
    const char *end = strstr(p, " driver=");
    if (end == NULL) end = strchr(p, ';');
    if (end == NULL) end = strchr(p, ',');
    size_t len = end != NULL ? (size_t)(end - p) : strlen(p);
    /* Shorten verbose "NVIDIA GeForce " prefix cleanly for the compact header badge. */
    if (len > 15U && strncmp(p, "NVIDIA GeForce ", 15U) == 0) {
        p += 15; /* -> "RTX 3080" */
        len -= 15U;
    }
    if (len > 24U) len = 24U;
    if (len >= cap) len = cap - 1U;
    memcpy(out, p, len);
    out[len] = '\0';
}

static void *vk_async_worker(void *arg) {
    vk_async_state *a = (vk_async_state *)arg;
    char why[256] = "";
    umber_backend *b = NULL;
    umber *core = NULL;
    umber_target *target = NULL;
    char desc[256] = "";
    bool ok = false;

    if (umber_vulkan_load(why, sizeof(why))) {
        umber_vulkan_options opts;
        memset(&opts, 0, sizeof(opts));
        opts.frames_in_flight = 2;
        opts.cpu = false;
        opts.cpu_retry = true;
        opts.pipeline_cache_dir = a->cache_dir;

        b = umber_vulkan_open(&opts, why, sizeof(why));
        if (b != NULL) {
            core = umber_open(b, a->faces, a->face_count, why, sizeof(why));
            if (core != NULL) {
                target = umber_offscreen_target(b, a->width, a->height, why, sizeof(why));
                if (target != NULL) {
                    const char *d = umber_vulkan_describe(b);
                    if (d != NULL) snprintf(desc, sizeof(desc), "%s", d);
                    ok = true;
                }
            }
        }
    }

    if (!ok) {
        if (target != NULL) umber_target_close(target);
        if (core != NULL) umber_close(core);
        if (b != NULL) umber_backend_close(b);
        b = NULL;
        core = NULL;
        target = NULL;
    }

    double ready = mzt_now_ms();
    pthread_mutex_lock(&a->mu);
    a->backend = b;
    a->core = core;
    a->target = target;
    a->ok = ok;
    a->ready_ms = ready;
    snprintf(a->desc, sizeof(a->desc), "%s", desc);
    snprintf(a->err, sizeof(a->err), "%s", why);
    a->done = true;
    pthread_mutex_unlock(&a->mu);
    return NULL;
}

static VkSurfaceKHR sdl_make_surface(void *context, VkInstance instance) {
    SDL_Window *win = (SDL_Window *)context;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    if (!SDL_Vulkan_CreateSurface(win, instance, NULL, &surf)) {
        return VK_NULL_HANDLE;
    }
    return surf;
}

static bool init_vulkan_sync(mzt_renderer *r, bool try_window_wsi, char *why, size_t why_size) {
    umber_vulkan_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.frames_in_flight = 2;
    opts.cpu = false;
    opts.cpu_retry = true;
    opts.pipeline_cache_dir = r->cache_dir;

    bool use_wsi = false;
    const char *const *ext = NULL;
    Uint32 ext_count = 0;

    if (try_window_wsi && !r->offscreen_only) {
        const char *drv = SDL_GetCurrentVideoDriver();
        if (drv != NULL && strcmp(drv, "offscreen") != 0 && strcmp(drv, "dummy") != 0) {
            r->window = SDL_CreateWindow("Muzaiten", r->logical_w, r->logical_h,
                                         SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE |
                                         SDL_WINDOW_HIGH_PIXEL_DENSITY);
            if (r->window != NULL) {
                ext = SDL_Vulkan_GetInstanceExtensions(&ext_count);
                if (ext != NULL && ext_count > 0U) {
                    refresh_window_metrics(r);
                    opts.instance_extensions = ext;
                    opts.instance_extension_count = ext_count;
                    opts.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
                    use_wsi = true;
                    r->window_is_vulkan_wsi = true;
                } else {
                    SDL_DestroyWindow(r->window);
                    r->window = NULL;
                }
            }
        }
    }

    if (!use_wsi) {
        if (!umber_vulkan_load(why, why_size)) {
            return false;
        }
    }

    r->vk_backend = umber_vulkan_open(&opts, why, why_size);
    if (r->vk_backend == NULL) {
        if (r->window != NULL) {
            SDL_DestroyWindow(r->window);
            r->window = NULL;
            r->window_is_vulkan_wsi = false;
        }
        return false;
    }

    r->vk_core = umber_open(r->vk_backend, r->faces, r->face_count, why, why_size);
    if (r->vk_core == NULL) {
        umber_backend_close(r->vk_backend);
        r->vk_backend = NULL;
        if (r->window != NULL) {
            SDL_DestroyWindow(r->window);
            r->window = NULL;
            r->window_is_vulkan_wsi = false;
        }
        return false;
    }
    init_core_text(r->vk_core, r->text_optics);

    if (use_wsi && r->window != NULL) {
        VkSurfaceKHR surf = sdl_make_surface(r->window, umber_vulkan_instance(r->vk_backend));
        if (surf != VK_NULL_HANDLE) {
            bool use_vsync = (r->present_mode == USH_PRESENT_FIFO);
            refresh_window_metrics(r);
            umber_window_options wopts;
            memset(&wopts, 0, sizeof(wopts));
            wopts.width = r->pixel_w;
            wopts.height = r->pixel_h;
            wopts.vsync = use_vsync;
            wopts.make_surface = sdl_make_surface;
            wopts.surface_context = r->window;
            r->vk_target = umber_window_target(r->vk_backend, surf, &wopts, why, why_size);
            if (r->vk_target != NULL) {
                r->vk_target_is_window = true;
                r->vk_vsync = use_vsync;
            }
        }
        if (r->vk_target == NULL) {
            /* Surface or swapchain creation failed: drop the Vulkan-flagged window before falling
             * back to offscreen Vulkan + software surface blit. */
            SDL_DestroyWindow(r->window);
            r->window = NULL;
            r->window_is_vulkan_wsi = false;
        }
    }

    if (r->vk_target == NULL) {
        r->vk_target = umber_offscreen_target(r->vk_backend, r->pixel_w, r->pixel_h, why, why_size);
        r->vk_target_is_window = false;
        r->vk_vsync = false;
        if (r->vk_target == NULL) {
            umber_close(r->vk_core);
            umber_backend_close(r->vk_backend);
            r->vk_core = NULL;
            r->vk_backend = NULL;
            return false;
        }
        if (!r->offscreen_only && r->window == NULL) {
            r->window = SDL_CreateWindow("Muzaiten", r->logical_w, r->logical_h,
                                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
            refresh_window_metrics(r);
            if (r->vk_target != NULL) {
                (void)umber_target_resize(r->vk_target, r->pixel_w, r->pixel_h);
            }
        }
    }

    const char *d = umber_vulkan_describe(r->vk_backend);
    const char *td = r->vk_target_is_window ? umber_vulkan_describe_target(r->vk_target) : NULL;
    if (td != NULL && td[0] != '\0') {
        snprintf(r->device_desc, sizeof(r->device_desc), "%s | %s", d != NULL ? d : "Vulkan", td);
    } else {
        snprintf(r->device_desc, sizeof(r->device_desc), "%s", d != NULL ? d : "Vulkan");
    }
    char short_dev[40];
    extract_short_device(r->device_desc, short_dev, sizeof(short_dev));
    snprintf(r->badge, sizeof(r->badge), "VK · %s", short_dev);
    r->vk_active = true;
    r->timings.vk_ready_ms = mzt_now_ms();
    return true;
}

static ush_status open_host(mzt_renderer *r, mzt_backend_pref pref, bool offscreen_only) {
    ush_host_config hcfg = mzt_renderer_default_host_config(r->logical_w, r->logical_h, pref);
    hcfg.offscreen = offscreen_only;
    hcfg.present_mode = r->present_mode;
    hcfg.enable_governor = r->governor_enabled;
    hcfg.faces = r->faces;
    hcfg.face_count = (size_t)r->face_count;
    hcfg.text_optics = r->text_optics;
    hcfg.pipeline_cache_dir = r->cache_dir;
    return ush_host_open(&hcfg, &r->host);
}

/* Borrows the window and cores of a host that has just opened. */
static bool adopt_host(mzt_renderer *r, bool offscreen_only, char *why, size_t why_size) {
    if (offscreen_only) r->owns_sdl_video = SDL_InitSubSystem(SDL_INIT_VIDEO);
    r->timings.sdl_ready_ms = mzt_now_ms();
    r->window = ush_host_window(r->host);
    r->measure_core = ush_host_measure_core(r->host);
    r->vk_core = ush_host_vk_core(r->host);
    r->cpu = ush_host_cpu(r->host);
    /* Configure borrowed cores once, before submitting any work to the host. */
    if (ush_host_wait_idle(r->host) != USH_OK) {
        if (why && why_size) snprintf(why, why_size, "render host unavailable during text setup");
        return false;
    }
    init_core_text(r->measure_core, r->text_optics);
    if (r->vk_core) init_core_text(r->vk_core, r->text_optics);
    if (r->cpu) init_cpu_text(r->cpu, r->text_optics);
    refresh_window_metrics(r);

    ush_host_stats st;
    memset(&st, 0, sizeof(st));
    ush_host_stats_get(r->host, &st);
    r->present_mode = ush_host_present_mode(r->host);
    r->vk_active = st.vulkan_active;
    r->vk_target_is_window = st.wsi_direct;
    r->window_is_vulkan_wsi = st.wsi_direct;
    r->vk_vsync = (st.wsi_direct && r->present_mode == USH_PRESENT_FIFO);
    r->last_logged_glass_mode = st.active_glass_mode;

    if (r->vk_active) {
        r->timings.vk_ready_ms = mzt_now_ms();
        snprintf(r->badge, sizeof(r->badge), st.wsi_direct ? "VK · WSI" : "VK");
        snprintf(r->device_desc, sizeof(r->device_desc),
                 "Vulkan (%s, render-thread, governor=%s)",
                 r->present_mode == USH_PRESENT_MAILBOX ? "mailbox" : "fifo",
                 ush_host_governor_enabled(r->host) ? "on" : "off");
        attach_vk_overlay(r);
    } else {
        snprintf(r->badge, sizeof(r->badge), "CPU");
        snprintf(r->device_desc, sizeof(r->device_desc),
                 "CPU software Umber rasterizer (umber-shell-host)");
    }
    return true;
}

mzt_renderer *mzt_renderer_create(mzt_backend_pref pref, int width, int height,
                                  bool offscreen_only, bool hosted_offscreen, const char *font_override,
                                  const mzt_paths *paths,
                                  double exec_start_ms, char *why, size_t why_size) {
    mzt_renderer *r = (mzt_renderer *)calloc(1U, sizeof(*r));
    if (r == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "out of memory");
        return NULL;
    }
    r->pref = pref;
    r->offscreen_only = offscreen_only;
    r->logical_w = width > 0 ? width : 1280;
    r->logical_h = height > 0 ? height : 760;
    r->pixel_w = r->logical_w;
    r->pixel_h = r->logical_h;
    r->scale_x = 1.0f;
    r->scale_y = 1.0f;
    r->text_scale = 1.0f;
    r->viewport_w = (float)r->logical_w;
    r->viewport_h = (float)r->logical_h;
    r->geometry_gen = UINT64_C(1);
    r->present_mode = resolve_present_mode();
    r->text_optics = resolve_text_optics();
    r->governor_enabled = resolve_governor_enabled();
    r->last_logged_glass_mode = (int)UMBER_GLASS_FULL;
    umber_gate_governor_config gcfg = umber_gate_governor_default_config();
    umber_gate_governor_init(&r->direct_governor, &gcfg);
    r->direct_governor_init = true;
    r->timings.exec_start_ms = exec_start_ms;
    pthread_mutex_init(&r->vk_async.mu, NULL);
    resolve_cache_dir(paths, r->cache_dir, sizeof(r->cache_dir));

    r->face_count = resolve_faces(font_override, r->faces, r->face_paths, r->face_script_masks);
    if (r->face_count == 0) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "no sans/mono TrueType font found");
        mzt_renderer_destroy(r);
        return NULL;
    }

    /* Interactive desktop window: adopt umber-shell-host (SDL3 HighDPI window, non-blocking
     * render thread, visibility/occlusion cancellation, busy-frame retry, and opt-in governor). */
    if (!offscreen_only || hosted_offscreen) {
        ush_status hs = open_host(r, pref, offscreen_only);
        if (hs == USH_OK && r->host != NULL) {
            if (!adopt_host(r, offscreen_only, why, why_size)) {
                mzt_renderer_destroy(r);
                return NULL;
            }
            r->timings.renderer_ready_ms = mzt_now_ms();
            return r;
        }
        if (hosted_offscreen) {
            if (why != NULL && why_size > 0U) snprintf(why, why_size, "offscreen render host failed (%d)", (int)hs);
            mzt_renderer_destroy(r);
            return NULL;
        }
        /* If explicit Vulkan failed inside ush_host, fall through to direct path for detailed why. */
    }

    /* SDL initialization for offscreen / fallback path. */
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        if (!offscreen_only) {
            if (why != NULL && why_size > 0U) snprintf(why, why_size, "SDL_Init(VIDEO): %s", SDL_GetError());
            mzt_renderer_destroy(r);
            return NULL;
        }
    } else {
        r->owns_sdl_video = true;
    }
    r->timings.sdl_ready_ms = mzt_now_ms();

    /* Always open lightweight measurement-only Umber core (~1 ms, zero GPU/Vulkan). */
    r->measure_core = umber_open(NULL, r->faces, r->face_count, why, why_size);
    if (r->measure_core == NULL) {
        mzt_renderer_destroy(r);
        return NULL;
    }

    init_core_text(r->measure_core, r->text_optics);

    const char *drv = SDL_GetCurrentVideoDriver();
    bool can_wsi = (!offscreen_only && drv != NULL &&
                    strcmp(drv, "offscreen") != 0 && strcmp(drv, "dummy") != 0);

    if (pref == MZT_BACKEND_VULKAN) {
        if (!init_vulkan_sync(r, can_wsi, why, why_size)) {
            mzt_renderer_destroy(r);
            return NULL;
        }
        attach_vk_overlay(r);
    } else if (pref == MZT_BACKEND_AUTO && can_wsi) {
        char vk_why[256] = "";
        if (init_vulkan_sync(r, true, vk_why, sizeof(vk_why))) {
            attach_vk_overlay(r);
        } else {
            r->cpu = umber_cpu_open(r->faces, r->face_count, why, why_size);
            if (r->cpu == NULL) {
                mzt_renderer_destroy(r);
                return NULL;
            }
            init_cpu_text(r->cpu, r->text_optics);
            r->window = SDL_CreateWindow("Muzaiten", r->logical_w, r->logical_h,
                                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
            if (r->window == NULL) {
                if (why != NULL && why_size > 0U) snprintf(why, why_size, "SDL_CreateWindow: %s", SDL_GetError());
                mzt_renderer_destroy(r);
                return NULL;
            }
            refresh_window_metrics(r);
            if (!ensure_rgba_buf(r, r->pixel_w, r->pixel_h)) {
                if (why != NULL && why_size > 0U) snprintf(why, why_size, "RGBA buffer allocation failed");
                mzt_renderer_destroy(r);
                return NULL;
            }
            snprintf(r->badge, sizeof(r->badge), "CPU (VK unavailable)");
            snprintf(r->device_desc, sizeof(r->device_desc), "CPU fallback (%.230s)", vk_why);
        }
    } else {
        /* Explicit CPU backend or offscreen/headless AUTO bootstrap. */
        r->cpu = umber_cpu_open(r->faces, r->face_count, why, why_size);
        if (r->cpu == NULL) {
            mzt_renderer_destroy(r);
            return NULL;
        }
        init_cpu_text(r->cpu, r->text_optics);
        if (!offscreen_only) {
            r->window = SDL_CreateWindow("Muzaiten", r->logical_w, r->logical_h,
                                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
            if (r->window == NULL) {
                if (why != NULL && why_size > 0U) snprintf(why, why_size, "SDL_CreateWindow: %s", SDL_GetError());
                mzt_renderer_destroy(r);
                return NULL;
            }
            refresh_window_metrics(r);
        }
        if (!ensure_rgba_buf(r, r->pixel_w, r->pixel_h)) {
            if (why != NULL && why_size > 0U) snprintf(why, why_size, "RGBA buffer allocation failed");
            mzt_renderer_destroy(r);
            return NULL;
        }
        if (pref == MZT_BACKEND_AUTO) {
            snprintf(r->badge, sizeof(r->badge), "CPU (fast-start)");
            snprintf(r->device_desc, sizeof(r->device_desc), "CPU software bootstrap -> async Vulkan handoff");
        } else {
            snprintf(r->badge, sizeof(r->badge), "CPU");
            snprintf(r->device_desc, sizeof(r->device_desc), "CPU software Umber-frame rasterizer");
        }
    }

    r->timings.renderer_ready_ms = mzt_now_ms();
    return r;
}

void mzt_renderer_start_async_vulkan(mzt_renderer *r) {
    if (r == NULL || r->host != NULL || r->pref != MZT_BACKEND_AUTO || r->vk_active) return;
    pthread_mutex_lock(&r->vk_async.mu);
    if (r->vk_async.started) {
        pthread_mutex_unlock(&r->vk_async.mu);
        return;
    }
    r->vk_async.started = true;
    r->vk_async.done = false;
    r->vk_async.ok = false;
    r->vk_async.width = r->pixel_w;
    r->vk_async.height = r->pixel_h;
    r->vk_async.face_count = r->face_count;
    for (int i = 0; i < r->face_count; ++i) {
        r->vk_async.faces[i] = r->faces[i];
    }
    snprintf(r->vk_async.cache_dir, sizeof(r->vk_async.cache_dir), "%s", r->cache_dir);
    pthread_mutex_unlock(&r->vk_async.mu);

    if (pthread_create(&r->vk_thread, NULL, vk_async_worker, &r->vk_async) != 0) {
        pthread_mutex_lock(&r->vk_async.mu);
        r->vk_async.started = false;
        pthread_mutex_unlock(&r->vk_async.mu);
    }
}

bool mzt_renderer_poll_handoff(mzt_renderer *r) {
    if (r == NULL || r->host != NULL || r->pref != MZT_BACKEND_AUTO || r->vk_active) return false;
    pthread_mutex_lock(&r->vk_async.mu);
    bool ready = r->vk_async.started && r->vk_async.done;
    pthread_mutex_unlock(&r->vk_async.mu);
    if (!ready) return false;

    pthread_join(r->vk_thread, NULL);

    pthread_mutex_lock(&r->vk_async.mu);
    r->vk_async.started = false;
    bool ok = r->vk_async.ok;
    if (ok) {
        r->vk_backend = r->vk_async.backend;
        r->vk_core = r->vk_async.core;
        r->vk_target = r->vk_async.target;
        r->vk_async.backend = NULL;
        r->vk_async.core = NULL;
        r->vk_async.target = NULL;
        r->vk_target_is_window = false;
        r->vk_active = true;
        init_core_text(r->vk_core, r->text_optics);
        r->timings.vk_ready_ms = r->vk_async.ready_ms;
        r->timings.vk_handoff_ms = mzt_now_ms();
        snprintf(r->device_desc, sizeof(r->device_desc), "%s", r->vk_async.desc);
        char short_dev[40];
        extract_short_device(r->device_desc, short_dev, sizeof(short_dev));
        snprintf(r->badge, sizeof(r->badge), "Auto -> VK · %s", short_dev);
        if (r->vk_target != NULL) {
            umber_target_resize(r->vk_target, r->pixel_w, r->pixel_h);
        }
        replay_images_to_vk(r);
        attach_vk_overlay(r);
    } else {
        snprintf(r->badge, sizeof(r->badge), "CPU (VK unavailable)");
        snprintf(r->device_desc, sizeof(r->device_desc), "CPU fallback (%.230s)", r->vk_async.err);
    }
    pthread_mutex_unlock(&r->vk_async.mu);
    return ok;
}

bool mzt_renderer_handoff_pending(const mzt_renderer *r) {
    /* The flag is only written by the thread that starts and polls the handoff. */
    return r != NULL && r->host == NULL && !r->vk_active && r->vk_async.started;
}

bool mzt_renderer_wait_handoff(mzt_renderer *r, int timeout_ms) {
    if (r == NULL || r->host != NULL || r->pref != MZT_BACKEND_AUTO) return r != NULL && r->vk_active;
    if (!r->vk_active) mzt_renderer_start_async_vulkan(r);
    double deadline = mzt_now_ms() + (double)timeout_ms;
    while (!r->vk_active && mzt_now_ms() < deadline) {
        if (mzt_renderer_poll_handoff(r)) return true;
        pthread_mutex_lock(&r->vk_async.mu);
        bool failed = (!r->vk_async.started && r->vk_async.done && !r->vk_async.ok);
        pthread_mutex_unlock(&r->vk_async.mu);
        if (failed) return false;
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return r->vk_active;
}

static void direct_gov_forget_pending(mzt_renderer *r) {
    if (r == NULL) return;
    for (int i = 0; i < 2; ++i) {
        if (r->direct_gov_pending[i]) {
            if (r->vk_core != NULL) {
                umber_forget_record(r->vk_core, &r->direct_gov_records[i]);
            }
            r->direct_gov_pending[i] = false;
        }
    }
    r->direct_gov_next = 0;
}

static void direct_gov_observe(mzt_renderer *r, const umber_record *rec, uint32_t lenses) {
    if (r == NULL || rec == NULL || r->vk_core == NULL ||
        !r->governor_enabled || !r->direct_governor_init || r->explicit_glass_override ||
        (rec->flags & UMBER_RECORD_GPU_TIMED) == 0U || rec->gpu_ns == 0U) {
        return;
    }
    umber_glass next_mode = umber_gate_governor_observe(&r->direct_governor, rec->gpu_ns, lenses);
    if ((int)next_mode != r->last_logged_glass_mode) {
        rnd_vlog(r, "governor glass tier transition: %s -> %s (gpu=%.3fms)",
                 glass_mode_label(r->last_logged_glass_mode),
                 glass_mode_label((int)next_mode),
                 (double)rec->gpu_ns / 1e6);
        r->last_logged_glass_mode = (int)next_mode;
        r->glass_mode = next_mode;
        umber_glass_mode(r->vk_core, next_mode);
    }
}

static void direct_gov_poll(mzt_renderer *r) {
    for (int i = 0; i < 2; ++i) {
        if (!r->direct_gov_pending[i]) continue;
        umber_record *rec = &r->direct_gov_records[i];
        umber_poll_status status = umber_poll_record(r->vk_core, rec);
        if (status == UMBER_POLL_PENDING) continue;
        if (status == UMBER_POLL_COMPLETE) direct_gov_observe(r, rec, r->direct_gov_lenses[i]);
        umber_forget_record(r->vk_core, rec);
        r->direct_gov_pending[i] = false;
    }
}

static void close_host(mzt_renderer *r) {
    ush_host_set_typed_wake_callback(r->host, NULL, NULL);
#if MUZAITEN_UMBER_DEV_TOOLS
    if (r->host_overlay != NULL &&
        ush_host_wait_idle_timeout(r->host, MZT_FINISH_TIMEOUT_NS) == USH_OK) {
        (void)umber_overlay(r->vk_core, NULL, NULL);
        free(r->host_overlay);
    }
    r->host_overlay = NULL;
    /* A retiring worker can still enter its closed overlay gate after host close times out. */
#endif
    ush_host_close(r->host);
    r->host = NULL;
    r->window = NULL;
    r->measure_core = NULL;
    r->vk_core = NULL;
    r->cpu = NULL;
}

void mzt_renderer_destroy(mzt_renderer *r) {
    if (r == NULL) return;

    pthread_mutex_lock(&r->vk_async.mu);
    bool join_needed = r->vk_async.started;
    pthread_mutex_unlock(&r->vk_async.mu);
    if (join_needed) {
        pthread_join(r->vk_thread, NULL);
    }
    if (r->vk_async.target != NULL) umber_target_close(r->vk_async.target);
    if (r->vk_async.core != NULL) umber_close(r->vk_async.core);
    if (r->vk_async.backend != NULL) umber_backend_close(r->vk_async.backend);
    pthread_mutex_destroy(&r->vk_async.mu);
#if MUZAITEN_UMBER_DEV_TOOLS
    umber_cpu_close(r->studio_cpu);
#endif

    if (r->host != NULL) {
        close_host(r);
        if (r->owns_sdl_video) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    } else {
#if MUZAITEN_UMBER_DEV_TOOLS
        if (r->vk_core != NULL) {
            (void)umber_overlay(r->vk_core, NULL, NULL);
            umber_forget_record(r->vk_core, &r->last_record);
        }
#endif
        direct_gov_forget_pending(r);
        if (r->vk_target != NULL) umber_target_close(r->vk_target);
        if (r->vk_core != NULL) umber_close(r->vk_core);
        if (r->vk_backend != NULL) umber_backend_close(r->vk_backend);
        if (r->measure_core != NULL) umber_close(r->measure_core);
        if (r->cpu != NULL) umber_cpu_close(r->cpu);
        if (r->window != NULL) SDL_DestroyWindow(r->window);
        if (r->owns_sdl_video) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }

    for (uint32_t s = 1U; s <= (uint32_t)MZT_RENDERER_MAX_IMAGES; ++s) {
        free(r->images[s].rgba);
    }
    free(r->rgba_buf);
    free(r);
}

bool mzt_renderer_lost(const mzt_renderer *r) {
    ush_host_stats st;
    return mzt_renderer_host_stats(r, &st) && st.worker_failed;
}

bool mzt_renderer_recover(mzt_renderer *r, int width, int height) {
    if (r == NULL || r->host == NULL) return false;
    /* A window that keeps failing soon after a new start gets the CPU once, then gives up. */
    const double now = mzt_now_ms();
    r->failures_in_a_row = r->recovered_ms > 0.0 && now - r->recovered_ms < 60000.0 ? r->failures_in_a_row + 1 : 1;
    if (r->failures_in_a_row > 2) {
        fprintf(stderr, "muzaiten-umber: the window failed again after it was reopened\n");
        return false;
    }
    r->recovered_ms = now;
    /* The video system outlives the old window, so events and clipboard stay. */
    const bool video = SDL_InitSubSystem(SDL_INIT_VIDEO);
    const bool offscreen = r->owns_sdl_video;
    close_host(r);
    if (offscreen) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    r->owns_sdl_video = false;
    r->logical_w = width;
    r->logical_h = height;
    r->image_backpressured = r->studio_retry = r->in_busy_streak = false;
    r->last_seen_busy_skips = r->last_seen_presented = 0U;
    r->last_seen_stale_drops = r->last_seen_present_wait_timeouts = 0U;

    mzt_backend_pref pref = r->failures_in_a_row > 1 ? MZT_BACKEND_CPU : r->pref;
    char why[256] = "the window did not open";
    bool ok = open_host(r, pref, offscreen) == USH_OK;
    if (!ok && pref != MZT_BACKEND_CPU) ok = open_host(r, MZT_BACKEND_CPU, offscreen) == USH_OK;
    ok = ok && adopt_host(r, offscreen, why, sizeof(why));
    if (video) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    if (!ok) {
        fprintf(stderr, "muzaiten-umber: could not reopen the window: %s\n", why);
        return false;
    }

    /* Icons keep their pixels. The interface sends covers again as it draws them. */
    for (uint32_t s = 1U; s <= (uint32_t)MZT_RENDERER_MAX_IMAGES; ++s) {
        mzt_renderer_image *img = &r->images[s];
        r->host_slot_lost[s] = r->host_slot_lost[s] || img->valid;
        if (!img->valid) continue;
        bool sent = false;
        if (img->rgba != NULL) {
            sent = renderer_upload_slot_pixels(r, s, img->width, img->height, img->rgba, img->flags);
            if (!sent && r->image_backpressured && ush_host_wait_idle(r->host) == USH_OK)
                sent = renderer_upload_slot_pixels(r, s, img->width, img->height, img->rgba, img->flags);
        }
        img->valid = sent;
    }
    r->image_backpressured = false;
    return true;
}

umber *mzt_renderer_measure_core(mzt_renderer *r) {
    if (r == NULL) return NULL;
    if (r->host != NULL) return r->measure_core;
    if (r->vk_active && r->vk_core != NULL) return r->vk_core;
    return r->measure_core;
}

bool mzt_renderer_text_hit(mzt_renderer *r, const char *text, uint32_t length, float size,
                           int weight, uint32_t family, float x, umber_text_hit_result *out) {
    if (r == NULL || out == NULL) return false;
    if (r->host != NULL) {
        /* Safe main-thread text geometry via measure_core while render thread owns vk_core/cpu. */
        return r->measure_core != NULL &&
               umber_text_hit(r->measure_core, text, length, size, weight, family, x, out);
    }
    if (r->vk_active && r->vk_core != NULL) {
        return umber_text_hit(r->vk_core, text, length, size, weight, family, x, out);
    }
    if (r->cpu != NULL) {
        return umber_cpu_text_hit(r->cpu, text, length, size, weight, family, x, out);
    }
    if (r->measure_core != NULL) {
        return umber_text_hit(r->measure_core, text, length, size, weight, family, x, out);
    }
    return false;
}

bool mzt_renderer_text_caret(mzt_renderer *r, const char *text, uint32_t length, float size,
                             int weight, uint32_t family, uint32_t byte_offset,
                             umber_text_caret_rect *out) {
    if (r == NULL || out == NULL) return false;
    if (r->host != NULL) {
        return r->measure_core != NULL &&
               umber_text_caret(r->measure_core, text, length, size, weight, family, byte_offset, out);
    }
    if (r->vk_active && r->vk_core != NULL) {
        return umber_text_caret(r->vk_core, text, length, size, weight, family, byte_offset, out);
    }
    if (r->cpu != NULL) {
        return umber_cpu_text_caret(r->cpu, text, length, size, weight, family, byte_offset, out);
    }
    if (r->measure_core != NULL) {
        return umber_text_caret(r->measure_core, text, length, size, weight, family, byte_offset, out);
    }
    return false;
}

uint32_t mzt_renderer_text_selection_rects(mzt_renderer *r, const char *text, uint32_t length,
                                           float size, int weight, uint32_t family,
                                           uint32_t start_byte, uint32_t end_byte,
                                           umber_text_sel_rect *out_rects, uint32_t capacity) {
    if (r == NULL) return 0U;
    if (r->host != NULL) {
        return r->measure_core != NULL
            ? umber_text_selection_rects(r->measure_core, text, length, size, weight, family,
                                         start_byte, end_byte, out_rects, capacity)
            : 0U;
    }
    if (r->vk_active && r->vk_core != NULL) {
        return umber_text_selection_rects(r->vk_core, text, length, size, weight, family,
                                          start_byte, end_byte, out_rects, capacity);
    }
    if (r->cpu != NULL) {
        return umber_cpu_text_selection_rects(r->cpu, text, length, size, weight, family,
                                              start_byte, end_byte, out_rects, capacity);
    }
    if (r->measure_core != NULL) {
        return umber_text_selection_rects(r->measure_core, text, length, size, weight, family,
                                          start_byte, end_byte, out_rects, capacity);
    }
    return 0U;
}

SDL_Window *mzt_renderer_window(mzt_renderer *r) {
    return r != NULL ? r->window : NULL;
}

void mzt_renderer_resize(mzt_renderer *r, int width, int height) {
    if (r == NULL || width <= 0 || height <= 0) return;
    if (r->host != NULL) {
        (void)ush_host_resize(r->host, width, height);
        refresh_window_metrics(r);
        return;
    }
    if (r->window != NULL) {
        refresh_window_metrics(r);
    } else {
        r->logical_w = width;
        r->logical_h = height;
        float raw_sx = (isfinite(r->scale_x) && r->scale_x > 0.0f) ? r->scale_x : 1.0f;
        float raw_sy = (isfinite(r->scale_y) && r->scale_y > 0.0f) ? r->scale_y : 1.0f;
        r->pixel_w = (int)lroundf((float)width * raw_sx);
        r->pixel_h = (int)lroundf((float)height * raw_sy);
        if (r->pixel_w < 1) r->pixel_w = 1;
        if (r->pixel_h < 1) r->pixel_h = 1;
        update_direct_text_scale_and_viewport(r, raw_sx, false, true);
        r->geometry_gen++;
    }
    if (!r->vk_target_is_window) {
        (void)ensure_rgba_buf(r, r->pixel_w, r->pixel_h);
    }
    if (r->vk_target != NULL) {
        (void)umber_target_resize(r->vk_target, r->pixel_w, r->pixel_h);
    }
}

void mzt_renderer_set_test_scale(mzt_renderer *r, float sx, float sy) {
    if (r == NULL || r->host != NULL) return;
    r->scale_x = (isfinite(sx) && sx > 0.0f) ? sx : 1.0f;
    r->scale_y = (isfinite(sy) && sy > 0.0f) ? sy : 1.0f;
    r->pixel_w = (int)lroundf((float)r->logical_w * r->scale_x);
    r->pixel_h = (int)lroundf((float)r->logical_h * r->scale_y);
    if (r->pixel_w < 1) r->pixel_w = 1;
    if (r->pixel_h < 1) r->pixel_h = 1;
    update_direct_text_scale_and_viewport(r, r->scale_x, true, true);
    r->geometry_gen++;
    if (!r->vk_target_is_window) {
        (void)ensure_rgba_buf(r, r->pixel_w, r->pixel_h);
    }
    if (r->vk_target != NULL) {
        (void)umber_target_resize(r->vk_target, r->pixel_w, r->pixel_h);
    }
}

void mzt_renderer_set_hidden(mzt_renderer *r, bool hidden) {
    if (r == NULL) return;
    r->hidden_by_app = hidden;
    if (r->host != NULL && r->window != NULL) {
        SDL_Event synth;
        memset(&synth, 0, sizeof(synth));
        synth.type = hidden ? SDL_EVENT_WINDOW_HIDDEN : SDL_EVENT_WINDOW_SHOWN;
        synth.window.windowID = SDL_GetWindowID(r->window);
        bool ignored = false;
        (void)ush_host_observe_window_event(r->host, &synth, &ignored);
    } else {
        if (hidden) r->direct_pending_retry = false;
    }
    rnd_vlog(r, "window %s", hidden ? "hidden (tray)" : "shown (tray)");
}

bool mzt_renderer_observe_window_event(mzt_renderer *r, const SDL_Event *ev, bool *out_needs_redraw) {
    if (out_needs_redraw != NULL) *out_needs_redraw = false;
    if (r == NULL || ev == NULL || r->window == NULL) return false;
    if (ev->type == SDL_EVENT_RENDER_TARGETS_RESET ||
        ev->type == SDL_EVENT_RENDER_DEVICE_RESET ||
        ev->type == SDL_EVENT_RENDER_DEVICE_LOST) {
        return r->host != NULL && ush_host_observe_window_event(r->host, ev, out_needs_redraw);
    }
    SDL_WindowID wid = SDL_GetWindowID(r->window);
    if (ev->type < SDL_EVENT_WINDOW_FIRST || ev->type > SDL_EVENT_WINDOW_LAST ||
        ev->window.windowID != wid) {
        return false;
    }

    bool needs_redraw = false;
    bool handled = false;
    if (r->host != NULL) {
        handled = ush_host_observe_window_event(r->host, ev, &needs_redraw);
        if (ev->type == SDL_EVENT_WINDOW_RESIZED ||
            ev->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
            ev->type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
            refresh_window_metrics(r);
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "metrics update: logical=%dx%d pixel=%dx%d scale=%.3fx%.3f text_scale=%.4f viewport=%.1fx%.1f gen=%llu",
                     r->logical_w, r->logical_h, r->pixel_w, r->pixel_h,
                     (double)r->scale_x, (double)r->scale_y, (double)r->text_scale,
                     (double)r->viewport_w, (double)r->viewport_h,
                     (unsigned long long)r->geometry_gen);
        } else if (ev->type == SDL_EVENT_WINDOW_OCCLUDED ||
                   ev->type == SDL_EVENT_WINDOW_HIDDEN ||
                   ev->type == SDL_EVENT_WINDOW_MINIMIZED) {
            rnd_vlog(r, "window paused (ev=0x%x drawable=%d)",
                     (unsigned)ev->type, ush_host_is_drawable(r->host) ? 1 : 0);
        } else if (ev->type == SDL_EVENT_WINDOW_SHOWN ||
                   ev->type == SDL_EVENT_WINDOW_RESTORED ||
                   ev->type == SDL_EVENT_WINDOW_EXPOSED ||
                   ev->type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "window resumed/focus-return (ev=0x%x drawable=%d)",
                     (unsigned)ev->type, ush_host_is_drawable(r->host) ? 1 : 0);
        } else if (ev->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            handled = true;
            rnd_vlog(r, "window focus lost");
        }
    } else {
        switch (ev->type) {
        case SDL_EVENT_WINDOW_OCCLUDED:
            r->direct_pending_retry = false;
            handled = true;
            rnd_vlog(r, "window occluded: pausing draws");
            break;
        case SDL_EVENT_WINDOW_HIDDEN:
            r->direct_pending_retry = false;
            handled = true;
            rnd_vlog(r, "window hidden: pausing draws");
            break;
        case SDL_EVENT_WINDOW_MINIMIZED:
            r->direct_pending_retry = false;
            handled = true;
            rnd_vlog(r, "window minimized: pausing draws");
            break;
        case SDL_EVENT_WINDOW_SHOWN:
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "window shown: forcing redraw");
            break;
        case SDL_EVENT_WINDOW_RESTORED:
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "window restored: forcing redraw");
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "window exposed: forcing redraw");
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "window focus gained: forcing redraw");
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            handled = true;
            rnd_vlog(r, "window focus lost");
            break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
            refresh_window_metrics_opts(r, ev->type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED);
            if (!r->vk_target_is_window) {
                (void)ensure_rgba_buf(r, r->pixel_w, r->pixel_h);
            }
            if (r->vk_target != NULL) {
                (void)umber_target_resize(r->vk_target, r->pixel_w, r->pixel_h);
            }
            needs_redraw = true;
            handled = true;
            rnd_vlog(r, "metrics update: logical=%dx%d pixel=%dx%d scale=%.3fx%.3f text_scale=%.4f viewport=%.1fx%.1f gen=%llu",
                     r->logical_w, r->logical_h, r->pixel_w, r->pixel_h,
                     (double)r->scale_x, (double)r->scale_y, (double)r->text_scale,
                     (double)r->viewport_w, (double)r->viewport_h,
                     (unsigned long long)r->geometry_gen);
            break;
        default:
            break;
        }
    }

    if (out_needs_redraw != NULL) *out_needs_redraw = needs_redraw;
    return handled;
}

bool mzt_renderer_is_drawable(const mzt_renderer *r) {
    if (r == NULL) return false;
    if (r->offscreen_only) return true;
    if (r->hidden_by_app) return false;
    if (r->host != NULL) {
        return ush_host_is_drawable(r->host);
    }
    if (r->window != NULL) {
        SDL_WindowFlags f = SDL_GetWindowFlags(r->window);
        if ((f & (SDL_WINDOW_OCCLUDED | SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) != 0U) {
            return false;
        }
    }
    return true;
}

bool mzt_renderer_has_pending_retry(const mzt_renderer *r) {
    if (r == NULL) return false;
    if (r->host != NULL) {
        return r->studio_retry || ush_host_has_pending_retry(r->host);
    }
    return r->direct_pending_retry;
}

bool mzt_renderer_last_was_busy(const mzt_renderer *r) {
    if (r == NULL) return false;
    if (r->host != NULL) {
        ush_host_stats st;
        memset(&st, 0, sizeof(st));
        ush_host_stats_get(r->host, &st);
        return st.last_busy;
    }
    return r->direct_last_busy;
}

bool mzt_renderer_uses_render_thread(const mzt_renderer *r) {
    return r != NULL && r->host != NULL;
}

void mzt_renderer_poll_stats(mzt_renderer *r) {
    if (r == NULL || r->host == NULL) return;
    ush_host_stats st;
    memset(&st, 0, sizeof(st));
    ush_host_stats_get(r->host, &st);

    if (st.busy_skips > r->last_seen_busy_skips) {
        uint64_t delta = st.busy_skips - r->last_seen_busy_skips;
        r->last_seen_busy_skips = st.busy_skips;
        r->in_busy_streak = true;
        rnd_vlog(r, "WSI busy-skip (+%llu, total=%llu, pending_retry=%d)",
                 (unsigned long long)delta, (unsigned long long)st.busy_skips,
                 ush_host_has_pending_retry(r->host) ? 1 : 0);
    }
    if (r->in_busy_streak && st.presented_frames > r->last_seen_presented) {
        r->in_busy_streak = false;
        rnd_vlog(r, "WSI busy-skip recovered (presented=%llu)",
                 (unsigned long long)st.presented_frames);
    }
    r->last_seen_presented = st.presented_frames;
    if (st.stale_frame_drops > r->last_seen_stale_drops) {
        uint64_t sdelta = st.stale_frame_drops - r->last_seen_stale_drops;
        r->last_seen_stale_drops = st.stale_frame_drops;
        rnd_vlog(r, "pre-acquire stale-frame drops (+%llu, total=%llu, geom_gen=%llu)",
                 (unsigned long long)sdelta, (unsigned long long)st.stale_frame_drops,
                 (unsigned long long)st.geometry_gen);
    }
    if (st.present_wait_timeouts > r->last_seen_present_wait_timeouts) {
        uint64_t tdelta = st.present_wait_timeouts - r->last_seen_present_wait_timeouts;
        r->last_seen_present_wait_timeouts = st.present_wait_timeouts;
        rnd_vlog(r, "present_wait2 timeout (+%llu, timeouts=%llu/%llu)",
                 (unsigned long long)tdelta,
                 (unsigned long long)st.present_wait_timeouts,
                 (unsigned long long)st.present_wait_calls);
    }
    if (st.active_glass_mode != r->last_logged_glass_mode) {
        rnd_vlog(r, "governor glass tier transition: %s -> %s (last_gpu=%.3fms overruns=%llu)",
                 glass_mode_label(r->last_logged_glass_mode),
                 glass_mode_label(st.active_glass_mode),
                 (double)st.last_gpu_ns / 1e6,
                 (unsigned long long)st.budget_overruns);
        r->last_logged_glass_mode = st.active_glass_mode;
    }
    if (st.vulkan_active) {
        r->timings.vk_frames = st.presented_frames;
    } else {
        r->timings.cpu_frames = st.presented_frames;
    }
}

static bool blit_rgba_to_sdl_window(SDL_Window *win, const uint8_t *rgba, int w, int h) {
    if (win == NULL || rgba == NULL) return true;
    SDL_Surface *surf = SDL_GetWindowSurface(win);
    if (surf == NULL) return false;
    int cw = w < surf->w ? w : surf->w;
    int ch = h < surf->h ? h : surf->h;
    if (cw <= 0 || ch <= 0) return true;
    if (!SDL_ConvertPixels(cw, ch, SDL_PIXELFORMAT_RGBA32, rgba, w * 4,
                           surf->format, surf->pixels, surf->pitch)) {
        return false;
    }
    return SDL_UpdateWindowSurface(win);
}

void mzt_renderer_set_studio_hooks(mzt_renderer *r, const mzt_ui *ui, mzt_studio_bridge *studio) {
#if MUZAITEN_UMBER_DEV_TOOLS
    if (r == NULL) return;
    r->hook_ui = ui;
    r->hook_studio = studio;
    if (r->vk_core != NULL) attach_vk_overlay(r);
#else
    (void)r;
    (void)ui;
    (void)studio;
#endif
}

void mzt_renderer_sync_studio_recording(mzt_renderer *r) {
#if MUZAITEN_UMBER_DEV_TOOLS
    if (r == NULL || r->vk_core == NULL) return;
    if (r->host != NULL && ush_host_wait_idle_timeout(r->host, MZT_STUDIO_IDLE_NS) != USH_OK) {
        r->studio_recording_pending = true;
        return;
    }
    r->studio_recording_pending = false;
    if (r->hook_studio != NULL && mzt_studio_bridge_needs_recording(r->hook_studio)) {
        umber_recording(r->vk_core,
                        UMBER_RECORD_ELEMENTS | UMBER_RECORD_PASSES | UMBER_RECORD_LENSES |
                        UMBER_RECORD_KINDS | UMBER_RECORD_VIEWPORT_AREA | UMBER_RECORD_DIAGNOSTICS);
    } else {
        umber_recording(r->vk_core, 0U);
    }
#else
    (void)r;
#endif
}

void mzt_renderer_set_inspector_parts(mzt_renderer *r, uint32_t parts, umber_inspector_heat heat) {
#if MUZAITEN_UMBER_DEV_TOOLS
    if (r == NULL || r->hook_studio == NULL) return;
    mzt_studio_bridge_set_inspector_parts(r->hook_studio, parts, heat);
    mzt_renderer_sync_studio_recording(r);
#else
    (void)r;
    (void)parts;
    (void)heat;
#endif
}

void mzt_renderer_set_glass_mode(mzt_renderer *r, umber_glass mode) {
    if (r == NULL) return;
    r->glass_mode = mode;
    r->explicit_glass_override = true;
    if (r->host != NULL) {
        ush_host_set_glass_mode(r->host, mode);
        r->last_logged_glass_mode = (int)mode;
    } else {
        direct_gov_forget_pending(r);
        if (r->vk_core != NULL) {
            umber_glass_mode(r->vk_core, mode);
            r->last_logged_glass_mode = (int)mode;
        }
    }
}

void mzt_renderer_clear_glass_override(mzt_renderer *r) {
    if (r == NULL) return;
    r->explicit_glass_override = false;
    r->glass_mode = UMBER_GLASS_FULL;
    if (r->host != NULL) {
        ush_host_clear_glass_override(r->host);
        r->last_logged_glass_mode = (int)UMBER_GLASS_FULL;
    } else {
        direct_gov_forget_pending(r);
        umber_gate_governor_config gcfg = umber_gate_governor_default_config();
        umber_gate_governor_init(&r->direct_governor, &gcfg);
        r->direct_governor_init = true;
        if (r->vk_core != NULL) {
            umber_glass_mode(r->vk_core, UMBER_GLASS_FULL);
        }
        r->last_logged_glass_mode = (int)UMBER_GLASS_FULL;
    }
}

void mzt_renderer_set_governor_enabled(mzt_renderer *r, bool enabled) {
    if (r == NULL) return;
    r->governor_enabled = enabled;
    if (r->host != NULL) {
        ush_host_set_governor_enabled(r->host, enabled);
        if (r->vk_active) {
            snprintf(r->device_desc, sizeof(r->device_desc),
                     "Vulkan (%s, render-thread, governor=%s)",
                     r->present_mode == USH_PRESENT_MAILBOX ? "mailbox" : "fifo",
                     ush_host_governor_enabled(r->host) ? "on" : "off");
        }
    } else {
        direct_gov_forget_pending(r);
        umber_gate_governor_config gcfg = umber_gate_governor_default_config();
        umber_gate_governor_init(&r->direct_governor, &gcfg);
        r->direct_governor_init = true;
        if (!enabled && !r->explicit_glass_override) {
            r->glass_mode = UMBER_GLASS_FULL;
            r->last_logged_glass_mode = (int)UMBER_GLASS_FULL;
            if (r->vk_core != NULL) {
                umber_glass_mode(r->vk_core, UMBER_GLASS_FULL);
            }
        }
    }
}

bool mzt_renderer_governor_enabled(const mzt_renderer *r) {
    if (r == NULL) return false;
    if (r->host != NULL) return ush_host_governor_enabled(r->host);
    return r->governor_enabled;
}

static bool capture_host_rgba(mzt_renderer *r, const umber_frame *frame) {
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    bool ok = ush_host_capture_rgba_timeout(r->host, frame, MZT_CAPTURE_TIMEOUT_NS,
                                            &rgba, &w, &h) == USH_OK &&
              rgba != NULL && w > 0 && h > 0 && ensure_rgba_buf(r, w, h);
    if (ok) {
        memcpy(r->rgba_buf, rgba, (size_t)w * (size_t)h * 4U);
        r->captured_width = w;
        r->captured_height = h;
    }
    free(rgba);
    return ok;
}

static bool draw_internal(mzt_renderer *r, const umber_frame *frame,
                          const ush_geometry_snapshot *geom, bool capture,
                          bool is_meaningful, bool skip_overlay) {
    if (r == NULL || frame == NULL) return false;
    double t0 = mzt_now_ms();
    bool ok = false;
    bool blitted = false;
    bool prev_sup = r->suppress_overlay;
    r->suppress_overlay = skip_overlay;

    if (r->host != NULL) {
        ush_geometry_snapshot local_geom;
        const ush_geometry_snapshot *submit_geom = geom;
        bool drawable = submit_geom != NULL ? mzt_renderer_is_drawable(r)
                                            : mzt_renderer_begin_frame(r, &local_geom);
        if (submit_geom == NULL) submit_geom = &local_geom;
        r->studio_retry = false;
#if MUZAITEN_UMBER_DEV_TOOLS
        bool has_studio_ov = !skip_overlay && r->hook_studio != NULL &&
                             mzt_studio_bridge_has_overlay(r->hook_studio);
        if (!capture && drawable && r->studio_recording_pending) {
            mzt_renderer_sync_studio_recording(r);
        }
#endif
        if (!drawable && !capture) {
            r->suppress_overlay = prev_sup;
            return true;
#if MUZAITEN_UMBER_DEV_TOOLS
        } else if (has_studio_ov &&
                   (!r->vk_active || !mzt_studio_bridge_needs_recording(r->hook_studio))) {
            /* Pin-only overlays need no Vulkan record. Queue them with the frame so
             * a late or retried present draws the same card after a clean capture. */
            uint32_t cap_cmds = frame->count + 1024U;
            uint32_t clip_cap = frame->clip_count + 64U;
            size_t tcap = 65536U;
            umber_command *tmp_cmds = (umber_command *)malloc((size_t)cap_cmds * sizeof(*tmp_cmds));
            int32_t *tmp_clips = (int32_t *)malloc((size_t)clip_cap * 4U * sizeof(int32_t));
            char *tmp_txt = (char *)malloc(tcap);
            if (tmp_cmds != NULL && tmp_clips != NULL && tmp_txt != NULL) {
                if (frame->count > 0U && frame->commands != NULL) {
                    memcpy(tmp_cmds, frame->commands, (size_t)frame->count * sizeof(*tmp_cmds));
                }
                if (frame->clip_count > 0U && frame->clips != NULL) {
                    memcpy(tmp_clips, frame->clips, (size_t)frame->clip_count * 4U * sizeof(int32_t));
                }
                uint32_t cnt = frame->count;
                uint32_t ccnt = frame->clip_count;
                size_t tused = 0U;
                int ov_pw = submit_geom->pixel_w > 0 ? submit_geom->pixel_w : r->pixel_w;
                int ov_ph = submit_geom->pixel_h > 0 ? submit_geom->pixel_h : r->pixel_h;
                if (mzt_studio_bridge_emit_canvas_overlay(r->hook_studio, r->hook_ui,
                                                          ov_pw, ov_ph,
                                                          &tmp_cmds, &cnt, &cap_cmds,
                                                          &tmp_clips, &ccnt, &clip_cap,
                                                          &tmp_txt, &tused, &tcap)) {
                    umber_frame ov_frame = *frame;
                    ov_frame.commands = tmp_cmds;
                    ov_frame.count = cnt;
                    ov_frame.clips = tmp_clips;
                    ov_frame.clip_count = ccnt;
                    ok = capture ? capture_host_rgba(r, &ov_frame)
                                 : ush_host_submit_frame_for_geometry(r->host, &ov_frame, submit_geom) == USH_OK;
                }
            }
            free(tmp_txt);
            free(tmp_clips);
            free(tmp_cmds);
#endif
        } else if (capture) {
            ok = capture_host_rgba(r, frame);
        } else {
#if MUZAITEN_UMBER_DEV_TOOLS
            bool try_overlay = has_studio_ov && r->host_overlay != NULL;
            bool armed = try_overlay && ush_host_wait_idle_timeout(r->host, MZT_STUDIO_IDLE_NS) == USH_OK;
            if (armed) {
                mzt_studio_bridge_prepare_vk_overlay(r->hook_studio, r->hook_ui, r->pixel_w, r->pixel_h);
                atomic_store(&r->host_overlay->state, MZT_OVERLAY_ARMED);
            }
#endif
            ok = (ush_host_submit_frame_for_geometry(r->host, frame, submit_geom) == USH_OK);
#if MUZAITEN_UMBER_DEV_TOOLS
            if (armed) {
                (void)ush_host_wait_idle_timeout(r->host, MZT_STUDIO_IDLE_NS);
                /* Revoke an unused lease. An entered callback owns Studio until it releases it. */
                mzt_overlay_state expected = MZT_OVERLAY_ARMED;
                bool unused = atomic_compare_exchange_strong(&r->host_overlay->state, &expected, MZT_OVERLAY_CLOSED);
                r->studio_retry = unused && ok;
            } else if (try_overlay) {
                r->studio_retry = ok;
            }
#endif
        }
        mzt_renderer_poll_stats(r);
    } else if (r->vk_active && r->vk_core != NULL && r->vk_target != NULL) {
        bool need_readback = capture || (!r->vk_target_is_window && r->window != NULL);
        bool want_gov = (r->governor_enabled && r->direct_governor_init && !r->explicit_glass_override);
        umber_record *rec = NULL;
        const umber_record *studio_rec = NULL;
        bool want_rec = false;
#if MUZAITEN_UMBER_DEV_TOOLS
        want_rec = (!skip_overlay && r->hook_studio != NULL &&
                    mzt_studio_bridge_needs_recording(r->hook_studio));
        rec = want_rec ? &r->last_record : NULL;
        studio_rec = rec;
#endif
        if (r->vk_target_is_window) {
            uint32_t flags = 0U;
            if (capture) {
                direct_gov_forget_pending(r);
                umber_record *draw_rec = rec != NULL ? rec : &r->direct_wsi_record;
                if (rec != NULL && draw_rec == rec) {
                    umber_forget_record(r->vk_core, rec);
                }
                memset(draw_rec, 0, sizeof(*draw_rec));
                int cap_fmt = umber_vulkan_capture_presented(r->vk_target);
                if (cap_fmt == 0) {
                    umber_target_capture(r->vk_target);
                }
                ok = umber_draw(r->vk_core, r->vk_target, frame, draw_rec) != 0;
                if (ok) {
                    ok = umber_finish(r->vk_core, draw_rec) != 0;
                }
                flags = draw_rec->flags;
                if (!ok) umber_forget_record(r->vk_core, draw_rec);
                if (ok) {
                    if (want_gov && draw_rec != NULL) {
                        direct_gov_observe(r, draw_rec, draw_rec->lenses);
                    }
                    int cw = 0, ch = 0;
                    if (umber_target_captured(r->vk_target, &cw, &ch) &&
                        cw > 0 && ch > 0 && ensure_rgba_buf(r, cw, ch) &&
                        umber_target_read(r->vk_target, r->rgba_buf, r->rgba_cap)) {
                        if (cap_fmt == (int)VK_FORMAT_B8G8R8A8_UNORM ||
                            cap_fmt == (int)VK_FORMAT_B8G8R8A8_SRGB) {
                            swizzle_bgra_to_rgba(r->rgba_buf, cw, ch);
                        }
                        unpremultiply_rgba(r->rgba_buf, cw, ch);
                        r->captured_width = cw;
                        r->captured_height = ch;
                    }
                }
            } else {
                umber_record *draw_rec = rec != NULL ? rec : &r->direct_wsi_record;
                int gov_slot = -1;
                if (want_gov) {
                    direct_gov_poll(r);
                    if (!want_rec) {
                        for (int i = 0; i < 2; ++i) {
                            int slot = (r->direct_gov_next + i) & 1;
                            if (!r->direct_gov_pending[slot]) {
                                gov_slot = slot;
                                draw_rec = &r->direct_gov_records[slot];
                                break;
                            }
                        }
                    }
                }
                if (rec != NULL && draw_rec == rec) {
                    umber_forget_record(r->vk_core, rec);
                }
                memset(draw_rec, 0, sizeof(*draw_rec));
                ok = umber_draw(r->vk_core, r->vk_target, frame, draw_rec) != 0;
                flags = draw_rec->flags;
                if (gov_slot >= 0 && ok && umber_vulkan_window_presented(r->vk_target) != 0 &&
                    (flags & (UMBER_RECORD_SKIPPED | UMBER_RECORD_OUT_OF_DATE)) == 0U) {
                    r->direct_gov_pending[gov_slot] = true;
                    r->direct_gov_lenses[gov_slot] = draw_rec->lenses;
                    r->direct_gov_next = (gov_slot + 1) & 1;
                }
                studio_rec = ok && want_rec ? draw_rec : NULL;
                if (studio_rec == NULL && (gov_slot < 0 || !r->direct_gov_pending[gov_slot])) {
                    umber_forget_record(r->vk_core, draw_rec);
                }
            }
            int presented = umber_vulkan_window_presented(r->vk_target);
            bool busy = (flags & UMBER_RECORD_BUSY) != 0U || umber_vulkan_window_busy(r->vk_target) != 0;
            bool skipped = (flags & (UMBER_RECORD_SKIPPED | UMBER_RECORD_OUT_OF_DATE)) != 0U;
            r->direct_last_presented = presented != 0 && !skipped;
            r->direct_last_busy = busy;
            if (busy) {
                r->direct_pending_retry = true;
                r->in_busy_streak = true;
                r->last_seen_busy_skips++;
                rnd_vlog(r, "direct WSI busy-skip (total=%llu)",
                         (unsigned long long)r->last_seen_busy_skips);
            } else if (r->direct_last_presented) {
                if (r->in_busy_streak) {
                    r->in_busy_streak = false;
                    rnd_vlog(r, "direct WSI busy-skip recovered");
                }
                r->direct_pending_retry = false;
            } else {
                r->direct_pending_retry = skipped || ok;
            }
        } else {
            umber_record *draw_rec = rec != NULL ? rec : (want_gov ? &r->direct_gov_records[0] : NULL);
            if (draw_rec != NULL) {
                if (rec != NULL && draw_rec == rec) {
                    umber_forget_record(r->vk_core, rec);
                }
                memset(draw_rec, 0, sizeof(*draw_rec));
            }
            if (need_readback) umber_target_capture(r->vk_target);
            ok = umber_draw(r->vk_core, r->vk_target, frame, draw_rec) != 0;
            if (ok && (need_readback || draw_rec != NULL)) {
                ok = umber_finish(r->vk_core, draw_rec) != 0;
            }
            if (!ok && draw_rec != NULL) {
                umber_forget_record(r->vk_core, draw_rec);
            }
            if (ok && want_gov && draw_rec != NULL) {
                direct_gov_observe(r, draw_rec, draw_rec->lenses);
            }
            if (ok && need_readback && ensure_rgba_buf(r, r->pixel_w, r->pixel_h)) {
                if (!umber_target_read(r->vk_target, r->rgba_buf, r->rgba_cap)) {
                    ok = false;
                } else {
                    unpremultiply_rgba(r->rgba_buf, r->pixel_w, r->pixel_h);
                    r->captured_width = r->pixel_w;
                    r->captured_height = r->pixel_h;
                    if (r->window != NULL && !r->window_is_vulkan_wsi) {
                        blitted = blit_rgba_to_sdl_window(r->window, r->rgba_buf, r->pixel_w, r->pixel_h);
                    }
                }
            }
        }
#if MUZAITEN_UMBER_DEV_TOOLS
        if (ok && studio_rec != NULL && r->hook_studio != NULL) {
            if (studio_rec != &r->last_record && studio_rec->draws > 0U) {
                umber_forget_record(r->vk_core, &r->last_record);
                r->last_record = *studio_rec;
            }
            umber_diagnostics diag;
            memset(&diag, 0, sizeof(diag));
            int has_diag = umber_frame_diagnostics(r->vk_core, studio_rec, &diag);
            const uint32_t *ov_ids = NULL;
            uint32_t ov_count = 0U;
            (void)umber_overflow_elements(r->vk_core, studio_rec, &ov_ids, &ov_count);
            umber_studio_update_diagnostics(mzt_studio_bridge_ctx(r->hook_studio), studio_rec,
                                            has_diag ? &diag : NULL, ov_count);
        }
#endif
        (void)studio_rec;
        (void)want_rec;
        if (ok && (!r->vk_target_is_window || r->direct_last_presented)) {
            r->timings.vk_frames++;
        }
    } else if (r->cpu != NULL) {
        if (!ensure_rgba_buf(r, r->pixel_w, r->pixel_h)) {
            r->suppress_overlay = prev_sup;
            return false;
        }
#if MUZAITEN_UMBER_DEV_TOOLS
        bool has_studio_ov = !skip_overlay && r->hook_studio != NULL &&
                             mzt_studio_bridge_has_overlay(r->hook_studio);
        if (has_studio_ov) {
            uint32_t cap_cmds = frame->count + 1024U;
            uint32_t clip_cap = frame->clip_count + 64U;
            size_t tcap = 65536U;
            umber_command *tmp_cmds = (umber_command *)malloc((size_t)cap_cmds * sizeof(*tmp_cmds));
            int32_t *tmp_clips = (int32_t *)malloc((size_t)clip_cap * 4U * sizeof(int32_t));
            char *tmp_txt = (char *)malloc(tcap);
            if (tmp_cmds != NULL && tmp_clips != NULL && tmp_txt != NULL) {
                if (frame->count > 0U && frame->commands != NULL) {
                    memcpy(tmp_cmds, frame->commands, (size_t)frame->count * sizeof(*tmp_cmds));
                }
                if (frame->clip_count > 0U && frame->clips != NULL) {
                    memcpy(tmp_clips, frame->clips, (size_t)frame->clip_count * 4U * sizeof(int32_t));
                }
                uint32_t cnt = frame->count;
                uint32_t ccnt = frame->clip_count;
                size_t tused = 0U;
                (void)mzt_studio_bridge_emit_canvas_overlay(r->hook_studio, r->hook_ui,
                                                         r->pixel_w, r->pixel_h,
                                                         &tmp_cmds, &cnt, &cap_cmds,
                                                         &tmp_clips, &ccnt, &clip_cap,
                                                         &tmp_txt, &tused, &tcap);
                umber_frame ov_frame = *frame;
                ov_frame.commands = tmp_cmds;
                ov_frame.count = cnt;
                ov_frame.clips = tmp_clips;
                ov_frame.clip_count = ccnt;
                ok = umber_cpu_draw(r->cpu, &ov_frame, r->rgba_buf, r->pixel_w, r->pixel_h);
            } else {
                ok = umber_cpu_draw(r->cpu, frame, r->rgba_buf, r->pixel_w, r->pixel_h);
            }
            free(tmp_txt);
            free(tmp_clips);
            free(tmp_cmds);
        } else {
            ok = umber_cpu_draw(r->cpu, frame, r->rgba_buf, r->pixel_w, r->pixel_h);
        }
#else
        ok = umber_cpu_draw(r->cpu, frame, r->rgba_buf, r->pixel_w, r->pixel_h);
#endif
        if (ok) {
            r->captured_width = r->pixel_w;
            r->captured_height = r->pixel_h;
            if (r->window != NULL && !skip_overlay) {
                blitted = blit_rgba_to_sdl_window(r->window, r->rgba_buf, r->pixel_w, r->pixel_h);
            }
            r->timings.cpu_frames++;
        }
    }

    r->suppress_overlay = prev_sup;
    if (ok && r->host == NULL && !skip_overlay && !capture &&
        (blitted || (r->vk_target_is_window && r->direct_last_presented && !r->direct_last_busy))) {
        ++r->direct_window_submissions;
    }
    bool counted = ok && !skip_overlay &&
                   (r->host != NULL || !r->vk_target_is_window || r->direct_last_presented);
    if (counted) {
        double now = mzt_now_ms();
        r->timings.last_draw_ms = now - t0;
        r->timings.frames_presented++;
        if (r->timings.first_frame_ms == 0.0) {
            r->timings.first_frame_ms = now;
        }
        if (is_meaningful && r->timings.first_meaningful_frame_ms == 0.0) {
            r->timings.first_meaningful_frame_ms = now;
        }
    }
    return ok;
}

bool mzt_renderer_draw(mzt_renderer *r, const umber_frame *frame, bool capture, bool is_meaningful) {
    return draw_internal(r, frame, NULL, capture, is_meaningful, false);
}

bool mzt_renderer_draw_for_geometry(mzt_renderer *r, const umber_frame *frame,
                                    const ush_geometry_snapshot *geom,
                                    bool capture, bool is_meaningful) {
    return draw_internal(r, frame, geom, capture, is_meaningful, false);
}

bool mzt_renderer_draw_clean(mzt_renderer *r, const umber_frame *frame, bool capture) {
    return draw_internal(r, frame, NULL, capture, false, true);
}

bool mzt_renderer_save_umbf(const mzt_renderer *r, const umber_frame *frame,
                            const mzt_ui *ui, const char *path, char *why, size_t why_size) {
#if MUZAITEN_UMBER_DEV_TOOLS
    (void)ui;
    if (r == NULL || frame == NULL || path == NULL || path[0] == '\0') {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "invalid umbf arguments");
        return false;
    }
    const char *slash = strrchr(path, '/');
    if (slash != NULL && slash > path) {
        char dir[PATH_MAX];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir)) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
            mkdir_p(dir);
        }
    }

    /* Collect unique semantic element names for autopsy reports (dynamically grown, zero fixed cap). */
    umber_capture_name *names = NULL;
    char (*name_bufs)[64] = NULL;
    uint32_t name_count = 0U;
    uint32_t name_cap = 0U;
    for (uint32_t i = 0U; i < frame->count; ++i) {
        uint32_t elem = frame->commands[i].element;
        if (elem == 0U) continue;
        bool seen = false;
        for (uint32_t j = 0U; j < name_count; ++j) {
            if (names[j].element == elem) { seen = true; break; }
        }
        if (seen) continue;
        if (name_count >= name_cap) {
            uint32_t ncap = name_cap == 0U ? 256U : name_cap * 2U;
            umber_capture_name *nn = (umber_capture_name *)realloc(names, (size_t)ncap * sizeof(*nn));
            char (*nb)[64] = (char (*)[64])realloc(name_bufs, (size_t)ncap * sizeof(*nb));
            if (nn == NULL || nb == NULL) {
                if (nn != NULL) names = nn;
                if (nb != NULL) name_bufs = nb;
                break;
            }
            names = nn;
            name_bufs = nb;
            name_cap = ncap;
            for (uint32_t k = 0U; k < name_count; ++k) {
                names[k].name = name_bufs[k];
            }
        }
        (void)mzt_ui_node_label((uint64_t)elem, name_bufs[name_count], sizeof(name_bufs[name_count]));
        names[name_count].element = elem;
        names[name_count].name = name_bufs[name_count];
        name_count++;
    }

    /* Filter capture faces to font groups and Unicode scripts referenced by frame->commands.
     * Group 0 base sans/mono faces are always included; script fallback faces (CJK, Thai,
     * Arabic, Devanagari, Hebrew, Symbols, Emoji) are embedded only when their script appears. */
    bool group_used[16];
    uint32_t group_scripts[16];
    memset(group_used, 0, sizeof(group_used));
    memset(group_scripts, 0, sizeof(group_scripts));
    group_used[0] = true;
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT) continue;
        int grp = 0;
        for (int f = 0; f < r->face_count; ++f) {
            if (r->faces[f].family == (int)cmd->ref) {
                grp = r->faces[f].group;
                break;
            }
        }
        if (grp < 0 || grp >= 16) grp = 0;
        group_used[grp] = true;
        if (cmd->text != NULL && cmd->length > 0U) {
            uint32_t k = 0U;
            while (k < cmd->length) {
                unsigned char b0 = (unsigned char)cmd->text[k];
                uint32_t cp = b0;
                uint32_t adv = 1U;
                if (b0 >= 0xF0U && k + 3U < cmd->length) {
                    cp = ((uint32_t)(b0 & 0x07U) << 18) |
                         ((uint32_t)((unsigned char)cmd->text[k + 1U] & 0x3FU) << 12) |
                         ((uint32_t)((unsigned char)cmd->text[k + 2U] & 0x3FU) << 6) |
                         (uint32_t)((unsigned char)cmd->text[k + 3U] & 0x3FU);
                    adv = 4U;
                } else if (b0 >= 0xE0U && k + 2U < cmd->length) {
                    cp = ((uint32_t)(b0 & 0x0FU) << 12) |
                         ((uint32_t)((unsigned char)cmd->text[k + 1U] & 0x3FU) << 6) |
                         (uint32_t)((unsigned char)cmd->text[k + 2U] & 0x3FU);
                    adv = 3U;
                } else if (b0 >= 0xC0U && k + 1U < cmd->length) {
                    cp = ((uint32_t)(b0 & 0x1FU) << 6) |
                         (uint32_t)((unsigned char)cmd->text[k + 1U] & 0x3FU);
                    adv = 2U;
                }
                if ((cp >= 0x1100U && cp <= 0x11FFU) || (cp >= 0x2E80U && cp <= 0xA4CFU) ||
                    (cp >= 0xAC00U && cp <= 0xD7AFU) || (cp >= 0xF900U && cp <= 0xFAFFU) ||
                    (cp >= 0xFE30U && cp <= 0xFE4FU) || (cp >= 0xFF00U && cp <= 0xFFEFU) ||
                    (cp >= 0x20000U && cp <= 0x3FFFFU)) {
                    group_scripts[grp] |= MZT_SCRIPT_CJK;
                } else if (cp >= 0x0E00U && cp <= 0x0E7FU) {
                    group_scripts[grp] |= MZT_SCRIPT_THAI;
                } else if ((cp >= 0x0600U && cp <= 0x06FFU) || (cp >= 0x0750U && cp <= 0x077FU) ||
                           (cp >= 0x08A0U && cp <= 0x08FFU) || (cp >= 0xFB50U && cp <= 0xFDFFU) ||
                           (cp >= 0xFE70U && cp <= 0xFEFFU)) {
                    group_scripts[grp] |= MZT_SCRIPT_ARABIC;
                } else if ((cp >= 0x0900U && cp <= 0x097FU) || (cp >= 0xA8E0U && cp <= 0xA8FFU)) {
                    group_scripts[grp] |= MZT_SCRIPT_DEVANAGARI;
                } else if ((cp >= 0x0590U && cp <= 0x05FFU) || (cp >= 0xFB1DU && cp <= 0xFB4FU)) {
                    group_scripts[grp] |= MZT_SCRIPT_HEBREW;
                } else if ((cp >= 0x1F000U && cp <= 0x1FFFFU) || cp == 0xFE0FU) {
                    group_scripts[grp] |= MZT_SCRIPT_EMOJI;
                } else if (cp >= 0x2600U && cp <= 0x27BFU) {
                    group_scripts[grp] |= (MZT_SCRIPT_SYMBOLS | MZT_SCRIPT_EMOJI);
                } else if (cp >= 0x2070U && cp <= 0x2BFFU) {
                    group_scripts[grp] |= MZT_SCRIPT_SYMBOLS;
                }
                k += adv;
            }
        }
    }

    umber_face filtered_faces[MZT_MAX_FACES];
    uint32_t filtered_face_count = 0U;
    for (int f = 0; f < r->face_count && filtered_face_count < (uint32_t)MZT_MAX_FACES; ++f) {
        int grp = r->faces[f].group;
        if (grp < 0 || grp >= 16 || !group_used[grp]) continue;
        uint32_t smask = r->face_script_masks[f];
        if (smask != MZT_SCRIPT_BASE && (smask & group_scripts[grp]) == 0U) continue;
        filtered_faces[filtered_face_count++] = r->faces[f];
    }

    /* Collect referenced images so UMBF v4 captures replay self-contained with all icons/art */
    umber_capture_image *cap_images = (umber_capture_image *)calloc((size_t)MZT_RENDERER_MAX_IMAGES,
                                                                    sizeof(*cap_images));
    uint8_t **rehydrated_bufs = (uint8_t **)calloc((size_t)MZT_RENDERER_MAX_IMAGES,
                                                   sizeof(*rehydrated_bufs));
    uint32_t cap_image_count = 0U;
    uint32_t rehydrated_count = 0U;
    bool img_seen[MZT_RENDERER_MAX_IMAGES + 1];
    memset(img_seen, 0, sizeof(img_seen));
    if (cap_images != NULL && rehydrated_bufs != NULL) {
        for (uint32_t i = 0U; i < frame->count; ++i) {
            if (frame->commands[i].kind != UMBER_IMAGE) continue;
            uint32_t slot = frame->commands[i].ref;
            if (slot < 1U || slot > (uint32_t)MZT_RENDERER_MAX_IMAGES || img_seen[slot]) continue;
            const mzt_renderer_image *img = &r->images[slot];
            if (!img->valid || img->width <= 0 || img->height <= 0) continue;
            if (img->rgba != NULL) {
                img_seen[slot] = true;
                cap_images[cap_image_count].ref = slot;
                cap_images[cap_image_count].width = img->width;
                cap_images[cap_image_count].height = img->height;
                cap_images[cap_image_count].rgba = img->rgba;
                cap_image_count++;
            } else if ((is_cover_image_slot(slot) || (img->flags & (uint32_t)UMBER_IMAGE_VOLATILE) != 0U) &&
                       r->cover_rehydrate != NULL) {
                int rw = 0, rh = 0;
                uint8_t *tmp = r->cover_rehydrate(r->cover_rehydrate_ctx, slot, &rw, &rh);
                if (tmp != NULL && rw > 0 && rh > 0) {
                    img_seen[slot] = true;
                    rehydrated_bufs[rehydrated_count++] = tmp;
                    cap_images[cap_image_count].ref = slot;
                    cap_images[cap_image_count].width = rw;
                    cap_images[cap_image_count].height = rh;
                    cap_images[cap_image_count].rgba = tmp;
                    cap_image_count++;
                } else {
                    free(tmp);
                }
            }
        }
    }

    umber_capture cap;
    memset(&cap, 0, sizeof(cap));
    cap.width = r->pixel_w;
    cap.height = r->pixel_h;
    cap.faces = filtered_face_count > 0U ? filtered_faces : r->faces;
    cap.face_count = filtered_face_count > 0U ? filtered_face_count : (uint32_t)r->face_count;
    cap.images = cap_image_count > 0U ? cap_images : NULL;
    cap.image_count = cap_image_count;
    cap.names = names;
    cap.name_count = name_count;
    cap.frames = frame;
    cap.frame_count = 1U;
    bool ok = umber_capture_write(path, &cap, why, why_size) != 0;
    for (uint32_t k = 0U; k < rehydrated_count; ++k) {
        free(rehydrated_bufs[k]);
    }
    free(rehydrated_bufs);
    free(cap_images);
    free(names);
    free(name_bufs);
    return ok;
#else
    (void)r;
    (void)frame;
    (void)ui;
    (void)path;
    if (why != NULL && why_size > 0U) {
        snprintf(why, why_size, "UMBF capture disabled in this build");
    }
    return false;
#endif
}

bool mzt_renderer_save_png(const mzt_renderer *r, const char *path, char *why, size_t why_size) {
    if (r == NULL || path == NULL || r->rgba_buf == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "no captured pixels");
        return false;
    }

    /* Ensure parent directory exists */
    const char *slash = strrchr(path, '/');
    if (slash != NULL && slash > path) {
        char dir[PATH_MAX];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir)) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
            mkdir_p(dir);
        }
    }

    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "fopen(%s): %s", path, strerror(errno));
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (png == NULL) {
        fclose(fp);
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "png_create_write_struct failed");
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (info == NULL) {
        png_destroy_write_struct(&png, NULL);
        fclose(fp);
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "png_create_info_struct failed");
        return false;
    }
    png_bytep *volatile rows = NULL;
    if (setjmp(png_jmpbuf(png)) != 0) {
        free(rows);
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "libpng write error");
        return false;
    }

    int save_w = r->captured_width > 0 ? r->captured_width : r->pixel_w;
    int save_h = r->captured_height > 0 ? r->captured_height : r->pixel_h;
    png_init_io(png, fp);
    png_set_IHDR(png, info, (png_uint_32)save_w, (png_uint_32)save_h,
                 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    rows = (png_bytep *)malloc((size_t)save_h * sizeof(*rows));
    if (rows == NULL) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "out of memory");
        return false;
    }
    for (int y = 0; y < save_h; ++y) {
        rows[y] = (png_bytep)(r->rgba_buf + (size_t)y * (size_t)save_w * 4U);
    }
    png_write_image(png, rows);
    png_write_end(png, NULL);
    free(rows);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    return true;
}

#if defined(MUZAITEN_HAVE_JXL) && MUZAITEN_HAVE_JXL
#ifndef MUZAITEN_JXL_SONAME
#define MUZAITEN_JXL_SONAME "libjxl.so"
#endif
#ifndef MUZAITEN_JXL_THREADS_SONAME
#define MUZAITEN_JXL_THREADS_SONAME "libjxl_threads.so"
#endif

typedef struct mzt_jxl_enc_api {
    void *jxl_h;
    void *threads_h;
    JxlEncoder *(*encoder_create)(const JxlMemoryManager *);
    void (*encoder_destroy)(JxlEncoder *);
    JxlEncoderStatus (*set_parallel_runner)(JxlEncoder *, JxlParallelRunner, void *);
    void (*init_basic_info)(JxlBasicInfo *);
    JxlEncoderStatus (*set_basic_info)(JxlEncoder *, const JxlBasicInfo *);
    void (*set_srgb)(JxlColorEncoding *, JXL_BOOL);
    JxlEncoderStatus (*set_color_encoding)(JxlEncoder *, const JxlColorEncoding *);
    JxlEncoderFrameSettings *(*frame_settings_create)(JxlEncoder *, const JxlEncoderFrameSettings *);
    JxlEncoderStatus (*set_frame_lossless)(JxlEncoderFrameSettings *, JXL_BOOL);
    JxlEncoderStatus (*set_frame_distance)(JxlEncoderFrameSettings *, float);
    JxlEncoderStatus (*frame_settings_set_option)(JxlEncoderFrameSettings *, JxlEncoderFrameSettingId, int64_t);
    JxlEncoderStatus (*add_image_frame)(const JxlEncoderFrameSettings *, const JxlPixelFormat *, const void *, size_t);
    void (*close_input)(JxlEncoder *);
    JxlEncoderStatus (*process_output)(JxlEncoder *, uint8_t **, size_t *);
    void *(*runner_create)(const JxlMemoryManager *);
    void (*runner_destroy)(void *);
    uint32_t (*runner_suggest_threads)(uint64_t, uint64_t);
    void (*runner_set_threads)(void *, size_t);
    JxlParallelRunner runner_fn;
} mzt_jxl_enc_api;

static bool mzt_dl_bind(void *h, const char *name, void *slot, size_t sz) {
    void *sym = dlsym(h, name);
    if (sym == NULL) return false;
    memcpy(slot, &sym, sz);
    return true;
}

static bool mzt_jxl_enc_open(mzt_jxl_enc_api *api, char *why, size_t why_size) {
    memset(api, 0, sizeof(*api));
    api->jxl_h = dlopen(MUZAITEN_JXL_SONAME, RTLD_LAZY | RTLD_LOCAL);
    if (api->jxl_h == NULL) {
        if (why != NULL && why_size > 0U) {
            snprintf(why, why_size, "JPEG XL capture unavailable: failed to load %s (rebuild Muzaiten against installed libjxl)",
                     MUZAITEN_JXL_SONAME);
        }
        return false;
    }
    api->threads_h = dlopen(MUZAITEN_JXL_THREADS_SONAME, RTLD_LAZY | RTLD_LOCAL);
    if (api->threads_h == NULL) {
        dlclose(api->jxl_h);
        api->jxl_h = NULL;
        if (why != NULL && why_size > 0U) {
            snprintf(why, why_size, "JPEG XL capture unavailable: failed to load %s (rebuild Muzaiten against installed libjxl)",
                     MUZAITEN_JXL_THREADS_SONAME);
        }
        return false;
    }
    bool ok =
        mzt_dl_bind(api->jxl_h, "JxlEncoderCreate", &api->encoder_create, sizeof(api->encoder_create)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderDestroy", &api->encoder_destroy, sizeof(api->encoder_destroy)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderSetParallelRunner", &api->set_parallel_runner, sizeof(api->set_parallel_runner)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderInitBasicInfo", &api->init_basic_info, sizeof(api->init_basic_info)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderSetBasicInfo", &api->set_basic_info, sizeof(api->set_basic_info)) &&
        mzt_dl_bind(api->jxl_h, "JxlColorEncodingSetToSRGB", &api->set_srgb, sizeof(api->set_srgb)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderSetColorEncoding", &api->set_color_encoding, sizeof(api->set_color_encoding)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderFrameSettingsCreate", &api->frame_settings_create, sizeof(api->frame_settings_create)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderSetFrameLossless", &api->set_frame_lossless, sizeof(api->set_frame_lossless)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderSetFrameDistance", &api->set_frame_distance, sizeof(api->set_frame_distance)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderFrameSettingsSetOption", &api->frame_settings_set_option, sizeof(api->frame_settings_set_option)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderAddImageFrame", &api->add_image_frame, sizeof(api->add_image_frame)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderCloseInput", &api->close_input, sizeof(api->close_input)) &&
        mzt_dl_bind(api->jxl_h, "JxlEncoderProcessOutput", &api->process_output, sizeof(api->process_output)) &&
        mzt_dl_bind(api->threads_h, "JxlResizableParallelRunnerCreate", &api->runner_create, sizeof(api->runner_create)) &&
        mzt_dl_bind(api->threads_h, "JxlResizableParallelRunnerDestroy", &api->runner_destroy, sizeof(api->runner_destroy)) &&
        mzt_dl_bind(api->threads_h, "JxlResizableParallelRunnerSuggestThreads", &api->runner_suggest_threads, sizeof(api->runner_suggest_threads)) &&
        mzt_dl_bind(api->threads_h, "JxlResizableParallelRunnerSetThreads", &api->runner_set_threads, sizeof(api->runner_set_threads)) &&
        mzt_dl_bind(api->threads_h, "JxlResizableParallelRunner", &api->runner_fn, sizeof(api->runner_fn));
    if (!ok) {
        dlclose(api->threads_h);
        dlclose(api->jxl_h);
        memset(api, 0, sizeof(*api));
        if (why != NULL && why_size > 0U) {
            snprintf(why, why_size, "JPEG XL capture unavailable: missing libjxl symbols in %s", MUZAITEN_JXL_SONAME);
        }
        return false;
    }
    return true;
}

static void mzt_jxl_enc_close(mzt_jxl_enc_api *api) {
    if (api->threads_h != NULL) dlclose(api->threads_h);
    if (api->jxl_h != NULL) dlclose(api->jxl_h);
    memset(api, 0, sizeof(*api));
}
#endif

bool mzt_renderer_save_jxl(const mzt_renderer *r, const char *path, char *why, size_t why_size) {
    if (r == NULL || path == NULL || path[0] == '\0' || r->rgba_buf == NULL ||
        r->pixel_w <= 0 || r->pixel_h <= 0) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "no captured pixels");
        return false;
    }

    int save_w = r->captured_width > 0 ? r->captured_width : r->pixel_w;
    int save_h = r->captured_height > 0 ? r->captured_height : r->pixel_h;
    if (save_w <= 0 || save_h <= 0 || (size_t)save_w > SIZE_MAX / 4U / (size_t)save_h) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "invalid capture");
        return false;
    }

#if !defined(MUZAITEN_HAVE_JXL) || !MUZAITEN_HAVE_JXL
    if (why != NULL && why_size > 0U) snprintf(why, why_size, "built without JPEG XL support");
    return false;
#else
    const char *slash = strrchr(path, '/');
    if (slash != NULL && slash > path) {
        char dir[PATH_MAX];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir)) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
            mkdir_p(dir);
        }
    }

    mzt_jxl_enc_api jxl;
    if (!mzt_jxl_enc_open(&jxl, why, why_size)) {
        return false;
    }

    JxlEncoder *enc = jxl.encoder_create(NULL);
    if (enc == NULL) {
        mzt_jxl_enc_close(&jxl);
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderCreate failed");
        return false;
    }
    void *runner = jxl.runner_create(NULL);
    if (runner == NULL) {
        jxl.encoder_destroy(enc);
        mzt_jxl_enc_close(&jxl);
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlResizableParallelRunnerCreate failed");
        return false;
    }

    bool ok = false;
    FILE *fp = NULL;
    uint32_t threads = jxl.runner_suggest_threads((uint64_t)save_w, (uint64_t)save_h);
    if (threads < 1U) threads = 1U;
    jxl.runner_set_threads(runner, (size_t)threads);

    if (jxl.set_parallel_runner(enc, jxl.runner_fn, runner) != JXL_ENC_SUCCESS) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderSetParallelRunner failed");
        goto cleanup;
    }

    JxlBasicInfo basic;
    jxl.init_basic_info(&basic);
    basic.xsize = (uint32_t)save_w;
    basic.ysize = (uint32_t)save_h;
    basic.bits_per_sample = 8U;
    basic.num_color_channels = 3U;
    basic.num_extra_channels = 1U;
    basic.alpha_bits = 8U;
    basic.alpha_premultiplied = JXL_FALSE;
    basic.uses_original_profile = JXL_TRUE;
    if (jxl.set_basic_info(enc, &basic) != JXL_ENC_SUCCESS) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderSetBasicInfo failed");
        goto cleanup;
    }

    JxlColorEncoding color;
    jxl.set_srgb(&color, JXL_FALSE);
    if (jxl.set_color_encoding(enc, &color) != JXL_ENC_SUCCESS) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderSetColorEncoding failed");
        goto cleanup;
    }

    JxlEncoderFrameSettings *fs = jxl.frame_settings_create(enc, NULL);
    if (fs == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderFrameSettingsCreate failed");
        goto cleanup;
    }
    if (jxl.set_frame_lossless(fs, JXL_TRUE) != JXL_ENC_SUCCESS ||
        jxl.set_frame_distance(fs, 0.0f) != JXL_ENC_SUCCESS ||
        jxl.frame_settings_set_option(fs, JXL_ENC_FRAME_SETTING_EFFORT, 5) != JXL_ENC_SUCCESS) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoder lossless frame settings failed");
        goto cleanup;
    }

    JxlPixelFormat fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.num_channels = 4U;
    fmt.data_type = JXL_TYPE_UINT8;
    fmt.endianness = JXL_NATIVE_ENDIAN;
    fmt.align = 0U;

    size_t rgba_bytes = (size_t)save_w * (size_t)save_h * 4U;
    if (jxl.add_image_frame(fs, &fmt, r->rgba_buf, rgba_bytes) != JXL_ENC_SUCCESS) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderAddImageFrame failed");
        goto cleanup;
    }
    jxl.close_input(enc);

    fp = fopen(path, "wb");
    if (fp == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "fopen(%s): %s", path, strerror(errno));
        goto cleanup;
    }

    uint8_t chunk[65536];
    JxlEncoderStatus st = JXL_ENC_NEED_MORE_OUTPUT;
    while (st == JXL_ENC_NEED_MORE_OUTPUT) {
        uint8_t *next_out = chunk;
        size_t avail_out = sizeof(chunk);
        st = jxl.process_output(enc, &next_out, &avail_out);
        size_t produced = (size_t)(next_out - chunk);
        if (produced > 0U) {
            if (fwrite(chunk, 1U, produced, fp) != produced) {
                if (why != NULL && why_size > 0U) snprintf(why, why_size, "fwrite(%s): %s", path, strerror(errno));
                goto cleanup;
            }
        }
    }
    if (st != JXL_ENC_SUCCESS) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "JxlEncoderProcessOutput failed (%d)", (int)st);
        goto cleanup;
    }
    if (fclose(fp) != 0) {
        fp = NULL;
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "fclose(%s): %s", path, strerror(errno));
        goto cleanup;
    }
    fp = NULL;
    ok = true;

cleanup:
    if (fp != NULL) fclose(fp);
    jxl.runner_destroy(runner);
    jxl.encoder_destroy(enc);
    mzt_jxl_enc_close(&jxl);
    return ok;
#endif
}

bool mzt_renderer_save_image(const mzt_renderer *r, const char *path, char *why, size_t why_size) {
    if (path == NULL || path[0] == '\0') {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "empty output path");
        return false;
    }
    const char *base = strrchr(path, '/');
    const char *dot = strrchr(base != NULL ? base + 1 : path, '.');
    if (dot != NULL) {
        if (strcasecmp(dot, ".jxl") == 0) {
            return mzt_renderer_save_jxl(r, path, why, why_size);
        }
        if (strcasecmp(dot, ".png") == 0) {
            return mzt_renderer_save_png(r, path, why, why_size);
        }
    }
    if (why != NULL && why_size > 0U) {
        snprintf(why, why_size, "unsupported image extension for '%s' (expected .jxl or .png)", path);
    }
    return false;
}

const char *mzt_renderer_badge(const mzt_renderer *r) {
    return r != NULL ? r->badge : "none";
}

const char *mzt_renderer_device_desc(const mzt_renderer *r) {
    return r != NULL ? r->device_desc : "";
}

bool mzt_renderer_is_vulkan_active(const mzt_renderer *r) {
    return r != NULL && r->vk_active;
}

bool mzt_renderer_is_wsi_active(const mzt_renderer *r) {
    return r != NULL && r->vk_active && r->vk_target_is_window;
}

bool mzt_renderer_is_wsi_vsync(const mzt_renderer *r) {
    return r != NULL && r->vk_active && r->vk_target_is_window && r->vk_vsync;
}

uint64_t mzt_renderer_window_submissions(const mzt_renderer *r) {
    if (!r || r->offscreen_only || !r->window) return 0;
    ush_host_stats stats;
    return mzt_renderer_host_stats(r, &stats) ? stats.submitted_frames : r->direct_window_submissions;
}

bool mzt_renderer_is_offscreen(const mzt_renderer *r) {
    return r == NULL || r->offscreen_only;
}

void mzt_renderer_finish(mzt_renderer *r) {
    if (r == NULL) return;
    if (r->host != NULL) {
        (void)ush_host_wait_idle_timeout(r->host, MZT_FINISH_TIMEOUT_NS);
        return;
    }
    if (r->vk_active && r->vk_core != NULL) direct_gov_poll(r);
}

const mzt_render_timings *mzt_renderer_timings(const mzt_renderer *r) {
    return r != NULL ? &r->timings : NULL;
}

void mzt_renderer_mark_ipc_ready(mzt_renderer *r) {
    if (r != NULL && r->timings.ipc_ready_ms == 0.0) {
        r->timings.ipc_ready_ms = mzt_now_ms();
    }
}
