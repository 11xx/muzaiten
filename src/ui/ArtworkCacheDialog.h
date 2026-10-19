#pragma once

#include "scanner/ArtworkCache.h"

#include <QDialog>

class QLabel;
class QPushButton;
class QSpinBox;

// Shows what the artwork cache holds and sets its budget: either following
// the recommendation computed for this library, or a fixed size the user
// typed.
class ArtworkCacheDialog final : public QDialog {
    Q_OBJECT

public:
    // userBudgetBytes is the saved budget, 0 when the recommendation is followed.
    ArtworkCacheDialog(const ArtworkCacheUsage &usage, qint64 userBudgetBytes, QWidget *parent = nullptr);

    // Refreshes the figures; the budget the user is editing is kept.
    void setUsage(const ArtworkCacheUsage &usage);
    bool followsRecommendation() const { return m_followsRecommendation; }
    // The fixed budget; meaningful when followsRecommendation() is false.
    qint64 budgetBytes() const;

private:
    void useRecommended();
    void refreshNotes();

    ArtworkCacheUsage m_usage;
    bool m_followsRecommendation = true;
    bool m_settingValue = false;
    QLabel *m_usageLabel = nullptr;
    QLabel *m_albumsLabel = nullptr;
    QLabel *m_recommendedLabel = nullptr;
    QLabel *m_explanation = nullptr;
    QSpinBox *m_budget = nullptr;
    QPushButton *m_useRecommended = nullptr;
    QLabel *m_mode = nullptr;
    QWidget *m_warningRow = nullptr;
    QLabel *m_warning = nullptr;
};
