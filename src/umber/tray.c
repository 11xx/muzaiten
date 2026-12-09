#include "tray.h"

#include <stddef.h>

#if defined(MUZAITEN_HAVE_SDBUS) && MUZAITEN_HAVE_SDBUS

#include <systemd/sd-bus.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MZT_TRAY_ICON_DIM = 32,
    MZT_TRAY_QUEUE_CAP = 16,
    MZT_TRAY_SCROLL_STEP = 5,
    MZT_TRAY_CALL_TIMEOUT_USEC = 250000,
    MZT_TRAY_MAX_PUMP_ITERS = 256,
};

enum {
    MENU_ID_ROOT = 0,
    MENU_ID_SHOW_HIDE = 1,
    MENU_ID_PLAY_PAUSE = 2,
    MENU_ID_NEXT = 3,
    MENU_ID_PREV = 4,
    MENU_ID_STOP = 5,
    MENU_ID_SEP = 6,
    MENU_ID_QUIT = 7,
    MENU_ID_DETACH_QUIT = 8,
};

struct mzt_tray {
    sd_bus *bus;
    sd_bus_slot *sni_slot;
    sd_bus_slot *menu_slot;
    sd_bus_slot *watcher_slot;
    sd_bus_slot *host_reg_slot;
    sd_bus_slot *host_unreg_slot;

    bool owns_runtime;
    bool window_visible;
    bool playing;
    bool watcher_owned;
    bool host_registered;
    bool registered;
    bool need_reregister;
    bool need_host_check;

    uint32_t menu_revision;
    char status[32];
    char tooltip_title[256];
    char tooltip_subtitle[512];
    uint8_t icon_argb[MZT_TRAY_ICON_DIM * MZT_TRAY_ICON_DIM * 4];

    mzt_tray_action queue[MZT_TRAY_QUEUE_CAP];
    size_t q_head;
    size_t q_count;
    int pending_volume_delta;
};

/* ==================== Procedural 32x32 ARGB32 Muzaiten Icon ==================== */

static float tray_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float tray_sd_round_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - bx + r;
    float qy = fabsf(py) - by + r;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float in_d = qx > qy ? qx : qy;
    if (in_d > 0.0f) in_d = 0.0f;
    return sqrtf(ox * ox + oy * oy) + in_d - r;
}

static void tray_blend_over(float *dr, float *dg, float *db, float *da,
                            float sr, float sg, float sb, float sa) {
    if (sa <= 0.0f) return;
    float inv = 1.0f - sa;
    *dr = sr * sa + (*dr) * inv;
    *dg = sg * sa + (*dg) * inv;
    *db = sb * sa + (*db) * inv;
    *da = sa + (*da) * inv;
}

/* Generates a 32x32 ARGB32 big-endian emblem (night sky, halo, sea waves, golden biwa)
 * so StatusNotifier hosts render an authentic icon even without hicolor theme lookup. */
