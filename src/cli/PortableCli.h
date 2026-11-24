#pragma once

#include <QStringList>

int runPortableImport(QStringList arguments, bool json);
int runPortableExport(QStringList arguments, bool json);
int runPortableMatches(QStringList arguments, bool json, bool decision);
int runPortableProposals(QStringList arguments, bool json);
