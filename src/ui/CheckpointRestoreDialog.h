#pragma once

#include <memory>

#include <QString>

class QDialog;
class QWidget;
namespace AppPaths { struct Profile; }

namespace CheckpointRestoreDialog {
void open(QWidget *parent, const QString &recoveryFolder);
std::unique_ptr<QDialog> create(const AppPaths::Profile &targetProfile, const QString &recoveryFolder = {});
int run(const AppPaths::Profile &targetProfile, const QString &recoveryFolder = {});
}
