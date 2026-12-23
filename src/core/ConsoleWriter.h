#pragma once

#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>

namespace muzaiten::core {

// Lightweight UTF-8 writer to a stdio FILE* stream (stdout/stderr).
// Flushes on explicit flush() and on destruction.
class ConsoleWriter {
public:
    explicit ConsoleWriter(std::FILE *file) noexcept
        : file_(file)
    {
    }

    ~ConsoleWriter() { flush(); }

    ConsoleWriter(const ConsoleWriter &) = delete;
    ConsoleWriter &operator=(const ConsoleWriter &) = delete;
    ConsoleWriter(ConsoleWriter &&) = delete;
    ConsoleWriter &operator=(ConsoleWriter &&) = delete;

    void flush() noexcept
    {
        if (file_ != nullptr) {
            std::fflush(file_);
        }
    }

    ConsoleWriter &operator<<(char ch) noexcept
    {
        if (file_ != nullptr) {
            std::fputc(static_cast<unsigned char>(ch), file_);
        }
        return *this;
    }

    ConsoleWriter &operator<<(const char *text) noexcept
    {
        if (file_ != nullptr && text != nullptr) {
            std::fputs(text, file_);
        }
        return *this;
    }

    ConsoleWriter &operator<<(std::string_view text) noexcept
    {
        if (file_ != nullptr && !text.empty()) {
            std::fwrite(text.data(), 1, text.size(), file_);
        }
        return *this;
    }

    ConsoleWriter &operator<<(const std::string &text) noexcept
    {
        return (*this) << std::string_view(text);
    }

    template <class T>
        requires (std::is_arithmetic_v<T> && !std::is_same_v<T, char> && !std::is_same_v<T, bool>)
    ConsoleWriter &operator<<(T value)
    {
        return (*this) << std::to_string(value);
    }

    ConsoleWriter &operator<<(bool value) noexcept
    {
        return (*this) << (value ? "true" : "false");
    }

private:
    std::FILE *file_ = nullptr;
};

} // namespace muzaiten::core
