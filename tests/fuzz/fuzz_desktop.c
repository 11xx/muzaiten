#include "json.h"
#include "layout_config.h"
#include "mzt_layout_dsl.h"
#include "mzt_skin.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void require(bool holds, const char *property) {
    if (holds) return;
    fprintf(stderr, "Property does not hold: %s\n", property);
    abort();
}

/* The first byte picks the reader. Layouts, skins and runtime replies are the
 * text the desktop reads. Saving a layout and opening it again must not
 * change it. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0U) return 0;
    char *text = malloc(size);
    require(text != NULL, "memory is available");
    memcpy(text, data + 1, size - 1U);
    text[size - 1U] = '\0';
    char err[256];
    switch (data[0] % 4U) {
    case 0: {
        mzt_json_free(mzt_json_parse(text, size - 1U));
        break;
    }
    case 1: {
        static mzt_layout_config first, second;
        static char written[MZT_LAYOUT_DSL_CAP], again[MZT_LAYOUT_DSL_CAP];
        mzt_layout_apply_preset(&first, MZT_PRESET_CLASSIC);
        if (!mzt_layout_dsl_parse(&first, text, size - 1U, "fuzz", err, sizeof err)) break;
        size_t len = mzt_layout_dsl_format(&first, written, sizeof written);
        if (len == 0U) break;
        mzt_layout_apply_preset(&second, MZT_PRESET_CLASSIC);
        require(mzt_layout_dsl_parse(&second, written, len, "saved", err, sizeof err), "a saved layout opens");
        size_t len_again = mzt_layout_dsl_format(&second, again, sizeof again);
        require(len_again == len && memcmp(written, again, len) == 0, "a saved layout is stable");
        break;
    }
    case 2: {
        static mzt_skin skin;
        static char written[65536];
        mzt_skin_init_defaults(&skin);
        if (!mzt_skin_parse(&skin, text, size - 1U, "fuzz", err, sizeof err)) break;
        size_t len = mzt_skin_format(&skin, written, sizeof written);
        if (len == 0U || len >= sizeof written) break;
        mzt_skin_init_defaults(&skin);
        require(mzt_skin_parse(&skin, written, len, "saved", err, sizeof err), "a saved skin opens");
        break;
    }
    case 3: {
        static mzt_layout_config cfg;
        mzt_layout_apply_preset(&cfg, MZT_PRESET_CLASSIC);
        (void)mzt_layout_parse_json(&cfg, text, size - 1U);
        break;
    }
    }
    free(text);
    return 0;
}