static void build_muzaiten_icon_argb32(uint8_t out[MZT_TRAY_ICON_DIM * MZT_TRAY_ICON_DIM * 4]) {
    const float cos_a = 0.9781476f; /* cos(-12 deg) */
    const float sin_a = -0.2079117f; /* sin(-12 deg) */

    for (int py = 0; py < MZT_TRAY_ICON_DIM; ++py) {
        for (int px = 0; px < MZT_TRAY_ICON_DIM; ++px) {
            /* Map pixel center onto 0..128 canonical icon space. */
            float x = ((float)px + 0.5f) * 4.0f;
            float y = ((float)py + 0.5f) * 4.0f;

            float d_frame = tray_sd_round_box(x - 64.0f, y - 64.0f, 60.0f, 60.0f, 26.0f);
            float cov_frame = tray_clampf(0.5f - d_frame * 0.25f, 0.0f, 1.0f);
            if (cov_frame <= 0.001f) {
                size_t off = ((size_t)py * (size_t)MZT_TRAY_ICON_DIM + (size_t)px) * 4U;
                out[off + 0U] = 0U;
                out[off + 1U] = 0U;
                out[off + 2U] = 0U;
                out[off + 3U] = 0U;
                continue;
            }

            /* Night sky vertical gradient (#3d3779 -> #221f51 -> #131135). */
            float t = tray_clampf((y - 4.0f) / 120.0f, 0.0f, 1.0f);
            float r, g, b;
            if (t < 0.55f) {
                float u = t / 0.55f;
                r = (61.0f + (34.0f - 61.0f) * u) / 255.0f;
                g = (55.0f + (31.0f - 55.0f) * u) / 255.0f;
                b = (121.0f + (81.0f - 121.0f) * u) / 255.0f;
            } else {
                float u = (t - 0.55f) / 0.45f;
                r = (34.0f + (19.0f - 34.0f) * u) / 255.0f;
                g = (31.0f + (17.0f - 31.0f) * u) / 255.0f;
                b = (81.0f + (53.0f - 81.0f) * u) / 255.0f;
            }
            float a = 1.0f;

            /* Moon halo behind the biwa (cx=56, cy=52, r=32). */
            float dh = hypotf(x - 56.0f, y - 52.0f);
            float cov_halo = tray_clampf(0.5f - (dh - 32.0f) * 0.25f, 0.0f, 1.0f);
            if (cov_halo > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 69.0f / 255.0f, 64.0f / 255.0f, 127.0f / 255.0f,
                                0.50f * cov_halo);
            }
            float cov_ring = tray_clampf(0.5f - (fabsf(dh - 32.0f) - 1.5f) * 0.25f, 0.0f, 1.0f);
            if (cov_ring > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 1.0f, 217.0f / 255.0f, 138.0f / 255.0f,
                                0.35f * cov_ring);
            }

            /* Warm 4-point star at upper left (23, 37) and cool glint at (108, 22). */
            float ds1 = hypotf(x - 23.0f, y - 37.0f);
            float cov_s1 = tray_clampf(0.5f - (ds1 - 4.8f) * 0.25f, 0.0f, 1.0f);
            if (cov_s1 > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 1.0f, 233.0f / 255.0f, 176.0f / 255.0f, 0.90f * cov_s1);
            }
            float ds2 = hypotf(x - 106.0f, y - 34.0f);
            float cov_s2 = tray_clampf(0.5f - (ds2 - 5.5f) * 0.25f, 0.0f, 1.0f);
            if (cov_s2 > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 1.0f, 233.0f / 255.0f, 176.0f / 255.0f, 0.78f * cov_s2);
            }

            /* Sea waves along the bottom. */
            float wave1 = 100.0f + 4.5f * sinf(x * 0.085f);
            float cov_w1 = tray_clampf(0.5f + (y - wave1) * 0.25f, 0.0f, 1.0f);
            if (cov_w1 > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 36.0f / 255.0f, 64.0f / 255.0f, 110.0f / 255.0f, cov_w1);
            }
            float wave2 = 110.0f + 4.0f * sinf(x * 0.095f + 1.2f);
            float cov_w2 = tray_clampf(0.5f + (y - wave2) * 0.25f, 0.0f, 1.0f);
            if (cov_w2 > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 47.0f / 255.0f, 111.0f / 255.0f, 158.0f / 255.0f, cov_w2);
            }
            float cov_foam = tray_clampf(0.5f - (fabsf(y - wave2) - 1.8f) * 0.25f, 0.0f, 1.0f);
            if (cov_foam > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 185.0f / 255.0f, 231.0f / 255.0f, 247.0f / 255.0f,
                                0.85f * cov_foam);
            }

            /* Tilted biwa coordinates rotated +12 deg back into upright lute space around (64, 78). */
            float dx = x - 64.0f;
            float dy = y - 78.0f;
            float lx = dx * cos_a - dy * sin_a + 64.0f;
            float ly = dx * sin_a + dy * cos_a + 78.0f;

            /* Wooden neck + pegbox. */
            float d_neck = tray_sd_round_box(lx - 64.0f, ly - 38.0f, 6.2f, 17.0f, 2.5f);
            float cov_neck = tray_clampf(0.5f - d_neck * 0.25f, 0.0f, 1.0f);
            if (cov_neck > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 122.0f / 255.0f, 74.0f / 255.0f, 30.0f / 255.0f, cov_neck);
            }
            float d_peg = tray_sd_round_box(lx - 58.0f, ly - 18.0f, 9.0f, 5.5f, 3.0f);
            float cov_peg = tray_clampf(0.5f - d_peg * 0.25f, 0.0f, 1.0f);
            if (cov_peg > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 108.0f / 255.0f, 64.0f / 255.0f, 24.0f / 255.0f, cov_peg);
            }

            /* Pear-shaped golden biwa body (wider near lower center ly=88, tapering to neck ly=46). */
            float ny = (ly - 84.0f) / 35.0f;
            float taper = 1.0f + 0.26f * tray_clampf(ny, -1.0f, 0.6f);
            float rx = 29.0f * taper;
            float d_body = (hypotf((lx - 64.0f) / (rx > 8.0f ? rx : 8.0f), (ly - 84.0f) / 35.0f) - 1.0f) * 30.0f;
            float cov_body_out = tray_clampf(0.5f - (d_body - 2.5f) * 0.25f, 0.0f, 1.0f);
            if (cov_body_out > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 25.0f / 255.0f, 16.0f / 255.0f, 51.0f / 255.0f,
                                cov_body_out);
            }
            float cov_body = tray_clampf(0.5f - d_body * 0.25f, 0.0f, 1.0f);
            if (cov_body > 0.0f) {
                float lt = tray_clampf((ly - 48.0f) / 70.0f, 0.0f, 1.0f);
                float lr = (255.0f + (169.0f - 255.0f) * lt) / 255.0f;
                float lg = (223.0f + (106.0f - 223.0f) * lt) / 255.0f;
                float lb = (126.0f + (24.0f - 126.0f) * lt) / 255.0f;
                tray_blend_over(&r, &g, &b, &a, lr, lg, lb, cov_body);
            }

            /* Crescent soundhole on the left belly. */
            float d_hole = hypotf(lx - 51.0f, ly - 76.0f) - 5.5f;
            float cov_hole = tray_clampf(0.5f - d_hole * 0.25f, 0.0f, 1.0f) * cov_body;
            if (cov_hole > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 25.0f / 255.0f, 16.0f / 255.0f, 51.0f / 255.0f, cov_hole);
            }

            /* Bright strings down the lute center. */
            if (ly >= 30.0f && ly <= 105.0f && fabsf(lx - 64.0f) <= 4.5f) {
                float cov_str = tray_clampf(0.5f - (fabsf(lx - 64.0f) - 2.2f) * 0.25f, 0.0f, 1.0f);
                tray_blend_over(&r, &g, &b, &a, 1.0f, 243.0f / 255.0f, 208.0f / 255.0f, 0.45f * cov_str);
            }

            /* Vermilion tailpiece (#e0492c). */
            float d_tail = tray_sd_round_box(lx - 64.0f, ly - 106.0f, 8.0f, 4.8f, 2.2f);
            float cov_tail = tray_clampf(0.5f - d_tail * 0.25f, 0.0f, 1.0f);
            if (cov_tail > 0.0f) {
                tray_blend_over(&r, &g, &b, &a, 224.0f / 255.0f, 73.0f / 255.0f, 44.0f / 255.0f, cov_tail);
            }

            float final_a = tray_clampf(a * cov_frame, 0.0f, 1.0f);
            size_t off = ((size_t)py * (size_t)MZT_TRAY_ICON_DIM + (size_t)px) * 4U;
            out[off + 0U] = (uint8_t)lroundf(final_a * 255.0f);
            out[off + 1U] = (uint8_t)lroundf(tray_clampf(r, 0.0f, 1.0f) * 255.0f);
            out[off + 2U] = (uint8_t)lroundf(tray_clampf(g, 0.0f, 1.0f) * 255.0f);
            out[off + 3U] = (uint8_t)lroundf(tray_clampf(b, 0.0f, 1.0f) * 255.0f);
        }
    }
}

