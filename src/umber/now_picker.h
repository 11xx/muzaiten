#ifndef MZT_NOW_PICKER_H
#define MZT_NOW_PICKER_H

#include <glasswave.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_studio_canvas_ops umber_studio_canvas_ops;
typedef struct mzt_now_library mzt_now_library;
typedef struct mzt_now_picker mzt_now_picker;

/* Window-thread calls. The window, view, library and shared overlay canvas
   outlive the picker. A null window selects offscreen coordinates. */
mzt_now_picker *mzt_now_picker_create(SDL_Window *win, gw_view *view, mzt_now_library *lib);
void mzt_now_picker_destroy(mzt_now_picker *p);
bool mzt_now_picker_active(const mzt_now_picker *p);
void mzt_now_picker_open(mzt_now_picker *p);
void mzt_now_picker_cancel(mzt_now_picker *p);
bool mzt_now_picker_event(mzt_now_picker *p, const SDL_Event *event);
void mzt_now_picker_draw(mzt_now_picker *p, const umber_studio_canvas_ops *ops);

enum { MZT_NOW_PICKER_MAX = 16, MZT_NOW_PICKER_STATUS = 320 };
typedef struct mzt_now_picker_control {
    gw_box rect;
    char id[80], name[320];
    bool focused, selected, selectable, entry;
} mzt_now_picker_control;

/* Visible controls and status are borrowed until the next mutation. Rectangles
   are in device pixels. A zero revision means there is no layout to publish. */
uint64_t mzt_now_picker_view(const mzt_now_picker *p, int *width, int *height, bool *held);
size_t mzt_now_picker_controls(const mzt_now_picker *p, const mzt_now_picker_control **controls);
const char *mzt_now_picker_status(const mzt_now_picker *p);
bool mzt_now_picker_target(mzt_now_picker *p, const char *id, bool activate);

#ifdef __cplusplus
}
#endif
#endif
