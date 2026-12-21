# Legacy widget tests and store compatibility fixtures share a private host.
# No product target depends on these libraries or selects this host.
add_library(muzaiten_ui_support STATIC ${MUZAITEN_UI_SUPPORT_SOURCES})
muzaiten_configure_library(muzaiten_ui_support)
target_link_libraries(muzaiten_ui_support PUBLIC
    muzaiten_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
)

add_library(muzaiten_ui_search STATIC ${MUZAITEN_UI_SEARCH_SOURCES})
muzaiten_configure_library(muzaiten_ui_search)
target_link_libraries(muzaiten_ui_search PUBLIC
    muzaiten_ui_support
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    PRIVATE muzaiten_db muzaiten_search
)

add_library(muzaiten_ui_tables STATIC ${MUZAITEN_UI_TABLE_SOURCES})
muzaiten_configure_library(muzaiten_ui_tables)
target_link_libraries(muzaiten_ui_tables PUBLIC
    muzaiten_artwork
    muzaiten_ui_support
    muzaiten_ui_search
    Qt6::Core
    Qt6::Gui
    Qt6::Sql
    Qt6::Widgets
    PRIVATE muzaiten_db
)

add_library(muzaiten_ui_library STATIC ${MUZAITEN_UI_LIBRARY_SOURCES})
muzaiten_configure_library(muzaiten_ui_library)
target_link_libraries(muzaiten_ui_library PUBLIC
    muzaiten_ui_support
    muzaiten_ui_tables
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
)

add_library(muzaiten_ui_scrobble STATIC ${MUZAITEN_UI_SCROBBLE_SOURCES})
muzaiten_configure_library(muzaiten_ui_scrobble)
target_link_libraries(muzaiten_ui_scrobble PUBLIC
    muzaiten_ui_support
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    PRIVATE muzaiten_scrobble
)

add_library(muzaiten_ui_dialogs STATIC ${MUZAITEN_UI_DIALOG_SOURCES})
muzaiten_configure_library(muzaiten_ui_dialogs)
target_link_libraries(muzaiten_ui_dialogs PUBLIC
    muzaiten_ui_support
    muzaiten_ui_tables
    muzaiten_ui_search
    muzaiten_ui_data
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    PRIVATE
        muzaiten_db
        muzaiten_features
        muzaiten_playback
        muzaiten_playlist
        muzaiten_reco
        muzaiten_search
        Qt6::Concurrent
)

add_library(muzaiten_ui_app STATIC ${MUZAITEN_UI_APP_SOURCES})
muzaiten_configure_library(muzaiten_ui_app)
target_link_libraries(muzaiten_ui_app PUBLIC
    muzaiten_runtime
    muzaiten_artwork
    muzaiten_ui_library
    muzaiten_ui_tables
    muzaiten_ui_search
    muzaiten_ui_scrobble
    muzaiten_ui_dialogs
    muzaiten_ui_data
    Qt6::Core
    Qt6::DBus
    Qt6::Gui
    Qt6::Multimedia
    Qt6::Network
    Qt6::Sql
    Qt6::Widgets
    PRIVATE
        muzaiten_core
        muzaiten_db
        muzaiten_features
        muzaiten_ipc
        muzaiten_mpd
        muzaiten_mpris
        muzaiten_player
        muzaiten_playback
        muzaiten_playlist
        muzaiten_reco
        muzaiten_scanner
        muzaiten_lastfm_credentials
        muzaiten_scrobble
        muzaiten_search
)

add_library(muzaiten_app STATIC ${MUZAITEN_APPLICATION_SOURCES})
muzaiten_configure_library(muzaiten_app)
target_link_libraries(muzaiten_app PUBLIC
    muzaiten_runtime
    muzaiten_ui_app
    muzaiten_core
    muzaiten_db
    muzaiten_features
    muzaiten_ipc
    muzaiten_mpd
    muzaiten_mpris
    muzaiten_player
    muzaiten_playback
    muzaiten_playlist
    muzaiten_reco
    muzaiten_scanner
    muzaiten_scrobble
    muzaiten_search
    Qt6::Concurrent
    Qt6::Core
    Qt6::DBus
    Qt6::Gui
    Qt6::Multimedia
    Qt6::Network
    Qt6::Sql
    Qt6::Widgets
    PkgConfig::GSTREAMER
    PkgConfig::TAGLIB
    PkgConfig::ZSTD
    PRIVATE muzaiten_version
)

foreach(frontend_target
    muzaiten_ui_support muzaiten_ui_search muzaiten_ui_tables
    muzaiten_ui_library muzaiten_ui_scrobble muzaiten_ui_dialogs)
    target_link_libraries(${frontend_target} PUBLIC muzaiten_runtime Qt6::Concurrent)
endforeach()

foreach(ui_target
    muzaiten_ui_support muzaiten_ui_search muzaiten_ui_tables
    muzaiten_ui_library muzaiten_ui_scrobble muzaiten_ui_dialogs
    muzaiten_ui_app muzaiten_app)
    set_target_properties(${ui_target} PROPERTIES AUTOMOC ON)
    muzaiten_use_qt_pch(${ui_target})
endforeach()

add_executable(muzaiten-qt-fixture src/app/main.cpp resources/resources.qrc)
set_target_properties(muzaiten-qt-fixture PROPERTIES AUTORCC ON)
muzaiten_configure_executable(muzaiten-qt-fixture)
target_link_libraries(muzaiten-qt-fixture PRIVATE muzaiten_app muzaiten_ui_app)
