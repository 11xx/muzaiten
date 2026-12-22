#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include <gw_program.h>
#include <ushpar/compiler.h>
#include <tuning.h>

#include "mzt_paths.h"
#include "now_library.h"
#include "now_picker.h"
#include "now_studio.h"

static void check(bool ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr, "Failure on line %d. %s\n", line, what);
        exit(EXIT_FAILURE);
    }
}

#define CHECK(condition) check(!!(condition), #condition, __LINE__)

typedef struct fixture {
    mzt_now_studio *studio;
    mzt_now_library *library;
    gw_view *view;
    gw_frame frame;
    SDL_Window *dummy;
    uint8_t *rgba;
    double now;
} fixture;

static void draw(fixture *f, int w, int h, double t) {
    f->now = t;
    CHECK(gw_draw(f->view, &f->frame, w, h, t, f->rgba));
}

static void update(fixture *f) {
    draw(f, 640, 360, f->now + .016);
}

static gw_intent event(fixture *f, SDL_Event e) {
    gw_intent command = {0};
    if (!mzt_now_studio_event(f->studio, &e) && !mzt_now_studio_active(f->studio)) {
        gw_event(f->view, &f->frame, &e, &command);
    }
    return command;
}

static gw_intent key(fixture *f, SDL_Keycode key, bool repeat, bool up) {
    return event(
        f, (SDL_Event){.key = {.type = up ? SDL_EVENT_KEY_UP : SDL_EVENT_KEY_DOWN, .key = key, .repeat = repeat}});
}

static double angle(fixture *f) {
    const gw_program *p = gw_active(f->view);
    double values[USP_PARAMS];
    gw_preserve_parameters(f->view, p, values);
    int index = usp_find_param(p, usp_find_site(p, "focus"), "angle");
    CHECK(index >= 0);
    return values[index];
}

static void wheel(fixture *f) {
    const gw_layout *l = gw_controls(f->view);
    CHECK(l->n > 0);
    const gw_control *c = &l->control[l->n - 1];
    CHECK(c->action == GW_ADJUST);
    gw_intent intent = event(f, (SDL_Event){.wheel = {.type = SDL_EVENT_MOUSE_WHEEL,
                                                      .mouse_x = c->rect.x + c->rect.w / 2,
                                                      .mouse_y = c->rect.y + c->rect.h / 2,
                                                      .y = 5}});
    CHECK(intent.action == GW_NONE);
}

static void knob(fixture *f, bool redraw) {
    CHECK(gw_adjust(f->view, "focus", .42));
    update(f);
    wheel(f);
    double expected = angle(f);
    CHECK(fabs(expected - .67) < .0001);
    if (redraw) {
        update(f);
    }
    key(f, SDLK_F12, false, false);
    const usp_editor *editor = mzt_now_library_editor(f->library);
    const gw_program *p = usp_editor_program(editor);
    int index = usp_find_site(p, "focus");
    CHECK(index >= 0);
    key(f, SDLK_S, false, false);
    for (int count = 0; count < index; ++count) {
        key(f, SDLK_RIGHT, false, false);
    }
    key(f, SDLK_RETURN, false, false);
    update(f);
    key(f, SDLK_RIGHT, false, false);
    CHECK(usp_editor_pending(editor));
    update(f);
    key(f, SDLK_ESCAPE, false, false);
    CHECK(!usp_editor_pending(editor));
    update(f);
    CHECK(fabs(angle(f) - expected) < 1e-6);
    key(f, SDLK_B, false, false);
    update(f);
    CHECK(fabs(angle(f) - expected) < 1e-6);
    key(f, SDLK_F12, false, false);
    update(f);
}

static void modal_repeat(fixture *f) {
    key(f, SDLK_F12, false, false);
    key(f, SDLK_RIGHT, false, false);
    CHECK(usp_editor_pending(mzt_now_library_editor(f->library)));
    key(f, SDLK_F12, false, false);
    CHECK(!mzt_now_studio_active(f->studio));
    update(f);
    gw_intent i = key(f, SDLK_RIGHT, true, false);
    CHECK(i.action == GW_NONE);
    key(f, SDLK_RIGHT, false, true);
}

