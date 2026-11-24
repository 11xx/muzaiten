# Optional embedded Last.fm application build credentials.
#
# Values are accepted only from the MUZAITEN_LASTFM_API_KEY and
# MUZAITEN_LASTFM_SHARED_SECRET environment variables (both populated or both
# empty/unset). They are written only to the owner-only private build header
# `${CMAKE_CURRENT_BINARY_DIR}/private/LastFmBuildCredentials.h`, which is on
# the private include path of `muzaiten_lastfm_credentials` alone.
#
# CMakeCache.txt never persists credential values: any legacy cache entries
# (`MUZAITEN_LASTFM_API_KEY` / `MUZAITEN_LASTFM_SHARED_SECRET`) and any legacy
# public header (`generated/LastFmBuildCredentials.h`) are removed on every
# configure, while unrelated cache entries remain intact. Command-line `-D`
# credential arguments are rejected after scrubbing the cache.

function(_muzaiten_escape_lastfm_literal env_name in_var out_var)
    set(_val "${${in_var}}")
    string(STRIP "${_val}" _trimmed)
    if("${_trimmed}" STREQUAL "")
        message(FATAL_ERROR
            "Invalid Last.fm build credential in ${env_name}: value contains only whitespace.")
    endif()
    string(REGEX MATCH "^[ -~]+$" _printable "${_val}")
    if(NOT "${_printable}" STREQUAL "${_val}")
        message(FATAL_ERROR
            "Invalid Last.fm build credential in ${env_name}: only printable ASCII characters are supported.")
    endif()
    string(REPLACE "\\" "\\\\" _escaped "${_val}")
    string(REPLACE "\"" "\\\"" _escaped "${_escaped}")
    set(${out_var} "${_escaped}" PARENT_SCOPE)
    unset(_val)
    unset(_trimmed)
    unset(_printable)
    unset(_escaped)
endfunction()

set(_muzaiten_lastfm_cli_rejected "")
set(_muzaiten_lastfm_cli_conflict "")
set(_muzaiten_lastfm_scrubbed_legacy FALSE)

foreach(_var IN ITEMS MUZAITEN_LASTFM_API_KEY MUZAITEN_LASTFM_SHARED_SECRET)
    if(DEFINED CACHE{${_var}})
        set(_cached_value "$CACHE{${_var}}")
        get_property(_cached_type CACHE "${_var}" PROPERTY TYPE)
        get_property(_cached_help CACHE "${_var}" PROPERTY HELPSTRING)

        # Scrub the cache entry immediately so neither successful configures nor
        # fatal errors can persist a credential value in CMakeCache.txt.
        unset(${_var} CACHE)
        unset(${_var})

        # Command-line -D arguments arrive with TYPE=UNINITIALIZED or CMake's
        # default CLI helpstring. Legacy persisted cache entries from earlier
        # build directories have TYPE=STRING with their stored helpstring and
        # are migrated by removal without failing reconfigure.
        set(_is_cli_arg FALSE)
        if("${_cached_type}" STREQUAL "UNINITIALIZED"
           OR "${_cached_help}" STREQUAL "No help, variable specified on the command line.")
            set(_is_cli_arg TRUE)
        endif()

        if(_is_cli_arg)
            if(NOT "${_cached_value}" STREQUAL "")
                list(APPEND _muzaiten_lastfm_cli_rejected "${_var}")
            elseif(NOT "$ENV{${_var}}" STREQUAL "")
                list(APPEND _muzaiten_lastfm_cli_conflict "${_var}")
            endif()
        else()
            set(_muzaiten_lastfm_scrubbed_legacy TRUE)
        endif()

        unset(_cached_value)
        unset(_cached_type)
        unset(_cached_help)
        unset(_is_cli_arg)
    elseif(DEFINED ${_var})
        unset(${_var})
    endif()
endforeach()

if(_muzaiten_lastfm_scrubbed_legacy)
    message(STATUS "Removed legacy cached Last.fm build credential entries from CMakeCache.txt")
endif()

if(_muzaiten_lastfm_cli_rejected)
    string(JOIN ", " _rejected_names ${_muzaiten_lastfm_cli_rejected})
    message(FATAL_ERROR
        "Last.fm build credentials (${_rejected_names}) must not be passed via -D or stored in CMakeCache.txt. "
        "Provide MUZAITEN_LASTFM_API_KEY and MUZAITEN_LASTFM_SHARED_SECRET through environment variables "
        "(or a local .env with Makefile / packaging/build-release.sh), or leave both unset for an unconfigured build.")
endif()

if(_muzaiten_lastfm_cli_conflict)
    string(JOIN ", " _conflict_names ${_muzaiten_lastfm_cli_conflict})
    message(FATAL_ERROR
        "Conflicting Last.fm build credential input for ${_conflict_names}: an empty -D argument was passed "
        "while the matching environment variable is non-empty. Control build credentials only through "
        "MUZAITEN_LASTFM_API_KEY and MUZAITEN_LASTFM_SHARED_SECRET environment variables.")
