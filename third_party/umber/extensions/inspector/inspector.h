/* umber's inspector overlay extension; draws a frame's record over the frame.
 * Built against umber.h alone; see extensions/inspector/DEVELOPMENT.md for details. */
#ifndef UMBER_INSPECTOR_H
#define UMBER_INSPECTOR_H

#include "umber.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_inspector umber_inspector;

typedef enum umber_inspector_part {
    UMBER_INSPECT_BOXES = 1,
    UMBER_INSPECT_HEAT = 2,
    UMBER_INSPECT_LENSES = 4,
    UMBER_INSPECT_TOTALS = 8,
    UMBER_INSPECT_EVENTS = 16,
    UMBER_INSPECT_ALL = 31,
} umber_inspector_part;

typedef enum umber_inspector_heat {
    UMBER_HEAT_CPU = 0,
    UMBER_HEAT_GPU = 1,
} umber_inspector_heat;

typedef struct umber_inspector_mark {
    float box[4]; /* x, y, width, height in target pixels */
    const char *text; /* UTF-8 label, copied by umber_inspector_marks */
} umber_inspector_mark;

/* Creates an inspector measuring text via G in monospace FAMILY at SCALE; NULL on OOM.
 * G must outlive the returned inspector. */
umber_inspector *umber_inspector_open(umber *g, uint32_t family, float scale);
/* Frees INS after detaching it from umber_overlay. Safe on NULL. */
void umber_inspector_close(umber_inspector *ins);

/* Overlay callback for umber_overlay; pass the umber_inspector* as DATA. */
void umber_inspector_draw(void *ins, const umber_overlay_view *view, umber_overlay_sink *sink);

/* Sets visible umber_inspector_part flags and heat mode for subsequent frames. */
void umber_inspector_show(umber_inspector *ins, uint32_t parts, umber_inspector_heat heat);
/* Returns the currently enabled umber_inspector_part flags. */
uint32_t umber_inspector_parts(const umber_inspector *ins);
/* Updates the font family and display scale for subsequent frames. */
void umber_inspector_style(umber_inspector *ins, uint32_t family, float scale);

/* Registers an optional element-naming callback (NULL for numeric tags alone). */
void umber_inspector_names(umber_inspector *ins,
                           size_t (*name)(void *data, uint32_t element, char *out, size_t capacity), void *data);

/* Replaces caller marks for subsequent frames, copying MARKS; returns 0 on OOM. */
int umber_inspector_marks(umber_inspector *ins, const umber_inspector_mark *marks, uint32_t count);

/* Formats the last drawn inspector state as single-line JSON; returns length (0 if undrawn). */
size_t umber_inspector_json(const umber_inspector *ins, char *out, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif
