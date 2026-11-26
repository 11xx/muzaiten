#pragma once

#include <memory>

class QDialog;
namespace AppPaths { struct Profile; }

namespace LegacyAdoptionDialog {
std::unique_ptr<QDialog> create(const AppPaths::Profile &profile);
int run(const AppPaths::Profile &profile);
}
