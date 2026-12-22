#pragma once

#include <cstdarg>
#include <functional>
#include <string>
#include <string_view>

namespace muzaiten::native {

enum class LogLevel {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

// Sets category filter rules using QT_LOGGING_RULES syntax, e.g.:
//   "muzaiten.*.debug=true\nmuzaiten.*.info=false"
// Environment variables MUZAITEN_LOG and QT_LOGGING_RULES are loaded once on
// first use and may be overridden via setLogFilterRules().
void setLogFilterRules(std::string_view rules);

[[nodiscard]] bool isLogEnabled(std::string_view category, LogLevel level);

using LogSink = std::function<void(LogLevel level, std::string_view category, std::string_view message)>;

// Installs an optional sink invoked for enabled log messages instead of stderr.
// Pass an empty LogSink to restore default stderr output. Returns the previous sink.
LogSink setLogSink(LogSink sink);

void logMessage(LogLevel level, std::string_view category, std::string_view message);

void logDebug(std::string_view message);
void logDebug(std::string_view category, std::string_view message);

void logInfo(std::string_view message);
void logInfo(std::string_view category, std::string_view message);

void logWarn(std::string_view message);
void logWarn(std::string_view category, std::string_view message);

void logError(std::string_view message);
void logError(std::string_view category, std::string_view message);

[[nodiscard]] std::string formatLogString(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

void logDebugf(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

void logInfof(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

void logWarnf(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

void logErrorf(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

} // namespace muzaiten::native
