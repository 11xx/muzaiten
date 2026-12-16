#ifndef GW_LABELS_H
#define GW_LABELS_H
#include "glasswave.h"

typedef struct gw_labels gw_labels;
gw_labels *gw_labels_open(void);
gw_labels *gw_labels_with_fonts(const struct umber_face *faces, size_t count);
void gw_labels_close(gw_labels *a);
bool gw_labels_draw(gw_labels *a, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                    bool reduced);
/* NULL denotes a full redraw. A rectangle is relative to the previous revision. */
const SDL_Rect *gw_labels_dirty(const gw_labels *a);
uint64_t gw_labels_revision(const gw_labels *a);
const uint8_t *gw_labels_pixels(const gw_labels *a);
#endif
