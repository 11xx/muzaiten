/* Optional question-pin, edge-tab, orthogonal-leader, and option-card overlay extension for
 * libumber_studio (enabled opt-in via UMBER_STUDIO_FEAT_QUESTIONS). Zero mutable globals. */
#ifndef UMBER_STUDIO_QUESTIONS_H
#define UMBER_STUDIO_QUESTIONS_H

#include "studio.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_studio_questions umber_studio_questions;

enum {
    UMBER_STUDIO_MAX_QUESTIONS = 64,
    UMBER_STUDIO_MAX_QUESTION_ROWS = 16,
    UMBER_STUDIO_QUESTION_COLUMNS = 46,
    UMBER_STUDIO_QUESTION_ROW_NONE = -1,
    UMBER_STUDIO_QUESTION_ROW_FOOT = -2,
    UMBER_STUDIO_QUESTION_ON_ELEMENT = 0,
    UMBER_STUDIO_QUESTION_ON_POINT = 1,
    UMBER_STUDIO_QUESTION_ON_SCREEN = 2,
    UMBER_STUDIO_QUESTION_KIND_MASK = 3,
    UMBER_STUDIO_QUESTION_WHILE_POINTED = 4,
};

typedef struct umber_studio_question_mark {
    float x, y;
    umber_rect box;
    umber_rect view;
    int number;
    int kind;
} umber_studio_question_mark;

typedef struct umber_studio_question_card_desc {
    int open;
    int placed;
    float x, y;
    int line_count;
    const char *const *lines;
    const int *tones;
    const int *rows;
    int chosen;
    const char *answer_label;
    int fresh;
    int follow;
    int pages;
    int caret_line;
    int caret_column;
} umber_studio_question_card_desc;

typedef struct umber_studio_question_card_view {
    int top;
    int body;
    int fits;
    int seen_mask;
    int caret_piece;
    int caret_column;
} umber_studio_question_card_view;

/* Lifecycle. */
umber_studio_questions *umber_studio_questions_open(void);
void umber_studio_questions_close(umber_studio_questions *q);
void umber_studio_questions_reset(umber_studio_questions *q);

/* Replaces the current question marks (up to UMBER_STUDIO_MAX_QUESTIONS). */
void umber_studio_questions_set_marks(umber_studio_questions *q, int count, const umber_studio_question_mark *marks,
                                      int open_index, int pointed_index);

/* Replaces the current question card state. */
void umber_studio_questions_set_card(umber_studio_questions *q, const umber_studio_question_card_desc *desc);

/* Returns 1 and writes the pointed/open mark's combined pin+element logical box, else 0. */
int umber_studio_questions_pointed(const umber_studio_questions *q, umber_rect *out_box);

/* Reverse-order pin hit-test in logical frame pixels (exact then 4*d slop); -1 for none. */
int umber_studio_questions_pin_at(const umber_studio_questions *q, float x, float y);

/* Writes up to MOST laid-out mark logical rects (bubble + tail) and returns count written. */
int umber_studio_questions_mark_boxes(const umber_studio_questions *q, umber_rect *out_boxes, int most);

/* Writes card box [0], answer control box [1], and up to MOST-2 row boxes; returns row count or -1. */
int umber_studio_questions_card_boxes(umber_studio_questions *q, umber_studio_ctx *st, umber_rect *out_boxes, int most);

/* Writes the current card scroll/seen/caret view; returns 0 or -1 when no card is drawn. */
int umber_studio_questions_card_view(umber_studio_questions *q, umber_studio_ctx *st,
                                     umber_studio_question_card_view *out_view);

/* Two-stage z-order draw: marks under overlays, open card (with leader and open pin) above. */
void umber_studio_questions_draw_marks(umber_studio_questions *q, umber_studio_ctx *st,
                                       const umber_studio_canvas_ops *ops, int frame_w, int frame_h, float density);
void umber_studio_questions_draw_card(umber_studio_questions *q, umber_studio_ctx *st,
                                      const umber_studio_canvas_ops *ops, int frame_w, int frame_h, float density);

#ifdef __cplusplus
}
#endif

#endif