/* Only the owner of the original arrow press can extend an adjustment. */
static void repeat_ownership(fixture *f) {
    key(f, SDLK_F12, false, false);
    update(f);
    usp_editor *editor = mzt_now_library_editor(f->library);
    uint64_t revision = usp_editor_revision(editor);
    double initial = usp_editor_program(editor)->params[0].value;
    for (int i = 0; i < 3; ++i) {
        if (i == 2) {
            key(f, SDLK_F12, false, false);
            update(f);
            CHECK(key(f, SDLK_RIGHT, false, false).action == GW_SEEK);
            key(f, SDLK_F12, false, false);
        } else {
            key(f, SDLK_RIGHT, false, false);
            CHECK(usp_editor_pending(editor));
            double once = usp_editor_program(editor)->params[0].value;
            key(f, SDLK_RIGHT, true, false);
            CHECK(once > initial && usp_editor_program(editor)->params[0].value > once);
            if (i == 0) {
                key(f, SDLK_ESCAPE, false, false);
            } else {
                event(f, (SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_LOST});
                event(f, (SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_GAINED});
            }
        }
        update(f);
        CHECK(mzt_now_studio_active(f->studio) && !usp_editor_pending(editor));
        key(f, SDLK_RIGHT, true, false);
        CHECK(!usp_editor_pending(editor));
        key(f, SDLK_RIGHT, false, true);
        CHECK(usp_editor_revision(editor) == revision);
        CHECK(usp_editor_program(editor)->params[0].value == initial);
    }
    key(f, SDLK_F12, false, false);
    update(f);
}

static void contact(fixture *f, SDL_EventType kind, double rev, double now) {
    draw(f, 640, 360, now);
    gw_box b = gw_controls(f->view)->artwork;
    float x = b.x + b.w * (.485 + .336 * cos(2 * SDL_PI_D * rev)),
          y = b.y + b.h * (.512 + .336 * sin(2 * SDL_PI_D * rev));
    SDL_Event e = {.button = {.type = kind, .which = 5, .button = SDL_BUTTON_LEFT, .x = x, .y = y}};
    if (kind == SDL_EVENT_MOUSE_MOTION) {
        e = (SDL_Event){.motion = {.type = kind, .which = 5, .x = x, .y = y}};
    }
    gw_intent i = event(f, e);
    CHECK(i.action == GW_NONE);
}

static void coast(fixture *f, bool change, bool interrupt) {
    gw_cancel_input(f->view);
    double t = f->now + .01;
    contact(f, SDL_EVENT_MOUSE_BUTTON_DOWN, .25, t);
    contact(f, SDL_EVENT_MOUSE_MOTION, .30, t + .025);
    contact(f, SDL_EVENT_MOUSE_MOTION, .35, t + .050);
    contact(f, SDL_EVENT_MOUSE_BUTTON_UP, .35, t + .052);
    draw(f, 640, 360, t + .09);
    CHECK(gw_evaluated(f->view));
    CHECK(gw_evaluated(f->view)->inputs[gw_signal_index("elapsed")].scalar > 60.5);
    if (change) {
        wheel(f);
        CHECK(gw_evaluated(f->view) == NULL);
    }
    if (interrupt) {
        event(f, (SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_LOST});
    }
    draw(f, 640, 360, t + 1.11);
    gw_intent i = {0};
    gw_advance(f->view, &f->frame, &i);
    CHECK(i.action == (interrupt ? GW_NONE : GW_SEEK));
    if (!interrupt) {
        CHECK(i.value * f->frame.duration > 60.5);
    }
}

static void import_fault(fixture *f) {
    size_t count = mzt_now_library_count(f->library);
    CHECK(!mzt_now_library_import(f->library, "mist.ushpack"));
    CHECK(*mzt_now_library_error(f->library));
    update(f);
    CHECK(!gw_fault(f->view));
    CHECK(mzt_now_library_count(f->library) == count);
    CHECK(strcmp(mzt_now_library_id(f->library), "loupe") == 0);
}

static void carousel(fixture *f, bool change) {
    update(f);
    if (change) {
        wheel(f);
    }
    gw_box b = gw_controls(f->view)->footer;
    gw_intent i = event(
        f, (SDL_Event){
               .wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .mouse_x = b.x + b.w / 2, .mouse_y = b.y + b.h / 2, .y = 1}});
    CHECK(i.action == GW_NONE);
}

static bool same_halves(fixture *f) {
    CHECK(gw_comparing(f->view));
    for (int y = 0; y < 360; y++) {
        const uint8_t *row = f->rgba + y * 640 * 4;
        if (memcmp(row, row + 320 * 4, 320 * 4)) {
            return false;
        }
    }
    return true;
}