/* ==================== Action Queue Helpers ==================== */

static void tray_enqueue(mzt_tray *t, mzt_tray_action act) {
    if (t == NULL || act == MZT_TRAY_ACT_NONE) return;
    if (t->q_count >= (size_t)MZT_TRAY_QUEUE_CAP) {
        t->q_head = (t->q_head + 1U) % (size_t)MZT_TRAY_QUEUE_CAP;
        t->q_count--;
    }
    size_t tail = (t->q_head + t->q_count) % (size_t)MZT_TRAY_QUEUE_CAP;
    t->queue[tail] = act;
    t->q_count++;
}

static mzt_tray_action tray_dequeue(mzt_tray *t) {
    if (t == NULL || t->q_count == 0U) return MZT_TRAY_ACT_NONE;
    mzt_tray_action act = t->queue[t->q_head];
    t->q_head = (t->q_head + 1U) % (size_t)MZT_TRAY_QUEUE_CAP;
    t->q_count--;
    return act;
}

static void tray_free_strv(char **v) {
    if (v == NULL) return;
    for (size_t i = 0U; v[i] != NULL; ++i) {
        free(v[i]);
    }
    free(v);
}

/* ==================== StatusNotifierItem D-Bus Interface ==================== */

static int sni_get_category(sd_bus *bus, const char *path, const char *iface, const char *prop,
                            sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "ApplicationStatus");
}

static int sni_get_id(sd_bus *bus, const char *path, const char *iface, const char *prop,
                      sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "org.11xx.muzaiten");
}

static int sni_get_title(sd_bus *bus, const char *path, const char *iface, const char *prop,
                         sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "muzaiten");
}

static int sni_get_status(sd_bus *bus, const char *path, const char *iface, const char *prop,
                          sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    const mzt_tray *t = (const mzt_tray *)userdata;
    return sd_bus_message_append(reply, "s", t->status[0] != '\0' ? t->status : "Active");
}

static int sni_get_window_id(sd_bus *bus, const char *path, const char *iface, const char *prop,
                             sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int32_t wid = 0;
    return sd_bus_message_append(reply, "i", wid);
}

static int sni_get_icon_name(sd_bus *bus, const char *path, const char *iface, const char *prop,
                             sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "org.11xx.muzaiten");
}

static int sni_get_empty_str(sd_bus *bus, const char *path, const char *iface, const char *prop,
                             sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "");
}

static int sni_get_item_is_menu(sd_bus *bus, const char *path, const char *iface, const char *prop,
                                sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "b", 0);
}

static int sni_get_menu_path(sd_bus *bus, const char *path, const char *iface, const char *prop,
                             sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "o", "/MenuBar");
}

