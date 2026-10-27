#pragma once

#include "reco/RadioProfile.h"

#include <QDialog>
#include <QHash>

class AppCore;
class CoreClient;
#include <functional>
class QComboBox;
class QCloseEvent;
class QDoubleSpinBox;
class QRadioButton;
class QPushButton;
class QSpinBox;
class QTimer;

class RadioCustomizationDialog final : public QDialog {
    Q_OBJECT

public:
    explicit RadioCustomizationDialog(CoreClient *client, QWidget *parent = nullptr);

protected:
    void reject() override;
    void closeEvent(QCloseEvent *event) override;

private:
    void reloadProfile();
    RadioProfile editedProfile() const;
    void previewEdits();
    void flushPreview();
    void updateHistoryButtons();
    void createProfile(bool duplicateActive);
    void renameProfile();
    void exportProfile();
    void importProfile();

    void queryState(std::function<bool(AppCore &, QString &)> action = {}, bool setBaseline = true);
    CoreClient *m_core = nullptr;
    RadioProfile m_activeProfile;
    QVector<RadioProfile> m_profileValues;
    bool m_canUndo = false;
    bool m_canRedo = false;
    quint64 m_revision = 0;
    QComboBox *m_profiles = nullptr;
    QHash<QString, QDoubleSpinBox *> m_weightControls;
    QSpinBox *m_decayStart = nullptr;
    QRadioButton *m_linear = nullptr;
    QRadioButton *m_exponential = nullptr;
    QDoubleSpinBox *m_noveltyFloor = nullptr;
    QDoubleSpinBox *m_ratingFloor = nullptr;
    QPushButton *m_undo = nullptr;
    QPushButton *m_redo = nullptr;
    QTimer *m_previewTimer = nullptr;
    RadioProfile m_revertBaseline;
    bool m_loading = false;
    bool m_previewDirty = false;
};
