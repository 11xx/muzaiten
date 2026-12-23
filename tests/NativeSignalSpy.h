#pragma once

#include "native/Signal.h"

#include <QList>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVector>

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace muzaiten::test {

namespace detail {

template <typename T>
QVariant toSpyVariant(const T &value)
{
    using Decayed = std::decay_t<T>;
    if constexpr (std::is_same_v<Decayed, const char *> || std::is_same_v<Decayed, char *>) {
        return QVariant::fromValue(value != nullptr ? QString::fromUtf8(value) : QString{});
    } else if constexpr (std::is_same_v<Decayed, std::string>) {
        return QVariant::fromValue(QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size())));
    } else if constexpr (std::is_same_v<Decayed, std::string_view>) {
        return QVariant::fromValue(QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size())));
    } else if constexpr (std::is_same_v<Decayed, std::vector<int>>) {
        return QVariant::fromValue(QVector<int>(value.begin(), value.end()));
    } else {
        return QVariant::fromValue(value);
    }
}

} // namespace detail

// Drop-in QSignalSpy-like recorder for muzaiten::native::Signal<Args...> in QtTest suites.
template <typename... Args>
class NativeSignalSpy final {
public:
    explicit NativeSignalSpy(muzaiten::native::Signal<Args...> &sig)
        : m_conn(sig.connectScoped([this](Args... args) {
              QVariantList row;
              row.reserve(static_cast<qsizetype>(sizeof...(Args)));
              (row.append(detail::toSpyVariant(args)), ...);
              m_rows.append(std::move(row));
          }))
    {
    }

    int count() const { return static_cast<int>(m_rows.size()); }
    int size() const { return static_cast<int>(m_rows.size()); }
    bool isEmpty() const { return m_rows.isEmpty(); }
    void clear() { m_rows.clear(); }

    const QVariantList &at(int i) const { return m_rows.at(i); }
    const QVariantList &operator[](int i) const { return m_rows[i]; }
    const QVariantList &first() const { return m_rows.first(); }
    const QVariantList &last() const { return m_rows.last(); }

    auto begin() const { return m_rows.begin(); }
    auto end() const { return m_rows.end(); }

private:
    QList<QVariantList> m_rows;
    muzaiten::native::ScopedConnection m_conn;
};

template <typename... Args>
NativeSignalSpy(muzaiten::native::Signal<Args...> &) -> NativeSignalSpy<Args...>;

} // namespace muzaiten::test
