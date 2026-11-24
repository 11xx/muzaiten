#pragma once

#include <QString>

class QWidget;

namespace CheckpointRestoreDialog {
void open(QWidget *parent, const QString &recoveryFolder);
}
