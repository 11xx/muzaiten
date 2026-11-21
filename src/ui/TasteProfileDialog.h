#pragma once

#include <memory>

#include "app/StoreFile.h"

#include <QDialog>

class QComboBox;

namespace muzaiten::domain { class CorePath; }

class TasteProfileDialog final : public QDialog {
    Q_OBJECT
public:
    explicit TasteProfileDialog(StoreFile library, QString featuresPath, QWidget *parent = nullptr,
        std::shared_ptr<const muzaiten::domain::CorePath> selected = {});

signals:
    void startRequested(const QString &name);
    void stopRequested();
    void removed(const QString &name);

private:
    const StoreFile m_library;
    const std::shared_ptr<const muzaiten::domain::CorePath> m_selected;
    const QString m_featuresPath;
    void reload();
    void exportProfile();
    void importProfile();
    void removeProfile();
    QComboBox *m_seeds = nullptr;
};
