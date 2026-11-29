#pragma once

#include "ui/KeyBindingTypes.h"

#include <QString>
#include <QVector>

namespace QueueAction {
    inline constexpr auto MoveDown       = "move_down";
    inline constexpr auto MoveUp         = "move_up";
    inline constexpr auto PageDown       = "page_down";
    inline constexpr auto PageUp         = "page_up";
    inline constexpr auto MoveItemDown   = "move_item_down";
    inline constexpr auto MoveItemUp     = "move_item_up";
    inline constexpr auto MoveItemTop    = "move_item_top";
    inline constexpr auto MoveItemBottom = "move_item_bottom";
    inline constexpr auto PromoteToPlayNext = "promote_to_play_next";
    inline constexpr auto CutSelected    = "cut_selected";
    inline constexpr auto CopySelected   = "copy_selected";
    inline constexpr auto PasteTracks    = "paste_tracks";
    inline constexpr auto DeduplicateQueue = "deduplicate_queue";
    inline constexpr auto UndoEdit       = "undo_edit";
    inline constexpr auto RedoEdit       = "redo_edit";
    inline constexpr auto PlaySelected   = "play_selected";
    inline constexpr auto RemoveSelected = "remove_selected";
    inline constexpr auto ClearQueue     = "clear_queue";
    inline constexpr auto ClearPlayNext  = "clear_play_next";
    inline constexpr auto FindLibrary    = "find_library";
    inline constexpr auto FindFile       = "find_file";
    inline constexpr auto JumpPlaying    = "jump_playing";
    inline constexpr auto Search         = "search";
    inline constexpr auto SearchNext     = "search_next";
    inline constexpr auto SearchPrevious = "search_previous";
    inline constexpr auto AddToPlaylist   = "add_to_playlist";
    inline constexpr auto Escape         = "escape";
}

QVector<KeyBindingProfile> defaultQueueKeyBindingProfiles();
KeyBindingMap queueBindingMapForProfile(const QString &name);
QString defaultQueueKeyBindingProfileName();
