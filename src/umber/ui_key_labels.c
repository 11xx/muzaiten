/* Key labels: a letter on every control in sight, so any of them can be
 * pressed without a pointer. The controls come from the semantic tree that
 * screen readers use, and its dispatcher presses them. */
#include "ui_internal.h"
#include "ui_access.h"
#include "ui_access_actions.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Letters under resting fingers come first. */
static const char LETTERS[] = "fjdkslahgeiruwotyvnmcbpxzq";
enum { LETTER_COUNT = sizeof(LETTERS) - 1 };

struct mzt_key_labels {
    bool open;
    char typed[2];          /* The first of two letters. */
    SDL_Keycode swallow;    /* The deciding key still has text and a release to come. */
    size_t count, cap;
    struct key_label {
        char *id;
        char text[3];
    } *items;
    mzt_access *access;
};

void mzt_key_labels_close(mzt_ui *ui) {
    mzt_key_labels *l = ui->key_labels;
    if (l == NULL) return;
    for (size_t i = 0; i < l->count; ++i) free(l->items[i].id);
    l->count = 0;
    l->typed[0] = '\0';
    l->open = false;
}

void mzt_key_labels_destroy(mzt_ui *ui) {
    if (ui->key_labels == NULL) return;
    mzt_key_labels_close(ui);
    mzt_access_destroy(ui->key_labels->access);
    free(ui->key_labels->items);
    free(ui->key_labels);
    ui->key_labels = NULL;
}

bool mzt_key_labels_visible(const mzt_ui *ui) { return ui->key_labels != NULL && ui->key_labels->open; }

/* One letter while they last. The remaining controls share prefixes from the
 * end of the alphabet, which leaves the first letters unchanged between views. */
void mzt_key_label_text(size_t index, size_t count, char out[3]) {
    size_t prefixes = count <= LETTER_COUNT ? 0 :
        (count - LETTER_COUNT + LETTER_COUNT - 2) / (LETTER_COUNT - 1);
    size_t singles = prefixes < LETTER_COUNT ? LETTER_COUNT - prefixes : 0;
    out[0] = out[1] = out[2] = '\0';
    if (index < singles) {
        out[0] = LETTERS[index];
        return;
    }
    index -= singles;
    if (index / LETTER_COUNT >= LETTER_COUNT - singles) return;
    out[0] = LETTERS[singles + index / LETTER_COUNT];
    out[1] = LETTERS[index % LETTER_COUNT];
}

static const ush_access_tree *tree_now(mzt_ui *ui, const mzt_ipc_state *st) {
    mzt_key_labels *l = ui->key_labels;
    if (l->access == NULL) l->access = mzt_access_create();
    return l->access ? mzt_access_build(l->access, ui, st, (int)ui->last_vw, (int)ui->last_vh, true) : NULL;
}

/* Label the drawn frame. Letters stay with their controls while it changes. */
static const ush_access_tree *label(mzt_ui *ui, const mzt_ipc_state *st) {
    mzt_key_labels *l = ui->key_labels;
    const ush_access_tree *tree = tree_now(ui, st);
    if (tree == NULL || l->count) return tree;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!mzt_access_pressable(ui, tree, &tree->nodes[i])) continue;
        if (l->count == l->cap) {
            size_t cap = l->cap ? l->cap * 2 : 128;
            struct key_label *items = realloc(l->items, cap * sizeof(*items));
            if (items == NULL) break;
            l->items = items;
            l->cap = cap;
        }
        char *id = strdup(tree->nodes[i].id);
        if (id == NULL) break;
        l->items[l->count++] = (struct key_label){.id = id};
    }
    for (size_t i = 0; i < l->count; ++i) mzt_key_label_text(i, l->count, l->items[i].text);
    return tree;
}

void mzt_key_labels_open(mzt_ui *ui) {
    if (ui->key_labels == NULL) ui->key_labels = calloc(1, sizeof(*ui->key_labels));
    if (ui->key_labels == NULL) return;
    mzt_key_labels_close(ui);
    ui->key_labels->open = true;
}

static const ush_access_node *find(const ush_access_tree *tree, const char *id, size_t *from) {
    for (size_t i = 0; i < tree->count; ++i) {
        size_t at = (*from + i) % tree->count;
        if (strcmp(tree->nodes[at].id, id)) continue;
        *from = at + 1;
        return &tree->nodes[at];
    }
    return NULL;
}

static void press(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, const char *id, bool menu) {
    const ush_access_tree *tree = tree_now(ui, mzt_ipc_get_state(ipc));
    size_t from = 0;
    const ush_access_node *node = tree ? find(tree, id, &from) : NULL;
    if (node == NULL) return;
    ush_access_request request = {.op = "act.activate", .node = id, .revision = tree->revision};
    if (menu) {
        request.op = "act.pointer";
        request.action = "secondary";
    } else if (!strcmp(node->role, "row") || !strcmp(node->role, "slider")) {
        /* The same as one click: choose a row and leave playing it to Enter. */
        request.op = (node->actions & USH_ACCESS_FOCUS) ? "act.focus" : "act.pointer";
    }
    if (mzt_access_action(ui, ipc, win, tree, &request) == NULL) ush_focus_modality_on_key(&ui->marquees.focus);
}

