#include "native/Log.h"

#include "native/Utf8.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace muzaiten::native {

namespace {

struct FilterRule {
    std::string pattern;
    std::optional<LogLevel> level;
    bool enabled = true;
};

struct LogState {
    std::mutex mutex;
    bool initialized = false;
    std::vector<FilterRule> rules;
    LogSink sink;
};

LogState &logState()
{
    static LogState state;
    return state;
}

std::optional<LogLevel> parseLevelName(std::string_view name)
{
    const std::string lower = toLowerAscii(name);
    if (lower == "debug") {
        return LogLevel::Debug;
    }
    if (lower == "info") {
        return LogLevel::Info;
    }
    if (lower == "warning" || lower == "warn") {
        return LogLevel::Warn;
    }
    if (lower == "critical" || lower == "error") {
        return LogLevel::Error;
    }
    return std::nullopt;
}

bool matchWildcard(std::string_view pattern, std::string_view text)
{
    if (pattern.empty() || pattern == "*") {
        return true;
    }
    size_t p = 0;
    size_t t = 0;
    size_t starP = std::string_view::npos;
    size_t starT = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            starP = p++;
            starT = t;
        } else if (starP != std::string_view::npos) {
            p = starP + 1;
            t = ++starT;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

void appendRulesLocked(std::vector<FilterRule> &out, std::string_view text)
{
    for (const std::string_view rawLine : split(text, '\n', false)) {
        for (const std::string_view part : split(rawLine, ';', false)) {
            const std::string_view item = trim(part);
            if (item.empty() || item.front() == '#') {
                continue;
            }
            const size_t eq = item.find('=');
            if (eq == std::string_view::npos) {
                continue;
            }
            std::string_view lhs = trim(item.substr(0, eq));
            const std::string rhs = toLowerAscii(trim(item.substr(eq + 1)));
            bool enabled = false;
            if (rhs == "true" || rhs == "1" || rhs == "yes") {
                enabled = true;
            } else if (rhs == "false" || rhs == "0" || rhs == "no") {
                enabled = false;
            } else {
                continue;
            }

            std::optional<LogLevel> level;
            const size_t dot = lhs.rfind('.');
            if (dot != std::string_view::npos) {
                if (auto parsed = parseLevelName(lhs.substr(dot + 1))) {
                    level = parsed;
                    lhs = lhs.substr(0, dot);
                }
            }
            out.push_back(FilterRule{std::string(lhs), level, enabled});
        }
    }
}

void ensureInitializedLocked(LogState &state)
{
    if (state.initialized) {
        return;
    }
    state.initialized = true;
    if (const char *qtRules = std::getenv("QT_LOGGING_RULES"); qtRules != nullptr && *qtRules != '\0') {
        appendRulesLocked(state.rules, qtRules);
    }
    if (const char *mztRules = std::getenv("MUZAITEN_LOG"); mztRules != nullptr && *mztRules != '\0') {
        appendRulesLocked(state.rules, mztRules);
    }
}

std::string vformatString(const char *fmt, va_list args)
{
    if (fmt == nullptr) {
        return {};
    }
    va_list copy;
    va_copy(copy, args);
    const int needed = std::vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    std::vsnprintf(out.data(), out.size() + 1, fmt, args);
    return out;
}

} // namespace

void setLogFilterRules(std::string_view rules)
{
    auto &state = logState();
    std::scoped_lock lock(state.mutex);
    state.initialized = true;
    state.rules.clear();
    appendRulesLocked(state.rules, rules);
    // Environment variables override code defaults (same precedence as Qt).
    if (const char *qtRules = std::getenv("QT_LOGGING_RULES"); qtRules != nullptr && *qtRules != '\0') {
        appendRulesLocked(state.rules, qtRules);
    }
    if (const char *mztRules = std::getenv("MUZAITEN_LOG"); mztRules != nullptr && *mztRules != '\0') {
        appendRulesLocked(state.rules, mztRules);
    }
}

bool isLogEnabled(std::string_view category, LogLevel level)
{
    auto &state = logState();
    std::scoped_lock lock(state.mutex);
    ensureInitializedLocked(state);

    bool enabled = (level != LogLevel::Debug);
    for (const auto &rule : state.rules) {
        if (rule.level.has_value() && *rule.level != level) {
            continue;
        }
        if (matchWildcard(rule.pattern, category)) {
            enabled = rule.enabled;
        }
    }
    return enabled;
}

LogSink setLogSink(LogSink sink)
{
    auto &state = logState();
    std::scoped_lock lock(state.mutex);
    LogSink prev = std::move(state.sink);
    state.sink = std::move(sink);
    return prev;
}

void logMessage(LogLevel level, std::string_view category, std::string_view message)
{
    if (!isLogEnabled(category, level)) {
        return;
    }

    LogSink sinkCopy;
    {
        auto &state = logState();
        std::scoped_lock lock(state.mutex);
        sinkCopy = state.sink;
    }
    if (sinkCopy) {
        sinkCopy(level, category, message);
        return;
    }

    static std::mutex writeMutex;
    std::scoped_lock lock(writeMutex);
    if (!category.empty()) {
        std::fwrite(category.data(), 1, category.size(), stderr);
        std::fwrite(": ", 1, 2, stderr);
    }
    if (!message.empty()) {
        std::fwrite(message.data(), 1, message.size(), stderr);
    }
    if (message.empty() || message.back() != '\n') {
        std::fputc('\n', stderr);
    }
    std::fflush(stderr);
}

void logDebug(std::string_view message)
{
    logMessage(LogLevel::Debug, {}, message);
}

void logDebug(std::string_view category, std::string_view message)
{
    logMessage(LogLevel::Debug, category, message);
}

void logInfo(std::string_view message)
{
    logMessage(LogLevel::Info, {}, message);
}

void logInfo(std::string_view category, std::string_view message)
{
    logMessage(LogLevel::Info, category, message);
}

void logWarn(std::string_view message)
{
    logMessage(LogLevel::Warn, {}, message);
}

void logWarn(std::string_view category, std::string_view message)
{
    logMessage(LogLevel::Warn, category, message);
}

void logError(std::string_view message)
{
    logMessage(LogLevel::Error, {}, message);
}

void logError(std::string_view category, std::string_view message)
{
    logMessage(LogLevel::Error, category, message);
}

std::string formatLogString(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    std::string out = vformatString(fmt, args);
    va_end(args);
    return out;
}

void logDebugf(const char *fmt, ...)
{
    if (!isLogEnabled({}, LogLevel::Debug)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const std::string out = vformatString(fmt, args);
    va_end(args);
    logMessage(LogLevel::Debug, {}, out);
}

void logInfof(const char *fmt, ...)
{
    if (!isLogEnabled({}, LogLevel::Info)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const std::string out = vformatString(fmt, args);
    va_end(args);
    logMessage(LogLevel::Info, {}, out);
}

void logWarnf(const char *fmt, ...)
{
    if (!isLogEnabled({}, LogLevel::Warn)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const std::string out = vformatString(fmt, args);
    va_end(args);
    logMessage(LogLevel::Warn, {}, out);
}

void logErrorf(const char *fmt, ...)
{
    if (!isLogEnabled({}, LogLevel::Error)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const std::string out = vformatString(fmt, args);
    va_end(args);
    logMessage(LogLevel::Error, {}, out);
}

} // namespace muzaiten::native
