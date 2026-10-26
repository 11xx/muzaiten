#pragma once

#include <QString>
#include <QtTypes>
#include <optional>

namespace Async {
using RequestId = quint64;
using Revision = quint64;
enum class Status { Ok, Canceled, Superseded, Failed };
struct Error {
    QString code;
    QString message;
};
template <typename T> struct Result {
    RequestId request = 0;
    Revision revision = 0;
    Status status = Status::Failed;
    std::optional<T> value;
    Error error;
    bool ok() const { return status == Status::Ok && value.has_value(); }
};
class Fence {
public:
    RequestId issue() { return ++m_latest; }
    bool current(RequestId request) const { return request == m_latest; }
    void invalidate() { ++m_latest; }
private:
    RequestId m_latest = 0;
};
}