static void split(fixture *f) {
    f->frame.count = 6;
    for (int i = 2; i < 6; i++) {
        snprintf(f->frame.tracks[i].id, 128, "audio%d", i);
        snprintf(f->frame.tracks[i].title, 256, "Sample %d", i);
    }
    ++f->frame.epoch;
    update(f);
    key(f, SDLK_F12, false, false);
    key(f, SDLK_BACKSLASH, false, false);
    update(f);
    CHECK(same_halves(f));
    f->frame.count = 2;
    ++f->frame.revision;
    update(f);
    CHECK(same_halves(f));
    key(f, SDLK_DOWN, false, false);
    key(f, SDLK_DOWN, false, false);
    key(f, SDLK_RIGHT, false, false);
    update(f);
    CHECK(!same_halves(f));
    key(f, SDLK_ESCAPE, false, false);
    update(f);
    CHECK(same_halves(f));
    key(f, SDLK_F12, false, false);
    update(f);
}

static void overlap(fixture *f) {
    CHECK(mzt_now_library_import(f->library, "double.ushpack"));
    update(f);
    const gw_layout *l = gw_controls(f->view);
    CHECK(l->n > 0);
    const gw_control *c = &l->control[l->n - 1];
    CHECK(c->action == GW_ADJUST);
    gw_target t;
    CHECK(gw_pick(f->view, c->rect.x + c->rect.w / 2, c->rect.y + c->rect.h / 2, &t));
    wheel(f);
    CHECK(!strcmp(gw_target_site(&t), "top"));
    CHECK(fabs(angle(f) - .42) < .0001);
    CHECK(fabs(l->adjustments[c->slot] - .98) < .0001);
    CHECK(mzt_now_library_select_id(f->library, "loupe"));
    update(f);
}

static void viewport_expression(fixture *f, const usp_editor *editor, const gw_program *p) {
    for (int i = 0; i < p->param_count; i++) {
        if (p->params[i].site == 0) {
            key(f, SDLK_DOWN, false, false);
        }
    }
    key(f, SDLK_RETURN, false, false);
    CHECK(SDL_TextInputActive(f->dummy));
    event(f, (SDL_Event){.text = {.type = SDL_EVENT_TEXT_INPUT, .text = "100 / (width - 640)"}});
    CHECK(usp_editor_pending(editor));
    key(f, SDLK_RETURN, false, false);
}

static void history(fixture *f, SDL_Keycode keycode) {
    event(f, (SDL_Event){.key = {.type = SDL_EVENT_KEY_DOWN, .key = keycode, .mod = SDL_KMOD_CTRL}});
}

static void resized_history(fixture *f) {
    draw(f, 620, 360, f->now + .016);
    key(f, SDLK_F12, false, false);
    const usp_editor *editor = mzt_now_library_editor(f->library);
    uint64_t original = usp_editor_revision(editor);
    viewport_expression(f, editor, usp_editor_program(editor));
    draw(f, 620, 360, f->now + .016);
    uint64_t edited = usp_editor_revision(editor);
    CHECK(edited != original && !gw_fault(f->view) && !usp_editor_dirty(editor));
    history(f, SDLK_Z);
    CHECK(usp_editor_revision(editor) == original);
    event(f, (SDL_Event){.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED});
    update(f);
    history(f, SDLK_Y);
    update(f);
    CHECK(usp_editor_revision(editor) == original && !gw_fault(f->view) && !usp_editor_dirty(editor));
    CHECK(!strcmp(gw_controls(f->view)->design, "Loupe"));
    draw(f, 620, 360, f->now + .016);
    history(f, SDLK_Y);
    CHECK(usp_editor_revision(editor) == edited && !usp_editor_dirty(editor));
    history(f, SDLK_Z);
    CHECK(usp_editor_revision(editor) == original);
    key(f, SDLK_F12, false, false);
    update(f);
}

static void batched_edit(fixture *f, bool redraw) {
    wheel(f);
    if (redraw) {
        update(f);
    }
    key(f, SDLK_F12, false, false);
    const usp_editor *editor = mzt_now_library_editor(f->library);
    const gw_program *p = usp_editor_program(editor);
    uint64_t revision = usp_editor_revision(editor);
    viewport_expression(f, editor, p);
    update(f);
    CHECK(usp_editor_revision(editor) == revision);
    CHECK(!gw_fault(f->view));
    key(f, SDLK_F12, false, false);
    update(f);
}

