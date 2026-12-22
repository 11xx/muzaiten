#pragma once

#include <QObject>
#include <QString>
#include <functional>
#include <future>

namespace muzaiten::domain {

struct PortableReadGate;

// One registration per frontend read lane. The lane releases its reusable
// handles after earlier reads finish, then serves queued reads after WAL restore.
class PortableReadLane final : public QObject {
public:
    PortableReadLane(QString file, std::function<void()> closeIdle);
    ~PortableReadLane() override;

private:
    friend class PortableReadBarrier;
    friend struct PortableReadGate;
    QString file;
    std::function<void()> closeIdle;
};

class PortableReadBarrier final {
public:
    explicit PortableReadBarrier(QString file);
    ~PortableReadBarrier();

private:
    QString file;
    std::promise<void> resume;
};

}
