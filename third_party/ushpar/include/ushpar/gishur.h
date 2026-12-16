#ifndef USP_GISHUR_H
#define USP_GISHUR_H

#include <gishur.h>
#include <ushpar/surface.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Each item pairs one unique Gishur layout ID with a surface control.
   Items follow paint and tab order. Layout-only containers need no item.
   Use one thread per context and surface. Distances use logical units. */
typedef struct usp_gishur_item {
    gishur_id id;
    usp_control control;
} usp_gishur_item;

/* Make a fit-sized declaration borrowing the label through the solve.
   Advance revision when the label or its measurement inputs change.
   Failure leaves out unchanged. */
bool usp_gishur_text(const usp_gishur_item *item, gishur_node_idx parent, gishur_rev revision, uint32_t style_id,
                     gishur_decl *out);

/* Replace a complete surface from a committed layout and evaluated values.
   Inputs are borrowed for this call. Items may be NULL when count is zero.
   Failure preserves the published surface. The Gishur frame is read-only. */
bool usp_gishur_publish(usp_surface *surface, const usp_program *program, const usp_values *values,
                        const gishur_ctx *ctx, const usp_gishur_item *items, size_t count);

#ifdef __cplusplus
}
#endif

#endif
