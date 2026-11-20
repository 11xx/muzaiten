#pragma once

#include "domain/DomainCoordinator.h"

void countViews(const muzaiten::domain::PairedRead &pair, const std::function<bool()> &stop);