static int sni_get_icon_pixmap(sd_bus *bus, const char *path, const char *iface, const char *prop,
                               sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    const mzt_tray *t = (const mzt_tray *)userdata;
    int r = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'r', "iiay");
    if (r < 0) return r;
    int32_t dim = MZT_TRAY_ICON_DIM;
    r = sd_bus_message_append(reply, "ii", dim, dim);
    if (r < 0) return r;
    r = sd_bus_message_append_array(reply, 'y', t->icon_argb, sizeof(t->icon_argb));
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int sni_get_empty_pixmap(sd_bus *bus, const char *path, const char *iface, const char *prop,
                                sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int r = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int sni_get_tooltip(sd_bus *bus, const char *path, const char *iface, const char *prop,
                           sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    const mzt_tray *t = (const mzt_tray *)userdata;
    int r = sd_bus_message_open_container(reply, 'r', "sa(iiay)ss");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "s", "");
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "ss", t->tooltip_title, t->tooltip_subtitle);
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int sni_method_noop_xy(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    int32_t x = 0, y = 0;
    int r = sd_bus_message_read(m, "ii", &x, &y);
    if (r < 0) return r;
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_provide_token(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    const char *token = NULL;
    int r = sd_bus_message_read(m, "s", &token);
    if (r < 0) return r;
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_activate(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    int32_t x = 0, y = 0;
    int r = sd_bus_message_read(m, "ii", &x, &y);
    if (r < 0) return r;
    tray_enqueue(t, MZT_TRAY_ACT_SHOW_TOGGLE);
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_secondary_activate(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    int32_t x = 0, y = 0;
    int r = sd_bus_message_read(m, "ii", &x, &y);
    if (r < 0) return r;
    tray_enqueue(t, MZT_TRAY_ACT_PLAY_PAUSE);
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_scroll(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    int32_t delta = 0;
    const char *orientation = NULL;
    int r = sd_bus_message_read(m, "is", &delta, &orientation);
    if (r < 0) return r;
    if (delta > 0) {
        t->pending_volume_delta += MZT_TRAY_SCROLL_STEP;
    } else if (delta < 0) {
        t->pending_volume_delta -= MZT_TRAY_SCROLL_STEP;
    }
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable sni_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Category", "s", sni_get_category, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Id", "s", sni_get_id, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Title", "s", sni_get_title, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Status", "s", sni_get_status, 0, 0),
    SD_BUS_PROPERTY("WindowId", "i", sni_get_window_id, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconThemePath", "s", sni_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Menu", "o", sni_get_menu_path, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ItemIsMenu", "b", sni_get_item_is_menu, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconName", "s", sni_get_icon_name, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconPixmap", "a(iiay)", sni_get_icon_pixmap, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("OverlayIconName", "s", sni_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("OverlayIconPixmap", "a(iiay)", sni_get_empty_pixmap, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("AttentionIconName", "s", sni_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("AttentionIconPixmap", "a(iiay)", sni_get_empty_pixmap, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("AttentionMovieName", "s", sni_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ToolTip", "(sa(iiay)ss)", sni_get_tooltip, 0, 0),
    SD_BUS_METHOD("ProvideXdgActivationToken", "s", "", sni_method_provide_token, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ContextMenu", "ii", "", sni_method_noop_xy, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Activate", "ii", "", sni_method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SecondaryActivate", "ii", "", sni_method_secondary_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Scroll", "is", "", sni_method_scroll, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("NewTitle", "", 0),
    SD_BUS_SIGNAL("NewIcon", "", 0),
    SD_BUS_SIGNAL("NewAttentionIcon", "", 0),
    SD_BUS_SIGNAL("NewOverlayIcon", "", 0),
    SD_BUS_SIGNAL("NewMenu", "", 0),
    SD_BUS_SIGNAL("NewToolTip", "", 0),
    SD_BUS_SIGNAL("NewStatus", "s", 0),
    SD_BUS_VTABLE_END,
};

/* ==================== com.canonical.dbusmenu Interface ==================== */

static int menu_max_item_id(const mzt_tray *t) {
    return t->owns_runtime ? MENU_ID_QUIT : MENU_ID_DETACH_QUIT;
}

static bool menu_item_valid(const mzt_tray *t, int32_t id) {
    return id >= MENU_ID_ROOT && id <= menu_max_item_id(t);
}

static const char *menu_item_label(const mzt_tray *t, int32_t id) {
    switch (id) {
    case MENU_ID_SHOW_HIDE:   return t->window_visible ? "Hide muzaiten" : "Show muzaiten";
    case MENU_ID_PLAY_PAUSE:  return "Play / pause";
    case MENU_ID_NEXT:        return "Next";
    case MENU_ID_PREV:        return "Previous";
    case MENU_ID_STOP:        return "Stop";
    case MENU_ID_QUIT:        return "Quit";
    case MENU_ID_DETACH_QUIT: return "Detach and Quit";
    default:                  return NULL;
    }
}

static bool want_menu_prop(char *const *prop_names, const char *name) {
    if (prop_names == NULL || prop_names[0] == NULL) return true;
    for (size_t i = 0U; prop_names[i] != NULL; ++i) {
        if (strcmp(prop_names[i], name) == 0) return true;
    }
    return false;
}

static int append_dict_str(sd_bus_message *reply, const char *key, const char *val) {
    return sd_bus_message_append(reply, "{sv}", key, "s", val);
}

static int append_dict_bool(sd_bus_message *reply, const char *key, int val) {
    return sd_bus_message_append(reply, "{sv}", key, "b", val);
}

static int append_menu_props(sd_bus_message *reply, const mzt_tray *t, int32_t id,
                             char *const *prop_names) {
    int r = sd_bus_message_open_container(reply, 'a', "{sv}");
    if (r < 0) return r;

    if (id == MENU_ID_ROOT) {
        if (want_menu_prop(prop_names, "children-display")) {
            r = append_dict_str(reply, "children-display", "submenu");
            if (r < 0) return r;
        }
    } else if (id == MENU_ID_SEP) {
        if (want_menu_prop(prop_names, "type")) {
            r = append_dict_str(reply, "type", "separator");
            if (r < 0) return r;
        }
        if (want_menu_prop(prop_names, "visible")) {
            r = append_dict_bool(reply, "visible", 1);
            if (r < 0) return r;
        }
    } else {
        const char *label = menu_item_label(t, id);
        if (label != NULL) {
            if (want_menu_prop(prop_names, "label")) {
                r = append_dict_str(reply, "label", label);
                if (r < 0) return r;
            }
            if (want_menu_prop(prop_names, "enabled")) {
                r = append_dict_bool(reply, "enabled", 1);
                if (r < 0) return r;
            }
            if (want_menu_prop(prop_names, "visible")) {
                r = append_dict_bool(reply, "visible", 1);
                if (r < 0) return r;
            }
        }
    }

    return sd_bus_message_close_container(reply);
}

static int append_menu_node(sd_bus_message *reply, const mzt_tray *t, int32_t id,
                            int32_t depth, char *const *prop_names) {
    int r = sd_bus_message_open_container(reply, 'r', "ia{sv}av");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "i", id);
    if (r < 0) return r;
    r = append_menu_props(reply, t, id, prop_names);
    if (r < 0) return r;

    r = sd_bus_message_open_container(reply, 'a', "v");
    if (r < 0) return r;
    if (id == MENU_ID_ROOT && depth != 0) {
        int32_t max_id = menu_max_item_id(t);
        int32_t next_depth = depth > 0 ? (depth - 1) : -1;
        for (int32_t cid = MENU_ID_SHOW_HIDE; cid <= max_id; ++cid) {
            r = sd_bus_message_open_container(reply, 'v', "(ia{sv}av)");
            if (r < 0) return r;
            r = append_menu_node(reply, t, cid, next_depth, prop_names);
            if (r < 0) return r;
            r = sd_bus_message_close_container(reply);
            if (r < 0) return r;
        }
    }
    r = sd_bus_message_close_container(reply); /* av */
    if (r < 0) return r;
    return sd_bus_message_close_container(reply); /* (ia{sv}av) */
}

static void menu_dispatch_click(mzt_tray *t, int32_t id) {
    switch (id) {
    case MENU_ID_SHOW_HIDE:
        tray_enqueue(t, t->window_visible ? MZT_TRAY_ACT_HIDE : MZT_TRAY_ACT_SHOW);
        break;
    case MENU_ID_PLAY_PAUSE:
        tray_enqueue(t, MZT_TRAY_ACT_PLAY_PAUSE);
        break;
    case MENU_ID_NEXT:
        tray_enqueue(t, MZT_TRAY_ACT_NEXT);
        break;
    case MENU_ID_PREV:
        tray_enqueue(t, MZT_TRAY_ACT_PREV);
        break;
    case MENU_ID_STOP:
        tray_enqueue(t, MZT_TRAY_ACT_STOP);
        break;
    case MENU_ID_QUIT:
        tray_enqueue(t, MZT_TRAY_ACT_QUIT);
        break;
    case MENU_ID_DETACH_QUIT:
        if (!t->owns_runtime) {
            tray_enqueue(t, MZT_TRAY_ACT_DETACH_QUIT);
        }
        break;
    default:
        break;
    }
}

static int menu_get_version(sd_bus *bus, const char *path, const char *iface, const char *prop,
                            sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    uint32_t ver = 3U;
    return sd_bus_message_append(reply, "u", ver);
}

static int menu_get_text_direction(sd_bus *bus, const char *path, const char *iface, const char *prop,
                                   sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "ltr");
}

static int menu_get_status(sd_bus *bus, const char *path, const char *iface, const char *prop,
                           sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "normal");
}

static int menu_get_icon_theme_path(sd_bus *bus, const char *path, const char *iface, const char *prop,
                                    sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int menu_method_get_layout(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    const mzt_tray *t = (const mzt_tray *)userdata;
    int32_t parent_id = 0;
    int32_t recursion_depth = -1;
    char **prop_names = NULL;

    int r = sd_bus_message_read(m, "ii", &parent_id, &recursion_depth);
    if (r < 0) return r;
    r = sd_bus_message_read_strv(m, &prop_names);
    if (r < 0) return r;

    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) {
        tray_free_strv(prop_names);
        return r;
    }

    int32_t node_id = menu_item_valid(t, parent_id) ? parent_id : MENU_ID_ROOT;
    r = sd_bus_message_append(reply, "u", t->menu_revision);
    if (r >= 0) {
        r = append_menu_node(reply, t, node_id, recursion_depth, prop_names);
    }
    tray_free_strv(prop_names);
    if (r >= 0) {
        r = sd_bus_send(sd_bus_message_get_bus(m), reply, NULL);
    }
    sd_bus_message_unref(reply);
    return r >= 0 ? 1 : r;
}

static int menu_method_get_group_properties(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    const mzt_tray *t = (const mzt_tray *)userdata;
    const void *ids_raw = NULL;
    size_t ids_bytes = 0U;
    char **prop_names = NULL;

    int r = sd_bus_message_read_array(m, 'i', &ids_raw, &ids_bytes);
    if (r < 0) return r;
    r = sd_bus_message_read_strv(m, &prop_names);
    if (r < 0) return r;

    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) {
        tray_free_strv(prop_names);
        return r;
    }

    r = sd_bus_message_open_container(reply, 'a', "(ia{sv})");
    if (r >= 0) {
        size_t n_ids = ids_bytes / sizeof(int32_t);
        if (n_ids == 0U) {
            int32_t max_id = menu_max_item_id(t);
            for (int32_t id = MENU_ID_ROOT; id <= max_id && r >= 0; ++id) {
                r = sd_bus_message_open_container(reply, 'r', "ia{sv}");
                if (r >= 0) r = sd_bus_message_append(reply, "i", id);
                if (r >= 0) r = append_menu_props(reply, t, id, prop_names);
                if (r >= 0) r = sd_bus_message_close_container(reply);
            }
        } else {
            const uint8_t *bytes = (const uint8_t *)ids_raw;
            for (size_t i = 0U; i < n_ids && r >= 0; ++i) {
                int32_t id = 0;
                memcpy(&id, bytes + i * sizeof(int32_t), sizeof(id));
                if (!menu_item_valid(t, id)) continue;
                r = sd_bus_message_open_container(reply, 'r', "ia{sv}");
                if (r >= 0) r = sd_bus_message_append(reply, "i", id);
                if (r >= 0) r = append_menu_props(reply, t, id, prop_names);
                if (r >= 0) r = sd_bus_message_close_container(reply);
            }
        }
        if (r >= 0) {
            r = sd_bus_message_close_container(reply);
        }
    }

    tray_free_strv(prop_names);
    if (r >= 0) {
        r = sd_bus_send(sd_bus_message_get_bus(m), reply, NULL);
    }
    sd_bus_message_unref(reply);
    return r >= 0 ? 1 : r;
}