endif()

set(_muzaiten_lastfm_api_key "$ENV{MUZAITEN_LASTFM_API_KEY}")
set(_muzaiten_lastfm_shared_secret "$ENV{MUZAITEN_LASTFM_SHARED_SECRET}")

set(_muzaiten_lastfm_has_key FALSE)
if(NOT "${_muzaiten_lastfm_api_key}" STREQUAL "")
    set(_muzaiten_lastfm_has_key TRUE)
endif()

set(_muzaiten_lastfm_has_secret FALSE)
if(NOT "${_muzaiten_lastfm_shared_secret}" STREQUAL "")
    set(_muzaiten_lastfm_has_secret TRUE)
endif()

if(_muzaiten_lastfm_has_key AND NOT _muzaiten_lastfm_has_secret)
    unset(_muzaiten_lastfm_api_key)
    unset(_muzaiten_lastfm_shared_secret)
    message(FATAL_ERROR
        "Incomplete Last.fm build credentials: MUZAITEN_LASTFM_API_KEY is set without MUZAITEN_LASTFM_SHARED_SECRET. "
        "Set both environment variables or leave both unset.")
endif()

if(_muzaiten_lastfm_has_secret AND NOT _muzaiten_lastfm_has_key)
    unset(_muzaiten_lastfm_api_key)
    unset(_muzaiten_lastfm_shared_secret)
    message(FATAL_ERROR
        "Incomplete Last.fm build credentials: MUZAITEN_LASTFM_SHARED_SECRET is set without MUZAITEN_LASTFM_API_KEY. "
        "Set both environment variables or leave both unset.")
endif()

set(_MUZAITEN_LASTFM_API_KEY_LITERAL "")
set(_MUZAITEN_LASTFM_SHARED_SECRET_LITERAL "")
set(_muzaiten_lastfm_configured OFF)

if(_muzaiten_lastfm_has_key AND _muzaiten_lastfm_has_secret)
    _muzaiten_escape_lastfm_literal(
        "MUZAITEN_LASTFM_API_KEY"
        _muzaiten_lastfm_api_key
        _MUZAITEN_LASTFM_API_KEY_LITERAL
    )
    _muzaiten_escape_lastfm_literal(
        "MUZAITEN_LASTFM_SHARED_SECRET"
        _muzaiten_lastfm_shared_secret
        _MUZAITEN_LASTFM_SHARED_SECRET_LITERAL
    )
    set(_muzaiten_lastfm_configured ON)
endif()

set(_muzaiten_lastfm_private_dir "${CMAKE_CURRENT_BINARY_DIR}/private")
set(_muzaiten_lastfm_private_header "${_muzaiten_lastfm_private_dir}/LastFmBuildCredentials.h")
set(_muzaiten_lastfm_legacy_header "${CMAKE_CURRENT_BINARY_DIR}/generated/LastFmBuildCredentials.h")

if(EXISTS "${_muzaiten_lastfm_legacy_header}")
    file(REMOVE "${_muzaiten_lastfm_legacy_header}")
endif()

file(MAKE_DIRECTORY "${_muzaiten_lastfm_private_dir}")
file(CHMOD "${_muzaiten_lastfm_private_dir}"
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scrobble/LastFmBuildCredentials.h.in"
    "${_muzaiten_lastfm_private_header}"
    @ONLY
    FILE_PERMISSIONS OWNER_READ OWNER_WRITE
)

unset(_MUZAITEN_LASTFM_API_KEY_LITERAL)
unset(_MUZAITEN_LASTFM_SHARED_SECRET_LITERAL)
unset(_muzaiten_lastfm_api_key)
unset(_muzaiten_lastfm_shared_secret)
unset(_muzaiten_lastfm_has_key)
unset(_muzaiten_lastfm_has_secret)
unset(_muzaiten_lastfm_cli_rejected)
unset(_muzaiten_lastfm_cli_conflict)
unset(_muzaiten_lastfm_scrubbed_legacy)

set(MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED "${_muzaiten_lastfm_configured}" CACHE BOOL
    "Read-only status: whether the last configure populated private/LastFmBuildCredentials.h" FORCE)
mark_as_advanced(MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED)

if(_muzaiten_lastfm_configured)
    message(STATUS "Last.fm default build credentials: enabled (private build header)")
else()
    message(STATUS "Last.fm default build credentials: disabled")
endif()

unset(_muzaiten_lastfm_configured)
unset(_muzaiten_lastfm_private_dir)
unset(_muzaiten_lastfm_private_header)
unset(_muzaiten_lastfm_legacy_header)
