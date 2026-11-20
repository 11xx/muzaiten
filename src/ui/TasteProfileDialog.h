#pragma once

#include "app/StoreFile.h"

#include <QDialog>

class QComboBox;

class TasteProfileDialog final : public QDialog {
    Q_OBJECT
public:
    explicit TasteProfileDialog(StoreFile library, QString featuresPath, QWidget *parent = nullptr);

signals:
    void startRequested(const QString &name);
    void stopRequested();
    void removed(const QString &name);

private:
    const StoreFile m_library;
    const QString m_featuresPath;
    void reload();
    void exportProfile();
    void importProfile();
    void removeProfile();
    QComboBox *m_seeds = nullptr;
};