static int menu_method_get_property(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    const mzt_tray *t = (const mzt_tray *)userdata;
    int32_t id = 0;
    const char *name = NULL;
    int r = sd_bus_message_read(m, "is", &id, &name);
    if (r < 0) return r;

    if (!menu_item_valid(t, id) || name == NULL) {
        return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_UNKNOWN_PROPERTY, "Unknown menu item or property");
    }
    if (id == MENU_ID_ROOT && strcmp(name, "children-display") == 0) {
        return sd_bus_reply_method_return(m, "v", "s", "submenu");
    }
    if (id == MENU_ID_SEP) {
        if (strcmp(name, "type") == 0) {
            return sd_bus_reply_method_return(m, "v", "s", "separator");
        }
        if (strcmp(name, "visible") == 0) {
            return sd_bus_reply_method_return(m, "v", "b", 1);
        }
    } else if (id > MENU_ID_ROOT) {
        const char *label = menu_item_label(t, id);
        if (label != NULL) {
            if (strcmp(name, "label") == 0) {
                return sd_bus_reply_method_return(m, "v", "s", label);
            }
            if (strcmp(name, "enabled") == 0 || strcmp(name, "visible") == 0) {
                return sd_bus_reply_method_return(m, "v", "b", 1);
            }
        }
    }
    return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_UNKNOWN_PROPERTY, "Unknown menu property: %s", name);
}