static void write_package(const char *file, const char *text) {
    usp_program *p = malloc(sizeof *p);
    size_t count;
    const usp_signal *specs = gw_signals(&count);
    CHECK(p && usp_compile(text, strlen(text), specs, count, p, NULL, NULL));
    CHECK(gw_validate(p, NULL, NULL));
    usp_package_view data = {.manifest = p->manifest, .source = text, .source_size = strlen(text)};
    usp_package *pkg = NULL;
    CHECK(usp_package_pack(&data, &pkg) == USP_PACKAGE_OK);
    size_t size;
    const unsigned char *bytes = usp_package_bytes(pkg, &size);
    FILE *out = fopen(file, "wbx");
    CHECK(out && fwrite(bytes, 1, size, out) == size && !fclose(out));
    usp_package_close(pkg);
    free(p);
}

static void fixtures(const char *root) {
    char source[16384], variant[17408];
    FILE *file = fopen("../third_party/ushpar/examples/loupe.ush", "rb");
    CHECK(file);
    size_t n = fread(source, 1, sizeof source, file);
    CHECK(n && n < sizeof source && feof(file) && !fclose(file));
    source[n] = 0;
    CHECK(root[0] == '/' && !chdir(root));
    write_package("loupe.ushpack", source);
    const char *header = strstr(source, "version ");
    const char *cx = strstr(source, "  bind cx = ");
    CHECK(header && cx && cx > header && strchr(cx, '\n'));
    int len =
        snprintf(variant, sizeof variant, "ushpar 1 player mist\ntitle Mist\n%.*s  bind cx = 100 / (width - 640)%s",
                 (int)(cx - header), header, strchr(cx, '\n'));
    CHECK(len > 0 && (size_t)len < sizeof variant);
    write_package("mist.ushpack", variant);
    len = snprintf(variant, sizeof variant,
                   "ushpar 1 player double\ntitle Double\n%s\n"
                   "site top knob\n  param angle .73 0 1\n"
                   "  bind cx = portrait ? width * .13 : width * .896\n"
                   "  bind cy = portrait ? height * .3 : height * .218\n  bind size = dp * 98\n",
                   header);
    CHECK(len > 0 && (size_t)len < sizeof variant);
    write_package("double.ushpack", variant);
    char utf8_title[121];
    for (int i = 0; i < 40; ++i) {
        utf8_title[i * 3 + 0] = (char)0xe2;
        utf8_title[i * 3 + 1] = (char)0x99;
        utf8_title[i * 3 + 2] = (char)0xaa;
    }
    utf8_title[120] = '\0';
    len = snprintf(variant, sizeof variant, "ushpar 1 player utf8long\ntitle %s\n%s", utf8_title, header);
    CHECK(len > 0 && (size_t)len < sizeof variant);
    write_package("utf8long.ushpack", variant);
}

static void recover(fixture *f, const mzt_paths *paths) {
    char path[PATH_MAX];
    CHECK(snprintf(path, sizeof path, "%s/now-playing/selected", paths->config_dir) < (int)sizeof path);
    FILE *file = fopen(path, "wb");
    CHECK(file && fputs("missing", file) >= 0 && !fclose(file));
    mzt_now_library *lib = mzt_now_library_create(f->view, paths);
    CHECK(lib && !strcmp(mzt_now_library_id(lib), "groove"));
    mzt_now_picker *picker = mzt_now_picker_create(f->dummy, f->view, lib);
    CHECK(picker);
    mzt_now_picker_open(picker);
    CHECK(strstr(mzt_now_picker_status(picker), "unavailable"));
    mzt_now_picker_cancel(picker);
    file = fopen(path, "rb");
    char selected[16] = {0};
    CHECK(file && fread(selected, 1, sizeof selected, file) == 7 && !fclose(file) && !strcmp(selected, "missing"));

    CHECK(mzt_now_library_select_id(lib, "loupe"));
    CHECK(snprintf(path, sizeof path, "%s/now-playing/packages/invalid.ushpack", paths->config_dir) < (int)sizeof path);
    file = fopen(path, "wbx");
    CHECK(file && fputs("truncated", file) >= 0 && !fclose(file));
    CHECK(mzt_now_library_reload(lib));
    mzt_now_picker_open(picker);
    CHECK(strstr(mzt_now_picker_status(picker), "skipped"));
    CHECK(!strcmp(mzt_now_library_id(lib), "loupe"));
    CHECK(mzt_now_library_export(lib, NULL));
    const char *saved = mzt_now_library_export_path(lib);
    CHECK(*saved && mzt_now_library_export(lib, NULL));
    CHECK(!mzt_now_library_export(lib, saved));
    file = fopen(saved, "wb");
    CHECK(file && fputs("different", file) >= 0 && !fclose(file));
    CHECK(!mzt_now_library_export(lib, NULL));
    char recovered[16] = {0};
    file = fopen(saved, "rb");
    CHECK(file && fread(recovered, 1, sizeof recovered, file) == 9 && !fclose(file) && !strcmp(recovered, "different"));
    mzt_now_picker_destroy(picker);
    mzt_now_library_destroy(lib);
}

