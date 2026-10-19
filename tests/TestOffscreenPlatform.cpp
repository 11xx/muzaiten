#include <QByteArrayView>
#include <QtGlobal>

// Linked into every test executable. A test inherits the platform of the shell
// that starts it, so one run directly from a desktop shell would open its
// windows and modal dialogs on that desktop. MUZAITEN_TEST_DISPLAY keeps the
// inherited platform, to watch a test draw.
namespace {
[[maybe_unused]] const bool offscreenPlatform = [] {
    if (!qEnvironmentVariableIsSet("MUZAITEN_TEST_DISPLAY")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    return true;
}();
} // namespace