static int menu_method_event(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    int32_t id = 0;
    const char *event_id = NULL;
    uint32_t timestamp = 0U;

    int r = sd_bus_message_read(m, "is", &id, &event_id);
    if (r < 0) return r;
    r = sd_bus_message_skip(m, "v");
    if (r < 0) return r;
    r = sd_bus_message_read(m, "u", &timestamp);
    if (r < 0) return r;
    (void)timestamp;

    if (event_id != NULL && strcmp(event_id, "clicked") == 0) {
        menu_dispatch_click(t, id);
    }
    return sd_bus_reply_method_return(m, "");
}

static int menu_method_event_group(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    int r = sd_bus_message_enter_container(m, 'a', "(isvu)");
    if (r < 0) return r;
    while ((r = sd_bus_message_enter_container(m, 'r', "isvu")) > 0) {
        int32_t id = 0;
        const char *event_id = NULL;
        uint32_t timestamp = 0U;
        r = sd_bus_message_read(m, "is", &id, &event_id);
        if (r >= 0) r = sd_bus_message_skip(m, "v");
        if (r >= 0) r = sd_bus_message_read(m, "u", &timestamp);
        if (r >= 0) r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
        (void)timestamp;
        if (event_id != NULL && strcmp(event_id, "clicked") == 0) {
            menu_dispatch_click(t, id);
        }
    }
    if (r < 0) return r;
    r = sd_bus_message_exit_container(m);
    if (r < 0) return r;

    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(sd_bus_message_get_bus(m), reply, NULL);
    sd_bus_message_unref(reply);
    return r >= 0 ? 1 : r;
}

static int menu_method_about_to_show(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    int32_t id = 0;
    int r = sd_bus_message_read(m, "i", &id);
    if (r < 0) return r;
    return sd_bus_reply_method_return(m, "b", 0);
}

static int menu_method_about_to_show_group(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    int r = sd_bus_message_skip(m, "ai");
    if (r < 0) return r;
    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(sd_bus_message_get_bus(m), reply, NULL);
    sd_bus_message_unref(reply);
    return r >= 0 ? 1 : r;
}

static const sd_bus_vtable dbusmenu_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Version", "u", menu_get_version, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("TextDirection", "s", menu_get_text_direction, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Status", "s", menu_get_status, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconThemePath", "as", menu_get_icon_theme_path, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("GetLayout", "iias", "u(ia{sv}av)", menu_method_get_layout, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})", menu_method_get_group_properties, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetProperty", "is", "v", menu_method_get_property, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Event", "isvu", "", menu_method_event, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("EventGroup", "a(isvu)", "ai", menu_method_event_group, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AboutToShow", "i", "b", menu_method_about_to_show, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AboutToShowGroup", "ai", "aiai", menu_method_about_to_show_group, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("ItemsPropertiesUpdated", "a(ia{sv})a(ias)", 0),
    SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
    SD_BUS_SIGNAL("ItemActivationRequested", "iu", 0),
    SD_BUS_VTABLE_END,
};

/* ==================== Watcher Discovery & Registration ==================== */

static bool tray_query_watcher_owned(mzt_tray *t) {
    if (t == NULL || t->bus == NULL) return false;
    sd_bus_message *call = NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_call(t->bus, &call,
                                           "org.freedesktop.DBus",
                                           "/org/freedesktop/DBus",
                                           "org.freedesktop.DBus",
                                           "NameHasOwner");
    if (r < 0) return false;
    r = sd_bus_message_append(call, "s", "org.kde.StatusNotifierWatcher");
    if (r < 0) {
        sd_bus_message_unref(call);
        return false;
    }
    r = sd_bus_call(t->bus, call, (uint64_t)MZT_TRAY_CALL_TIMEOUT_USEC, NULL, &reply);
    sd_bus_message_unref(call);
    if (r < 0 || reply == NULL) {
        sd_bus_message_unref(reply);
        return false;
    }
    int owned = 0;
    if (sd_bus_message_read(reply, "b", &owned) < 0) {
        owned = 0;
    }
    sd_bus_message_unref(reply);
    return owned != 0;
}

