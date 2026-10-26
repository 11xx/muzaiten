#pragma once

namespace ThreadGuard {
void markGuiThread();
bool onGuiThread();
void assertNotGui(const char *operation);
}

#define MUZAITEN_ASSERT_NOT_GUI(operation) ::ThreadGuard::assertNotGui(operation)
