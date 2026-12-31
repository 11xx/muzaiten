#include "layout_config.h"
#include "mzt_layout_dsl.h"
#include "mzt_paths.h"
#include "mzt_workspace_state.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "preset hash line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

/* Windows without a layout file have saved their adjustments against these. A new hash
 * discards them, so a change to a preset has to keep the old one readable. */
enum { FORMER = 2, PRESENT = 2, AGES };
static const char *const hashes[][AGES] = {
    {"750babf19b733e76932b49f188d998d936397f76e700348aac07224d853d057b",
     "7075a545f9270016b3fb63675196d7190fe051af6143ad809ec2461f46577dc5",
     "53c5ee6d279b3dcd028c5ebb69365aeca79a2f984a097cd2693813c3a311f6be"},
    {"8f6c0e5f2c58661bf86f311b4924c91ccfe0831e0ac0915acbfbd5f3bd6aac5c",
     "2620f014b3f04bef0810170b4216a77a1a1ae20cbde80c3e349599560eb1ee54",
     "9669f6dab724bb914eaa0d6c4e08c5716e7bd054c676335fe0a2720244786858"},
    {"a41e572e2133427c9aed9c3b0be3d63f8689ea8a0b1a7ce45d5c3187e3069e68",
     "83b28b3602f17b0cb41132d88f16eeb2273561e92ed924baadbcbccac8f23e02",
     "35e4c3f7f976984e75d0cd2349544d2961e19f539f717f9ffc422b547f1aa77a"},
};

int main(void) {
    mzt_paths paths;
    char base[PATH_MAX], err[256] = "";
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_paths_layout_file(&paths, base, sizeof(base));

    for (int preset = MZT_PRESET_CLASSIC; preset <= MZT_PRESET_COMPACT; ++preset) {
        for (int age = 0; age < AGES; ++age) {
            mzt_layout_config saved, loaded;
            mzt_workspace_load_result res;
            mzt_layout_apply_preset(&saved, (mzt_preset)preset);
            saved.artist_sidebar_width += 57.0f;
            saved.files_layout = 1;
            /* Every value is in the file. The defaults of that time give way to the readable ones,
             * and a strength someone chose stays, also when it equals a former default later on. */
            mzt_layout_config preset_now = saved;
            static const int former[] = {90, 55, 55, 42, 42, 36};
            memcpy(saved.ti_field_opacity, former, sizeof(former));
            saved.ti_field_opacity[2] = 30;
            CHECK(mzt_workspace_save_runtime(&paths, base, hashes[preset][age], &saved, err, sizeof(err)));
            CHECK(mzt_workspace_load(&paths, base, (mzt_preset)preset, &loaded, &res, err, sizeof(err)));
            if (!res.applied_workspace_state ||
                fabsf(loaded.artist_sidebar_width - saved.artist_sidebar_width) > 0.5f) {
                fprintf(stderr, "an update drops the adjustments of preset %s, notice \"%s\"\n",
                        mzt_preset_name((mzt_preset)preset), res.notice);
                abort();
            }
            CHECK(loaded.files_layout == 1);
            for (int i = 0; i < 6; ++i) {
                int want = i == 2 || age >= FORMER ? saved.ti_field_opacity[i] : preset_now.ti_field_opacity[i];
                CHECK(loaded.ti_field_opacity[i] == want);
            }
            CHECK(strcmp(res.base_layout_sha256, hashes[preset][PRESENT]) == 0);
        }
    }
    return 0;
}