static bool tray_query_host_registered(mzt_tray *t) {
    if (t == NULL || t->bus == NULL) return false;
    sd_bus_message *call = NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_call(t->bus, &call,
                                           "org.kde.StatusNotifierWatcher",
                                           "/StatusNotifierWatcher",
                                           "org.freedesktop.DBus.Properties",
                                           "Get");
    if (r < 0) return false;
    r = sd_bus_message_append(call, "ss",
                              "org.kde.StatusNotifierWatcher",
                              "IsStatusNotifierHostRegistered");
    if (r < 0) {
        sd_bus_message_unref(call);
        return false;
    }
    r = sd_bus_call(t->bus, call, (uint64_t)MZT_TRAY_CALL_TIMEOUT_USEC, NULL, &reply);
    sd_bus_message_unref(call);
    if (r < 0 || reply == NULL) {
        sd_bus_message_unref(reply);
        return false;
    }
    int host_reg = 0;
    if (sd_bus_message_enter_container(reply, 'v', "b") >= 0) {
        if (sd_bus_message_read(reply, "b", &host_reg) < 0) {
            host_reg = 0;
        }
        (void)sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    return host_reg != 0;
}

static void tray_try_register(mzt_tray *t) {
    if (t == NULL || t->bus == NULL) return;

    t->watcher_owned = tray_query_watcher_owned(t);
    if (!t->watcher_owned) {
        t->host_registered = false;
        t->registered = false;
        return;
    }

    t->host_registered = tray_query_host_registered(t);

    const char *unique_name = NULL;
    if (sd_bus_get_unique_name(t->bus, &unique_name) < 0 || unique_name == NULL || unique_name[0] == '\0') {
        t->registered = false;
        return;
    }

    sd_bus_message *call = NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_call(t->bus, &call,
                                           "org.kde.StatusNotifierWatcher",
                                           "/StatusNotifierWatcher",
                                           "org.kde.StatusNotifierWatcher",
                                           "RegisterStatusNotifierItem");
    if (r >= 0) {
        r = sd_bus_message_append(call, "s", unique_name);
    }
    if (r >= 0) {
        r = sd_bus_call(t->bus, call, (uint64_t)MZT_TRAY_CALL_TIMEOUT_USEC, NULL, &reply);
    }
    sd_bus_message_unref(call);
    sd_bus_message_unref(reply);
    t->registered = (r >= 0);
}

static int on_watcher_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    const char *name = NULL;
    const char *old_owner = NULL;
    const char *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0) {
        return 0;
    }
    if (name == NULL || strcmp(name, "org.kde.StatusNotifierWatcher") != 0) {
        return 0;
    }
    if (new_owner == NULL || new_owner[0] == '\0') {
        t->watcher_owned = false;
        t->host_registered = false;
        t->registered = false;
    } else {
        t->need_reregister = true;
    }
    return 0;
}

static int on_host_registered(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)m; (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    t->need_reregister = true;
    return 0;
}

static int on_host_unregistered(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)m; (void)err;
    mzt_tray *t = (mzt_tray *)userdata;
    t->need_host_check = true;
    return 0;
}

static void tray_emit_show_hide_updated(mzt_tray *t) {
    if (t == NULL || t->bus == NULL || !t->registered) return;

    (void)sd_bus_emit_signal(t->bus, "/MenuBar", "com.canonical.dbusmenu",
                             "LayoutUpdated", "ui", t->menu_revision, (int32_t)MENU_ID_ROOT);

    sd_bus_message *sig = NULL;
    if (sd_bus_message_new_signal(t->bus, &sig, "/MenuBar",
                                  "com.canonical.dbusmenu", "ItemsPropertiesUpdated") >= 0) {
        int r = sd_bus_message_open_container(sig, 'a', "(ia{sv})");
        if (r >= 0) r = sd_bus_message_open_container(sig, 'r', "ia{sv}");
        if (r >= 0) r = sd_bus_message_append(sig, "i", (int32_t)MENU_ID_SHOW_HIDE);
        if (r >= 0) r = sd_bus_message_open_container(sig, 'a', "{sv}");
        if (r >= 0) r = append_dict_str(sig, "label", menu_item_label(t, MENU_ID_SHOW_HIDE));
        if (r >= 0) r = sd_bus_message_close_container(sig);
        if (r >= 0) r = sd_bus_message_close_container(sig);
        if (r >= 0) r = sd_bus_message_close_container(sig);
        if (r >= 0) r = sd_bus_message_open_container(sig, 'a', "(ias)");
        if (r >= 0) r = sd_bus_message_close_container(sig);
        if (r >= 0) (void)sd_bus_send(t->bus, sig, NULL);
        sd_bus_message_unref(sig);
    }
}

static void tray_disconnect_bus(mzt_tray *t) {
    if (t == NULL) return;
    t->host_unreg_slot = sd_bus_slot_unref(t->host_unreg_slot);
    t->host_reg_slot = sd_bus_slot_unref(t->host_reg_slot);
    t->watcher_slot = sd_bus_slot_unref(t->watcher_slot);
    t->menu_slot = sd_bus_slot_unref(t->menu_slot);
    t->sni_slot = sd_bus_slot_unref(t->sni_slot);
    if (t->bus != NULL) {
        t->bus = sd_bus_flush_close_unref(t->bus);
    }
    t->watcher_owned = false;
    t->host_registered = false;
    t->registered = false;
    t->need_reregister = false;
    t->need_host_check = false;
}

/* ==================== Public API ==================== */

mzt_tray *mzt_tray_create(bool enabled, bool window_visible, bool owns_runtime) {
    if (!enabled) return NULL;

    mzt_tray *t = (mzt_tray *)calloc(1U, sizeof(*t));
    if (t == NULL) return NULL;

    t->owns_runtime = owns_runtime;
    t->window_visible = window_visible;
    t->menu_revision = 1U;
    snprintf(t->status, sizeof(t->status), "Active");
    snprintf(t->tooltip_title, sizeof(t->tooltip_title), "muzaiten");
    t->tooltip_subtitle[0] = '\0';
    build_muzaiten_icon_argb32(t->icon_argb);

    if (sd_bus_open_user(&t->bus) < 0 || t->bus == NULL) {
        t->bus = NULL;
        return t;
    }

    if (sd_bus_add_object_vtable(t->bus, &t->sni_slot, "/StatusNotifierItem",
                                 "org.kde.StatusNotifierItem", sni_vtable, t) < 0 ||
        sd_bus_add_object_vtable(t->bus, &t->menu_slot, "/MenuBar",
                                 "com.canonical.dbusmenu", dbusmenu_vtable, t) < 0) {
        tray_disconnect_bus(t);
        return t;
    }

    (void)sd_bus_add_match(t->bus, &t->watcher_slot,
                           "type='signal',"
                           "sender='org.freedesktop.DBus',"
                           "interface='org.freedesktop.DBus',"
                           "member='NameOwnerChanged',"
                           "arg0='org.kde.StatusNotifierWatcher'",
                           on_watcher_owner_changed, t);
    (void)sd_bus_add_match(t->bus, &t->host_reg_slot,
                           "type='signal',"
                           "sender='org.kde.StatusNotifierWatcher',"
                           "path='/StatusNotifierWatcher',"
                           "interface='org.kde.StatusNotifierWatcher',"
                           "member='StatusNotifierHostRegistered'",
                           on_host_registered, t);
    (void)sd_bus_add_match(t->bus, &t->host_unreg_slot,
                           "type='signal',"
                           "sender='org.kde.StatusNotifierWatcher',"
                           "path='/StatusNotifierWatcher',"
                           "interface='org.kde.StatusNotifierWatcher',"
                           "member='StatusNotifierHostUnregistered'",
                           on_host_unregistered, t);

    tray_try_register(t);
    return t;
}