static bool type(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, char letter, bool menu) {
    mzt_key_labels *l = ui->key_labels;
    if (l->count == 0) (void)label(ui, mzt_ipc_get_state(ipc));
    bool prefix = false;
    for (size_t i = 0; i < l->count; ++i) {
        const char *text = l->items[i].text;
        if (l->typed[0] ? text[0] == l->typed[0] && text[1] == letter : text[0] == letter && !text[1]) {
            char *id = l->items[i].id;
            l->items[i].id = NULL;
            mzt_key_labels_close(ui);
            press(ui, ipc, win, id, menu);
            free(id);
            return true;
        }
        prefix |= !l->typed[0] && text[0] == letter;
    }
    if (prefix) l->typed[0] = letter;
    return prefix;
}

/* True consumes the event. */
bool mzt_key_labels_event(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win) {
    mzt_key_labels *l = ui->key_labels;
    if (l == NULL) return false;
    if (l->swallow) {
        if (ev->type == SDL_EVENT_TEXT_INPUT) return true;
        if (ev->type == SDL_EVENT_KEY_DOWN && ev->key.repeat && ev->key.key == l->swallow) return true;
        if (ev->type == SDL_EVENT_KEY_UP && ev->key.key == l->swallow) {
            l->swallow = 0;
            return true;
        }
        if (ev->type == SDL_EVENT_KEY_DOWN) l->swallow = 0;
    }
    if (!l->open) return false;
    switch (ev->type) {
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_TEXT_EDITING:
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        mzt_key_labels_close(ui);
        return false;
    case SDL_EVENT_KEY_DOWN: break;
    default: return false;
    }
    const SDL_Keycode key = ev->key.key;
    const SDL_Keymod mod = mzt_kb_norm_mod(key, ev->key.mod);
    if (key == SDLK_CAPSLOCK || (key >= SDLK_LCTRL && key <= SDLK_RGUI)) return true;
    if (key == SDLK_BACKSPACE && l->typed[0]) {
        l->typed[0] = '\0';
        return true;
    }
    if (key == SDLK_ESCAPE) {
        l->swallow = key;
        mzt_key_labels_close(ui);
        return true;
    }
    if (key >= SDLK_A && key <= SDLK_Z && (mod & ~SDL_KMOD_SHIFT) == 0) {
        if (ev->key.repeat) return true;
        l->swallow = key;
        (void)type(ui, ipc, win, (char)key, (mod & SDL_KMOD_SHIFT) != 0);
        return true;
    }
    /* Any other key works as if the labels were not there. */
    mzt_key_labels_close(ui);
    return false;
}

void mzt_key_labels_emit(mzt_ui *ui, const mzt_ipc_state *st, float vw, float vh) {
    if (!mzt_key_labels_visible(ui)) return;
    mzt_key_labels *l = ui->key_labels;
    const ush_access_tree *tree = label(ui, st);
    if (tree == NULL) return;
    const mzt_theme *th = ui->theme;
    const float line = mzt_style_info_for(ui, STYLE_SMALL_BOLD).size + 4.0f;
    size_t from = 0;
    for (size_t i = 0; i < l->count; ++i) {
        const char *text = l->items[i].text;
        if (!text[0] || (l->typed[0] && text[0] != l->typed[0])) continue;
        const ush_access_node *n = find(tree, l->items[i].id, &from);
        if (n == NULL || !mzt_access_pressable(ui, tree, n)) continue;
        const char *rest = text + (l->typed[0] ? 1 : 0);
        char shown[3] = {(char)toupper((unsigned char)rest[0]), (char)toupper((unsigned char)rest[1]), '\0'};
        const char *drawn = mzt_arena_printf(ui, "%s", shown);
        const float w = fmaxf(line, mzt_measure_text_w(ui, drawn, STYLE_SMALL_BOLD) + 7.0f);
        /* Cover the middle of a control that is not much wider than its letters.
         * Otherwise stay before the name, and keep rows inside their own list. */
        const bool row = !strcmp(n->role, "row");
        float x = (float)n->x + (n->width < w * 1.8f ? ((float)n->width - w) / 2.0f : row ? 2.0f : -w * 0.55f);
        float y = (float)n->y + (n->height < 64 ? ((float)n->height - line) / 2.0f : 4.0f);
        x = floorf(fmaxf(0.0f, fminf(x, vw - w)));
        y = floorf(fmaxf(0.0f, fminf(y, vh - line)));
        gishur_box b = {x, y, w, line, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, ID_S3D_TOOLTIP, &b, 3.0f, th->text_primary, 0U);
        mzt_emit_border(ui, ID_S3D_TOOLTIP, &b, 3.0f, 1.0f, th->surface_content, 0U);
        mzt_emit_text(ui, ID_S3D_TOOLTIP, &b, drawn, STYLE_SMALL_BOLD, th->surface_content, true, false, 0U);
    }
}
