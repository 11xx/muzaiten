#pragma once

#include "core/AsyncResult.h"

#include <QFrame>

class QLabel;
class QPushButton;

class ReadFailureBanner final : public QFrame {
    Q_OBJECT

public:
    explicit ReadFailureBanner(QWidget *parent = nullptr);

    void showError(const Async::Error &error, bool refreshFailed);
    void clearError();

    bool hasError() const { return !m_error.isEmpty(); }
    bool isRefreshFailure() const { return m_refreshFailed; }
    const Async::Error &error() const { return m_error; }
    QString messageText() const;
    QPushButton *retryButton() const { return m_retryButton; }

signals:
    void retryRequested();

protected:
    void changeEvent(QEvent *event) override;

private:
    void updateAppearance();

    Async::Error m_error;
    bool m_refreshFailed = false;
    bool m_updatingAppearance = false;
    QLabel *m_messageLabel = nullptr;
    QPushButton *m_retryButton = nullptr;
};