void mzt_tray_destroy(mzt_tray *t) {
    if (t == NULL) return;
    tray_disconnect_bus(t);
    free(t);
}

bool mzt_tray_is_available(const mzt_tray *t) {
    return t != NULL && t->bus != NULL && t->watcher_owned && t->host_registered;
}

int mzt_tray_fd(const mzt_tray *t) {
    if (t == NULL || t->bus == NULL) return -1;
    int fd = sd_bus_get_fd(t->bus);
    return fd >= 0 ? fd : -1;
}

void mzt_tray_update(mzt_tray *t, bool window_visible, bool playing,
                     const char *artist, const char *title) {
    if (t == NULL) return;

    bool vis_changed = (t->window_visible != window_visible);
    t->window_visible = window_visible;
    t->playing = playing;

    const char *new_status = "Active";
    bool status_changed = (strcmp(t->status, new_status) != 0);
    if (status_changed) {
        snprintf(t->status, sizeof(t->status), "%s", new_status);
    }

    char next_title[sizeof(t->tooltip_title)];
    char next_sub[sizeof(t->tooltip_subtitle)];
    bool has_title = (title != NULL && title[0] != '\0');
    bool has_artist = (artist != NULL && artist[0] != '\0');

    if (has_title) {
        snprintf(next_title, sizeof(next_title), "%s",
                 playing ? "muzaiten (Playing)" : "muzaiten (Paused)");
        if (has_artist) {
            snprintf(next_sub, sizeof(next_sub), "%s - %s", artist, title);
        } else {
            snprintf(next_sub, sizeof(next_sub), "%s", title);
        }
    } else {
        snprintf(next_title, sizeof(next_title), "muzaiten");
        next_sub[0] = '\0';
    }

    bool tooltip_changed = (strcmp(t->tooltip_title, next_title) != 0 ||
                            strcmp(t->tooltip_subtitle, next_sub) != 0);
    if (tooltip_changed) {
        snprintf(t->tooltip_title, sizeof(t->tooltip_title), "%s", next_title);
        snprintf(t->tooltip_subtitle, sizeof(t->tooltip_subtitle), "%s", next_sub);
    }

    if (vis_changed) {
        t->menu_revision++;
        tray_emit_show_hide_updated(t);
    }
    if (t->bus != NULL && t->registered) {
        if (status_changed) {
            (void)sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
                                     "org.kde.StatusNotifierItem", "NewStatus", "s", t->status);
        }
        if (tooltip_changed) {
            (void)sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
                                     "org.kde.StatusNotifierItem", "NewToolTip", "");
        }
    }
}

mzt_tray_action mzt_tray_poll(mzt_tray *t, int *out_volume_delta) {
    if (out_volume_delta != NULL) *out_volume_delta = 0;
    if (t == NULL) return MZT_TRAY_ACT_NONE;

    if (t->bus != NULL) {
        int r = 0;
        for (int iter = 0; iter < MZT_TRAY_MAX_PUMP_ITERS; ++iter) {
            r = sd_bus_process(t->bus, NULL);
            if (r <= 0) break;
        }
        if (r < 0) {
            tray_disconnect_bus(t);
        } else {
            if (t->need_reregister) {
                t->need_reregister = false;
                t->need_host_check = false;
                tray_try_register(t);
            } else if (t->need_host_check) {
                t->need_host_check = false;
                t->watcher_owned = tray_query_watcher_owned(t);
                t->host_registered = t->watcher_owned && tray_query_host_registered(t);
            }
        }
    }

    if (out_volume_delta != NULL) {
        *out_volume_delta = t->pending_volume_delta;
    }
    t->pending_volume_delta = 0;
    return tray_dequeue(t);
}

#else /* !MUZAITEN_HAVE_SDBUS */

mzt_tray *mzt_tray_create(bool enabled, bool window_visible, bool owns_runtime) {
    (void)enabled;
    (void)window_visible;
    (void)owns_runtime;
    return NULL;
}

void mzt_tray_destroy(mzt_tray *t) {
    (void)t;
}

bool mzt_tray_is_available(const mzt_tray *t) {
    (void)t;
    return false;
}

int mzt_tray_fd(const mzt_tray *t) {
    (void)t;
    return -1;
}

void mzt_tray_update(mzt_tray *t, bool window_visible, bool playing,
                     const char *artist, const char *title) {
    (void)t;
    (void)window_visible;
    (void)playing;
    (void)artist;
    (void)title;
}

mzt_tray_action mzt_tray_poll(mzt_tray *t, int *out_volume_delta) {
    (void)t;
    if (out_volume_delta != NULL) *out_volume_delta = 0;
    return MZT_TRAY_ACT_NONE;
}

#endif
