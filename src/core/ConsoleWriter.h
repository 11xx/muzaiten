#pragma once

#include <QByteArray>
#include <QString>
#include <QStringView>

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

    ConsoleWriter &operator<<(const QByteArray &bytes) noexcept
    {
        if (file_ != nullptr && !bytes.isEmpty()) {
            std::fwrite(bytes.constData(), 1, static_cast<std::size_t>(bytes.size()), file_);
        }
        return *this;
    }

    ConsoleWriter &operator<<(const QString &text)
    {
        if (file_ != nullptr && !text.isEmpty()) {
            const QByteArray utf8 = text.toUtf8();
            std::fwrite(utf8.constData(), 1, static_cast<std::size_t>(utf8.size()), file_);
        }
        return *this;
    }

    ConsoleWriter &operator<<(QStringView text)
    {
        if (file_ != nullptr && !text.isEmpty()) {
            const QByteArray utf8 = text.toUtf8();
            std::fwrite(utf8.constData(), 1, static_cast<std::size_t>(utf8.size()), file_);
        }
        return *this;
    }

    ConsoleWriter &operator<<(QLatin1StringView text) noexcept
    {
        if (file_ != nullptr && !text.isEmpty()) {
            std::fwrite(text.data(), 1, static_cast<std::size_t>(text.size()), file_);
        }
        return *this;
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
