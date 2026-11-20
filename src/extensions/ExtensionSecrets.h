#pragma once

#include "extensions/ExtensionTypes.h"
#include <QDeadlineTimer>
#include <QObject>
#include <functional>
#include <memory>

class ExtensionSecrets final : public QObject {
public:
    enum class Operation { Get, Put, Delete };
    enum class Result { Ok, Missing, Locked, Denied, Unavailable, Busy, Cancelled };
    static inline const QString capability = QStringLiteral("secrets");
    static constexpr qsizetype maxValueBytes = 16 * 1024;

    using Active = std::function<bool()>;
    using Reply = std::function<void(Result, QByteArray)>;

    explicit ExtensionSecrets(QStringList profilePaths, ExtensionSecretBackend backend);
    ~ExtensionSecrets() override;
    ExtensionSecretStatus status() const;
    void selectBackend(ExtensionSecretBackend backend);
    void request(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                 const QString &slot, Operation operation, QByteArray value, QDeadlineTimer deadline,
                 Active active, Reply reply);
    void stop();
    bool idle() const;

    std::function<void()> changed;

private:
    class Impl;
    std::unique_ptr<Impl> d;
};