static void malformed_variant_bounds(fixture *f, const mzt_paths *paths) {
    /* 1. Splice helper handles title-before-id cleanly without size_t underflow. */
    const char *rev = "title OldTitle\nushpar 1 player old_id\nversion 1\n";
    size_t rev_len = strlen(rev);
    usp_span title_span = {.offset = 6, .length = 8};
    usp_span id_span = {.offset = 31, .length = 6};
    size_t out_len = 0;
    char *spliced = mzt_now_library_splice_metadata(rev, rev_len, id_span, "mix_1234",
                                                    title_span, "NewTitle (123456)", &out_len);
    CHECK(spliced != NULL);
    const char *expected = "title NewTitle (123456)\nushpar 1 player mix_1234\nversion 1\n";
    CHECK(out_len == strlen(expected) && memcmp(spliced, expected, out_len) == 0);
    free(spliced);

    /* 2. Overlapping and out-of-bounds spans are rejected cleanly. */
    usp_span overlap_a = {.offset = 4, .length = 10};
    usp_span overlap_b = {.offset = 10, .length = 6};
    CHECK(mzt_now_library_splice_metadata(rev, rev_len, overlap_a, "a", overlap_b, "b", &out_len) == NULL);
    usp_span oob = {.offset = (uint32_t)rev_len + 1U, .length = 2};
    CHECK(mzt_now_library_splice_metadata(rev, rev_len, id_span, "a", oob, "b", &out_len) == NULL);
    usp_span oob_len = {.offset = (uint32_t)rev_len - 2U, .length = 10};
    CHECK(mzt_now_library_splice_metadata(rev, rev_len, oob_len, "a", title_span, "b", &out_len) == NULL);

    /* 3. End-to-end export with a 120-byte multi-byte UTF-8 title triggers UTF-8 keep truncation safely. */
    mzt_now_library *lib = mzt_now_library_create(f->view, paths);
    CHECK(lib != NULL);
    CHECK(mzt_now_library_import(lib, "utf8long.ushpack"));
    CHECK(mzt_now_library_export(lib, NULL));
    mzt_now_library_destroy(lib);
}

int main(void) {
    CHECK(SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    CHECK(SDL_Init(SDL_INIT_VIDEO));
    fixture f = {
        .dummy = SDL_CreateWindow("probe", 640, 360, SDL_WINDOW_HIDDEN),
        .view = gw_open(NULL, GW_GLASS, false, true),
        .rgba = malloc(640 * 360 * 4),
        .frame = {.count = 2,
                  .tracks = {{.id = "song", .title = "First", .album = "Moon", .artist = "Saturn"},
                             {.id = "other", .title = "Second"}},
                  .connected = true,
                  .can_seek = true,
                  .can_volume = true,
                  .elapsed = 60,
                  .duration = 180,
                  .epoch = 1,
                  .revision = 9,
                  .volume = .5},
    };
    CHECK(f.dummy && f.view && f.rgba);
    mzt_paths paths = {0};
    const char *root = getenv("MUZAITEN_STATE_ROOT");
    CHECK(root && root[0] && SDL_strlcpy(paths.config_dir, root, sizeof paths.config_dir) < sizeof paths.config_dir);
    fixtures(root);
    f.library = mzt_now_library_create(f.view, &paths);
    CHECK(f.library);
    CHECK(mzt_now_library_import(f.library, "loupe.ushpack"));
    f.studio = mzt_now_studio_create(f.dummy, f.view, f.library);
    CHECK(f.studio);
    update(&f);
    CHECK(!gw_fault(f.view));
    knob(&f, true);
    knob(&f, false);
    modal_repeat(&f);
    repeat_ownership(&f);
    coast(&f, false, false);
    coast(&f, false, true);
    coast(&f, true, true);
    import_fault(&f);
    carousel(&f, false);
    carousel(&f, true);
    split(&f);
    overlap(&f);
    batched_edit(&f, true);
    batched_edit(&f, false);
    resized_history(&f);
    mzt_now_studio_destroy(f.studio);
    mzt_now_library_destroy(f.library);
    recover(&f, &paths);
    malformed_variant_bounds(&f, &paths);
    gw_close(f.view);
    SDL_DestroyWindow(f.dummy);
    SDL_Quit();
    free(f.rgba);
    puts("Now Playing controls, concurrent edits and side-by-side playback passed");
}
