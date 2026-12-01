#include "ui/ReadFailureBanner.h"

#include <QApplication>
#include <QColor>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPalette>
#include <QPushButton>
#include <QStringList>

namespace {

QString structuredDetailTooltip(const Async::Error &error)
{
    QStringList lines;
    if (!error.code.isEmpty()) {
        lines << QStringLiteral("Kind: %1").arg(error.code);
    }
    if (!error.operation.isEmpty()) {
        lines << QStringLiteral("Operation: %1").arg(error.operation);
    }
    if (!error.resourceKind.isEmpty()) {
        lines << QStringLiteral("Resource: %1").arg(error.resourceKind);
    }
    if (error.budget.has_value() || error.observed.has_value()) {
        QString limitLine;
        if (error.observed.has_value()) {
            limitLine += QStringLiteral("observed=%1").arg(*error.observed);
        }
        if (error.budget.has_value()) {
            if (!limitLine.isEmpty()) {
                limitLine += QStringLiteral(", ");
            }
            limitLine += QStringLiteral("limit=%1").arg(*error.budget);
        }
        if (!error.unit.isEmpty()) {
            limitLine += QLatin1Char(' ') + error.unit;
        }
        lines << limitLine;
    }
    return lines.join(QLatin1Char('\n'));
}

QColor blendColors(const QColor &base, const QColor &tint, double ratio)
{
    const double inv = 1.0 - ratio;
    return QColor::fromRgbF(
        static_cast<float>(base.redF() * inv + tint.redF() * ratio),
        static_cast<float>(base.greenF() * inv + tint.greenF() * ratio),
        static_cast<float>(base.blueF() * inv + tint.blueF() * ratio));
}

} // namespace

ReadFailureBanner::ReadFailureBanner(QWidget *parent)
    : QFrame(parent)
{
    setObjectName(QStringLiteral("ReadFailureBanner"));
    setFrameShape(QFrame::NoFrame);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);

    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(8);

    m_messageLabel = new QLabel(this);
    m_messageLabel->setObjectName(QStringLiteral("ReadFailureMessage"));
    m_messageLabel->setWordWrap(true);
    m_messageLabel->setTextFormat(Qt::PlainText);
    m_messageLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    layout->addWidget(m_messageLabel, 1);

    m_retryButton = new QPushButton(QStringLiteral("Retry"), this);
    m_retryButton->setObjectName(QStringLiteral("ReadFailureRetry"));
    m_retryButton->setAutoDefault(false);
    connect(m_retryButton, &QPushButton::clicked, this, &ReadFailureBanner::retryRequested);
    layout->addWidget(m_retryButton, 0, Qt::AlignVCenter);

    updateAppearance();
    hide();
}

void ReadFailureBanner::showError(const Async::Error &error, bool refreshFailed)
{
    m_error = error;
    m_refreshFailed = refreshFailed;

    const QString summary = Async::formatErrorSummary(error);
    const QString text = refreshFailed
        ? QStringLiteral("Refresh failed (showing last confirmed items). %1").arg(summary)
        : QStringLiteral("Could not load items. %1").arg(summary);

    m_messageLabel->setText(text);
    const QString tooltip = structuredDetailTooltip(error);
    setToolTip(tooltip);
    m_messageLabel->setToolTip(tooltip);
    setVisible(true);
}

void ReadFailureBanner::clearError()
{
    m_error = {};
    m_refreshFailed = false;
    m_messageLabel->clear();
    setToolTip({});
    m_messageLabel->setToolTip({});
    setVisible(false);
}

QString ReadFailureBanner::messageText() const
{
    return m_messageLabel ? m_messageLabel->text() : QString();
}

void ReadFailureBanner::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (!m_updatingAppearance
        && (event->type() == QEvent::PaletteChange
            || event->type() == QEvent::ApplicationPaletteChange
            || event->type() == QEvent::StyleChange
            || event->type() == QEvent::ThemeChange)) {
        updateAppearance();
    }
}

void ReadFailureBanner::updateAppearance()
{
    if (m_updatingAppearance) {
        return;
    }
    m_updatingAppearance = true;
    const QPalette pal = QApplication::palette();
    const QColor window = pal.color(QPalette::Window);
    const QColor text = pal.color(QPalette::WindowText);
    const bool dark = window.lightnessF() < 0.5;
    const QColor accent = dark ? QColor(214, 118, 84) : QColor(186, 68, 40);
    const QColor surface = blendColors(window, accent, dark ? 0.20 : 0.12);
    const QColor border = blendColors(window, accent, dark ? 0.52 : 0.42);
    const QString style = QStringLiteral(
        "QFrame#ReadFailureBanner { background-color: %1; border-bottom: 1px solid %2; }"
        "QLabel#ReadFailureMessage { color: %3; background: transparent; }")
                              .arg(surface.name(), border.name(), text.name());
    if (styleSheet() != style) {
        setStyleSheet(style);
    }
    m_updatingAppearance = false;
}
