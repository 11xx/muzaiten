#pragma once

#include "native/Utf8.h"

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace PlaybackRedaction {

inline bool isAsciiAlpha(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

inline bool isSchemeChar(char c) noexcept
{
    return isAsciiAlpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

inline bool isRemote(std::string_view uri)
{
    if (uri.empty() || !isAsciiAlpha(uri[0])) {
        return false;
    }
    std::size_t colon = std::string_view::npos;
    for (std::size_t i = 1; i < uri.size(); ++i) {
        const char c = uri[i];
        if (c == ':') {
            colon = i;
            break;
        }
        if (!isSchemeChar(c)) {
            return false;
        }
    }
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    return muzaiten::native::toLowerAscii(uri.substr(0, colon)) != "file";
}

// GStreamer and transport helpers can embed resolved URLs in error strings.
inline std::string text(std::string_view message)
{
    std::string out;
    std::size_t pos = 0;
    const std::size_t len = message.size();
    while (pos < len) {
        const std::size_t sep = message.find("://", pos);
        if (sep == std::string_view::npos) {
            if (!out.empty()) {
                out.append(message.substr(pos));
            }
            break;
        }
        std::size_t start = sep;
        while (start > pos && isSchemeChar(message[start - 1])) {
            --start;
        }
        // Trim leading non-alpha scheme characters (RFC 3986 scheme starts with ALPHA).
        while (start < sep && !isAsciiAlpha(message[start])) {
            ++start;
        }
        const std::size_t afterSep = sep + 3;
        std::size_t end = afterSep;
        while (end < len) {
            const char ch = message[end];
            if (std::isspace(static_cast<unsigned char>(ch)) != 0
                || ch == '<' || ch == '>' || ch == '"' || ch == '\'') {
                break;
            }
            ++end;
        }
        if (start < sep && end > afterSep) {
            if (out.empty()) {
                out.reserve(len);
            }
            out.append(message.substr(pos, start - pos));
            out.append("[media URL]");
            pos = end;
        } else {
            if (!out.empty()) {
                out.append(message.substr(pos, afterSep - pos));
            }
            pos = afterSep;
        }
    }
    return out.empty() ? std::string(message) : out;
}

inline std::string error(std::string_view message, const std::vector<std::string> &sourceUris, bool privateSource = false)
{
    bool sensitive = privateSource;
    for (const std::string &uri : sourceUris) {
        sensitive = sensitive || (!uri.empty() && isRemote(uri));
    }
    if (sensitive) {
        const std::string lower = muzaiten::native::toLowerAscii(message);
        for (const char *marker : {"internal data stream", "could not open audio device", "device is being used",
                                   "resource busy", "device or resource busy", "failed to open"}) {
            if (lower.find(marker) != std::string::npos) {
                return "Could not open audio device (it may be busy)";
            }
        }
        // Partial URLs, query fragments and credentials are not safe to retain.
        return "Stream playback failed";
    }
    return text(message);
}

} // namespace PlaybackRedaction
