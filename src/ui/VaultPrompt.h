#pragma once

class CoreClient;
class QString;
class QWidget;

void openVaultPrompt(CoreClient &client, QWidget *parent, bool create, const QString &prefix);
