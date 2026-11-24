#pragma once

class CoreClient;
class QWidget;

namespace RecoveryFolderDialog {
void offer(CoreClient &core, QWidget *window);
void open(CoreClient &core, QWidget *window);
}
