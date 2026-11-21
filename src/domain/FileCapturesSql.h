#pragma once

#include "domain/CoreSql.h"
#include "domain/DomainCommands.h"

namespace muzaiten::domain::detail {

FileCaptureAdmission admitFileCapture(const Database &db, const CompleteFileCapture &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit);
void verifyFileRead(const Database &db, const CompleteFileCapture &command);
void deferFileCapture(const Database &db, const DeferFileCapture &command);
void finishFileScan(const Database &db, const FinishFileScan &command);

}
