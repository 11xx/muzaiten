#!/usr/bin/env bash
# Link the configured desktop input and rendering objects into private CPU fixtures.
# Usage: tests/check_umber_access.sh [BUILD_DIR]
set -euo pipefail
tests=$(cd "$(dirname "$0")" && pwd)
cd "${1:-$tests/../build}"
cache=${XDG_CACHE_HOME:-"$HOME/.cache"}/muzaiten
mkdir -p "$cache"
scratch=$(mktemp -d "$cache/access.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
export TMPDIR="$scratch"
mkdir -m 700 "$scratch"/{home,run}
objects=CMakeFiles/muzaiten-umber.dir/src/umber
if [[ ! -e "$objects/main.c.o" ]]; then
    echo "skipped: this build tree holds no object files"
    exit 77
fi
# The desktop entry object owns the native picker handlers.
objcopy --redefine-sym main=unused_desktop_entry "$objects/main.c.o" "$scratch/entry.o"
read -ra compile <<<"$(ninja -t commands "$objects/ui_core.c.o" | tail -1)"
read -ra link <<<"$(ninja -t commands muzaiten-umber | tail -1)"
features=()
for arg in "${compile[@]}"; do
    case "$arg" in
        -DMUZAITEN_HAVE_*|-DMUZAITEN_UMBER_DEV_TOOLS=*|-I*) features+=("$arg") ;;
    esac
done
desktop=("$scratch/entry.o")
libs=()
linked=false
for arg in "${link[@]}"; do
    if "$linked"; then
        [[ "$arg" == "&&" ]] && break
        libs+=("$arg")
    elif [[ "$arg" == muzaiten-umber ]]; then
        linked=true
    elif [[ "$arg" == "$objects"/*.o && "$arg" != "$objects/main.c.o" ]]; then
        desktop+=("$arg")
    fi
done
for fixture in test_umber_access test_umber_access_actions test_umber_artwork test_umber_queue_paging \
               test_umber_catalogue_scroll test_umber_catalogue_cache test_umber_observed_drawer \
               test_umber_savedplay test_umber_artist_keys test_umber_panel_traversal test_umber_live_view \
               test_umber_player_dialogs test_umber_audio_dialog test_umber_pins test_umber_radio_editors \
               test_umber_import_dialog test_umber_dialog_frame test_umber_classic_editors \
               test_umber_playlist_dialogs test_umber_scrobble_threshold_ipc test_umber_runtime_polish \
               test_umber_drawer_menu test_umber_offline_edit test_umber_file_manager test_umber_files_path \
               test_umber_keybind_names test_umber_group_menu test_umber_go_to test_umber_page_menu \
               test_umber_player_menu test_umber_sidebar_menu test_umber_playlist_menu test_umber_preference_menu \
               test_umber_row_rating test_umber_sidebar_reset test_umber_saved_queue_menu test_umber_search_marks \
               test_umber_source_lookup test_umber_unanswered_requests test_umber_offline_edits \
               test_umber_playlist_search_reconnect test_umber_reconnect_notices test_umber_mode_refusal \
               test_umber_scrobbler_storage test_umber_scrobbler_test_result test_umber_second_start test_umber_missed_changes \
               test_umber_column_restart test_umber_extension_growth test_umber_extension_prefs \
               test_umber_layout_flush test_umber_history_refresh test_umber_refused_files test_umber_reconnect \
               test_umber_library_selection test_umber_long_artists test_umber_preset_hash test_umber_preset_trial \
               test_umber_reset_preset test_umber_linked_files test_umber_skin_reset \
               test_umber_skin_names test_umber_skin_roundtrip test_umber_skin_sizes test_umber_confirm \
               test_umber_dialog_tables test_umber_genre_reset test_umber_link_roots test_umber_mpd_source \
               test_umber_dialog_notice test_umber_radio_anchor test_umber_radio_batch test_umber_radio_weight \
               test_umber_recovery_folder test_umber_scrobbler_disconnect test_umber_scrobbler_service \
               test_umber_taste_exclusion test_umber_album_highlight test_umber_damaged_cover \
               test_umber_explorer_drawer test_umber_extension_bio test_umber_queue_fork test_umber_wide_counts \
               test_umber_cover_cache test_umber_long_times test_umber_cover_previews test_umber_queue_footer \
               test_umber_album_pane test_umber_skinned_bars test_umber_player_subtitle test_umber_unknown_length \
               test_umber_fonts test_umber_notices test_umber_offline_library test_umber_pipeline_cache \
               test_umber_studio_tabs test_umber_tray test_umber_excluded_folders test_umber_genre_curation \
               test_umber_tray_scroll test_umber_recover test_umber_studio_save test_umber_studio_undo \
               test_umber_search_rebuild test_umber_columns_button test_umber_search_focus \
               test_umber_diff_update; do
    "${CC:-cc}" -std=c11 -D_XOPEN_SOURCE=700 "${features[@]}" -Wall -Wextra -Werror \
        -o "$scratch/$fixture" "$tests/$fixture.c" "${desktop[@]}" "${libs[@]}"
    env -i HOME="$scratch/home" PATH="$PATH" LANG=C.UTF-8 TMPDIR="$scratch" \
        XDG_RUNTIME_DIR="$scratch/run" MUZAITEN_STATE_ROOT="$(mktemp -d "$scratch/profile.XXXXXXXX")" \
        MUZAITEN_DEMO_SILENT_AUDIO=1 QT_QPA_PLATFORM=offscreen SDL_VIDEO_DRIVER=offscreen \
        SDL_AUDIO_DRIVER=dummy dbus-run-session -- "$scratch/$fixture"
done
