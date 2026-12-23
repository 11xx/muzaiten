#pragma once

#include <string>
#include <vector>

int runPortableImport(std::vector<std::string> arguments, bool json);
int runPortableExport(std::vector<std::string> arguments, bool json);
int runPortableMatches(std::vector<std::string> arguments, bool json, bool decision);
int runPortableProposals(std::vector<std::string> arguments, bool json);
