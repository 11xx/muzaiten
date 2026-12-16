#ifndef GLASSWAVE_H
#define GLASSWAVE_H

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <ushpar/player_contract.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GW_NEXT = 5, GW_TRACKS = 6, GW_BANDS = 32 };

/* Slots are the current occurrence followed by up to five upcoming occurrences.
 * Text is UTF-8. Images are borrowed, tightly packed straight RGBA8, valid until
 * the render call returns. Revision zero and null pixels request a seeded print. */
typedef struct gw_track {
    char id[128], title[256], artist[192], album[192];
    uint64_t seed, image_revision;
    const uint8_t *rgba;
    int width, height;
    int family;
} gw_track;
typedef struct gw_frame {
    gw_track tracks[GW_TRACKS];
    int count;
    uint64_t revision, epoch;
    double elapsed, duration;
    float volume;
    bool connected, playing, shuffle, liked, can_like, can_seek, can_move, can_volume;
    int repeat;
    bool no_shuffle, no_repeat, can_start, queue_pending;
    float bands[GW_BANDS];
} gw_frame;

typedef enum gw_action {
    GW_NONE,
    GW_EXIT,
    GW_SWITCH,
    GW_MOTION,
    GW_QUEUE,
    GW_VOLUME,
    GW_LIKE,
    GW_SHUFFLE,
    GW_PREVIOUS,
    GW_TOGGLE,
    GW_FORWARD,
    GW_REPEAT,
    GW_SEEK,
    GW_PLAY,
    GW_MOVE,
    GW_ADJUST,
} gw_action;
typedef struct gw_intent {
    gw_action action;
    int slot, target; /* GW_MOVE places the source at the target's current visible index. */
    double
        value; /* GW_SEEK/GW_VOLUME use 0..1. GW_SWITCH uses a gw_style, GW_STYLES cycles and -1 requests the chooser. */
} gw_intent;
typedef struct gw_box {
    float x, y, w, h;
} gw_box;
typedef struct gw_control {
    gw_box rect;
    gw_action action;
    int slot;
    bool enabled;
    char name[320];
} gw_control;
enum { GW_MAX_CONTROLS = 24 };
typedef struct gw_layout {
    gw_box artwork, hero, byline, wave, track, dial, volume, footer, cards[GW_NEXT], covers[GW_NEXT];
    float width, height, scale, line, radius;
    bool portrait;
    char design[128];
    float title_size, byline_size, cover_turn;
    int visible, n;
    gw_control control[GW_MAX_CONTROLS];
    float adjustments[48];
    char adjustment_ids[48][41];
    bool carousel;
    float card_spacing, card_defocus;
    int play_finish;
} gw_layout;
typedef struct gw_input {
    int hover, focus, held, target; /* indices in control[], or -1 */
    float x, y, start_x, start_y;
    bool drag, keyboard;
    double preview;
    uint64_t revision, epoch;
    char id[128];
    SDL_MouseID pointer;
    gw_action held_action, focus_action;
    int held_slot, held_visible;
    bool held_can_move;
    float held_width, held_height;
    gw_box held_rect, held_track, held_cards[GW_NEXT];
    char queue_ids[GW_NEXT][128];
    uint64_t focus_epoch;
    char focus_id[128];
    int focus_slot;
    uint64_t touch_id, finger_id;
    bool adjustment_repeat;
} gw_input;
void gw_input_reset(gw_input *input);
/* Reconcile a held press and keyboard focus after each frame or layout change.
 * Returns true if the visual state changed. */
bool gw_input_validate(gw_input *input, const gw_layout *layout, const gw_frame *frame);
/* Window-local pointer coordinates are scaled to physical pixels by sx/sy.
 * Returns true when visual state changed or an intent was emitted. */
bool gw_input_event(gw_input *input, const gw_layout *layout, const gw_frame *frame, const SDL_Event *e, float sx,
                    float sy, gw_intent *out);

typedef struct gw_view gw_view;
/* Host owns the SDL video subsystem and the window. NULL selects offscreen. */
gw_view *gw_open(SDL_Window *win, gw_style style, bool reduced, bool software);
struct umber_face;
/* The host keeps the Vulkan device until all its presentation workers retire.
 * Face descriptors are borrowed during open. Null selects desktop discovery. */
struct gw_gpu_pool;
typedef struct gw_host {
    SDL_GPUDevice *device;
    struct gw_gpu_pool *pool;
    const struct umber_face *faces;
    size_t face_count;
    /* Optional editor pass after layout and before composition. The host
     * may resolve anchors and submit an overlay for this exact frame. */
    void (*decorate)(void *user, int width, int height);
    void *user;
} gw_host;
gw_view *gw_open_on(SDL_Window *win, gw_style style, bool reduced, const gw_host *host);
void gw_close(gw_view *v);
const char *gw_driver(const gw_view *v);
gw_style gw_current_style(const gw_view *v);
bool gw_reduced(const gw_view *v);
bool gw_art_waiting(const gw_view *v);
/* Only publish input geometry and snapshot the frame after a submitted draw.
 * Window submissions indicate renderer handoff, without scanout confirmation. */
bool gw_submitted(const gw_view *v);
const gw_layout *gw_controls(const gw_view *v);
const gw_input *gw_selection(const gw_view *v);
bool gw_event(gw_view *v, const gw_frame *f, const SDL_Event *e, gw_intent *out);
/* A platter may finish a coast between pointer events. Collect the
 * validated seek on the host's update tick with the current frame. */
bool gw_advance(gw_view *v, const gw_frame *frame, gw_intent *out);
bool gw_animating(const gw_view *v);
void gw_select(gw_view *v, gw_style style, bool reduced);
bool gw_draw(gw_view *v, const gw_frame *f, int w, int h, double now_sec, uint8_t *capture);

#ifdef __cplusplus
}
#endif
#endif
