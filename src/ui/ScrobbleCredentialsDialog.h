#pragma once

#include "scrobble/ScrobbleSessions.h"

class CoreClient;
class QComboBox;
class QWidget;
struct ScrobbleDestination;

QComboBox *scrobbleStorageChoices(QWidget *parent);
ExtensionSecretBackend selectedScrobbleStorage(const QComboBox *choice);
QString scrobbleStorageOutcome(ScrobbleSessions::Result result);
void showScrobbleCredentials(CoreClient &client, QWidget *parent, const ScrobbleDestination &destination);
