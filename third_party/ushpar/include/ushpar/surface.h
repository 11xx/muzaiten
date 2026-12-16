#ifndef USP_SURFACE_H
#define USP_SURFACE_H

#include <ushpar/program.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One thread per surface. Input pointers are borrowed for the call except
   program and values, borrowed from begin through commit or the next begin.
   Node pointers are valid until the next mutation. Coordinates are caller
   units, positive right and down. Rectangles exclude the right and bottom edges.
   A failed frame leaves the published surface intact. Close accepts NULL. */

enum {
    USP_SURFACE_DEPTH = 16,
    USP_SURFACE_CAPACITY = 1024,
    USP_SURFACE_LABEL = 96,
};

typedef struct usp_surface usp_surface;

typedef struct usp_rect {
    double x, y, width, height;
} usp_rect;

typedef enum usp_role {
    USP_LABEL,
    USP_BUTTON,
    USP_SWITCH,
    USP_OPTION,
    USP_SLIDER,
} usp_role;

/* Site is a NUL-terminated identifier. Label is a nonempty single-line
   UTF-8 slice of at most 95 bytes. Occurrence is stable within a site.
   Ordinal multiplies step_x and step_y in the current layout. */
typedef struct usp_control {
    const char *site;
    uint32_t ordinal;
    uint64_t occurrence, owner;
    uint32_t action;
    usp_role role;
    const char *label;
    size_t length;
    bool disabled, selected;
    int value, maximum;
} usp_control;

typedef struct usp_node {
    char site[USP_NAME];
    uint64_t occurrence, owner;
    uint32_t action;
    usp_role role;
    char label[USP_SURFACE_LABEL];
    bool disabled, selected;
    int value, maximum;
    usp_rect rect, clip;
    usp_expr_rgb tint;
    uint64_t token;
    bool focused, pressed;
    int preview;
} usp_node;

typedef enum usp_effect {
    USP_NO_EFFECT,
    USP_ACTIVATED,
    USP_TOGGLED,
    USP_SELECTED,
    USP_VALUE_SET,
} usp_effect;

/* Action and owner are host-defined. A switch or option carries selected,
   a slider carries value, and other effects have no payload. */
typedef struct usp_command {
    usp_effect effect;
    uint32_t action;
    uint64_t occurrence, owner;
    union {
        bool selected;
        int value;
    };
} usp_command;

typedef enum usp_request {
    USP_ACTIVATE,
    USP_DECREASE,
    USP_INCREASE,
    USP_MINIMUM,
    USP_MAXIMUM,
} usp_request;

typedef enum usp_pointer_phase {
    USP_DOWN,
    USP_MOVE,
    USP_UP,
    USP_CANCEL,
} usp_pointer_phase;

/* Capacity includes labels and clipped nodes. One allocation, no growth. */
usp_surface *usp_surface_open(size_t capacity);
void usp_surface_close(usp_surface *surface);

/* Begin discards any unfinished frame. A failed add, push or pop rejects the
   entire frame at commit. Push clips to a parent-local box, moves the origin
   to its top left and scales child units uniformly. */
bool usp_surface_begin(usp_surface *surface, const usp_program *program, const usp_values *values, double width,
                       double height);
bool usp_surface_push(usp_surface *surface, usp_rect box, double scale);
bool usp_surface_pop(usp_surface *surface);
bool usp_surface_add(usp_surface *surface, usp_control control);
/* Parent-local geometry replaces rectangle bindings and ordinal steps. Clip
   intersects the rectangle and ancestor clips. An empty clip hides the node.
   Enabled and tint bindings apply as for add. */
bool usp_surface_place(usp_surface *surface, usp_control control, usp_rect rect, usp_rect clip);
/* Adds a label and pushes its box as the child coordinate space. */
bool usp_surface_group(usp_surface *surface, usp_control label);
bool usp_surface_commit(usp_surface *surface);

/* Paint nodes in insertion order, bounded by clip. Pick returns the top
   control including disabled controls. Labels pass through. */
size_t usp_surface_count(const usp_surface *surface);
const usp_node *usp_surface_at(const usp_surface *surface, size_t index);
const usp_node *usp_surface_pick(const usp_surface *surface, double x, double y);
usp_rect usp_surface_dirty(const usp_surface *surface);
void usp_surface_presented(usp_surface *surface);

/* Tokens belong to one surface. Use the focused node's token for keys, or
   the requested node's token for an accessibility action. */
const usp_node *usp_surface_focused(const usp_surface *surface);
const usp_node *usp_surface_tab(usp_surface *surface, bool backward);
usp_command usp_surface_invoke(usp_surface *surface, uint64_t token, usp_request request);
usp_command usp_surface_pointer(usp_surface *surface, usp_pointer_phase phase, uint64_t pointer, double x, double y);
void usp_surface_cancel(usp_surface *surface);

#ifdef __cplusplus
}
#endif

#endif
