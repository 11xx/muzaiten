#include "ui/ArtworkCacheDialog.h"

#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSpinBox>
#include <QStyle>
#include <QVBoxLayout>

#include <algorithm>

namespace {
constexpr qint64 kMiB = 1024 * 1024;
constexpr int kMinBudgetMiB = 16;
constexpr int kMaxBudgetMiB = 1024 * 1024;

QString dataSize(qint64 bytes)
{
    return QLocale().formattedDataSize(bytes, bytes >= 1024 * kMiB ? 1 : 0, QLocale::DataSizeIecFormat);
}

int toMiB(qint64 bytes)
{
    return static_cast<int>(std::clamp<qint64>((bytes + kMiB - 1) / kMiB, kMinBudgetMiB, kMaxBudgetMiB));
}

QLabel *noteLabel(QWidget *parent)
{
    auto *label = new QLabel(parent);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return label;
}
} // namespace

ArtworkCacheDialog::ArtworkCacheDialog(const ArtworkCacheUsage &usage, qint64 userBudgetBytes, QWidget *parent)
    : QDialog(parent)
    , m_usage(usage)
    , m_followsRecommendation(userBudgetBytes <= 0)
{
    setWindowTitle(QStringLiteral("Artwork cache"));

    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    m_usageLabel = new QLabel(this);
    m_usageLabel->setObjectName(QStringLiteral("ArtworkCacheUsage"));
    form->addRow(QStringLiteral("In use:"), m_usageLabel);
    m_albumsLabel = new QLabel(this);
    m_albumsLabel->setObjectName(QStringLiteral("ArtworkCacheAlbums"));
    form->addRow(QStringLiteral("Albums in library:"), m_albumsLabel);
    m_recommendedLabel = new QLabel(this);
    m_recommendedLabel->setObjectName(QStringLiteral("ArtworkCacheRecommended"));
    form->addRow(QStringLiteral("Recommended:"), m_recommendedLabel);
    m_explanation = noteLabel(this);
    m_explanation->setObjectName(QStringLiteral("ArtworkCacheExplanation"));
    form->addRow(m_explanation);

    auto *budgetRow = new QHBoxLayout;
    m_budget = new QSpinBox(this);
    m_budget->setObjectName(QStringLiteral("ArtworkCacheBudget"));
    m_budget->setRange(kMinBudgetMiB, kMaxBudgetMiB);
    m_budget->setSingleStep(64);
    m_budget->setSuffix(QStringLiteral(" MiB"));
    m_budget->setGroupSeparatorShown(true);
    m_useRecommended = new QPushButton(QStringLiteral("Use recommended"), this);
    m_useRecommended->setObjectName(QStringLiteral("ArtworkCacheUseRecommended"));
    m_useRecommended->setAutoDefault(false);
    budgetRow->addWidget(m_budget, 1);
    budgetRow->addWidget(m_useRecommended);
    auto *budgetLabel = new QLabel(QStringLiteral("&Budget:"), this);
    budgetLabel->setBuddy(m_budget);
    form->addRow(budgetLabel, budgetRow);

    m_mode = noteLabel(this);
    m_mode->setObjectName(QStringLiteral("ArtworkCacheMode"));
    form->addRow(m_mode);

    m_warningRow = new QWidget(this);
    auto *warningLayout = new QHBoxLayout(m_warningRow);
    warningLayout->setContentsMargins(0, 0, 0, 0);
    auto *warningIcon = new QLabel(m_warningRow);
    const int iconSize = style()->pixelMetric(QStyle::PM_SmallIconSize, nullptr, this);
    warningIcon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning, nullptr, this).pixmap(iconSize, iconSize));
    warningIcon->setAlignment(Qt::AlignTop);
    m_warning = noteLabel(m_warningRow);
    m_warning->setObjectName(QStringLiteral("ArtworkCacheWarning"));
    m_warning->setText(QStringLiteral(
        "This is below the recommendation. Covers that do not fit are regenerated while scrolling."));
    warningLayout->addWidget(warningIcon, 0, Qt::AlignTop);
    warningLayout->addWidget(m_warning, 1);
    form->addRow(m_warningRow);
    layout->addLayout(form);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addStretch(1);
    layout->addWidget(buttons);

    m_settingValue = true;
    m_budget->setValue(toMiB(m_followsRecommendation ? usage.recommendation.bytes : userBudgetBytes));
    m_settingValue = false;
    connect(m_budget, &QSpinBox::valueChanged, this, [this] {
        if (!m_settingValue) m_followsRecommendation = false;
        refreshNotes();
    });
    connect(m_useRecommended, &QPushButton::clicked, this, &ArtworkCacheDialog::useRecommended);
    setUsage(usage);
    setMinimumWidth(fontMetrics().averageCharWidth() * 62);
}

void ArtworkCacheDialog::setUsage(const ArtworkCacheUsage &usage)
{
    m_usage = usage;
    const QLocale locale;
    m_usageLabel->setText(usage.persistent
        ? QStringLiteral("%1 covers, %2 on disk").arg(locale.toString(usage.covers), dataSize(usage.diskBytes))
        : QStringLiteral("Unavailable; covers load from their source without caching"));
    m_albumsLabel->setText(locale.toString(usage.inputs.albumCount));
    m_recommendedLabel->setText(dataSize(usage.recommendation.bytes));

    QString explanation = QStringLiteral(
        "Holds every album in your library at the album grid's current cover size (%1\u00a0px), "
        "plus art for the %2 albums played most recently.")
        .arg(usage.inputs.gridSize).arg(ArtworkSizing::kRecentNowPlayingCovers);
    if (!usage.recommendation.gridMeasured) {
        explanation += QStringLiteral(" Cover sizes are estimated until the cache holds %1 covers at that size.")
            .arg(ArtworkSizing::kMeasuredSampleMinimum);
    }
    if (usage.recommendation.limitedByFreeSpace) {
        explanation += QStringLiteral(" Limited to a quarter of the free disk space; the whole library needs %1.")
            .arg(dataSize(usage.recommendation.unboundedBytes));
    }
    m_explanation->setText(explanation);
    if (m_followsRecommendation) {
        m_settingValue = true;
        m_budget->setValue(toMiB(usage.recommendation.bytes));
        m_settingValue = false;
    }
    refreshNotes();
}

qint64 ArtworkCacheDialog::budgetBytes() const
{
    return static_cast<qint64>(m_budget->value()) * kMiB;
}

void ArtworkCacheDialog::useRecommended()
{
    m_followsRecommendation = true;
    m_settingValue = true;
    m_budget->setValue(toMiB(m_usage.recommendation.bytes));
    m_settingValue = false;
    refreshNotes();
}

void ArtworkCacheDialog::refreshNotes()
{
    m_mode->setText(m_followsRecommendation
        ? QStringLiteral("Follows the recommendation as your library changes.")
        : QStringLiteral("Fixed budget; it stays at this size as your library changes."));
    m_useRecommended->setEnabled(!m_followsRecommendation);
    m_warningRow->setVisible(!m_followsRecommendation && budgetBytes() < m_usage.recommendation.bytes);
}
