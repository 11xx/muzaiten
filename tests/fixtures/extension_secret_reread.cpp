// Inject transfer faults around calls to a real disposable Secret Service.
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <dlfcn.h>
#include <cstring>

extern "C" GVariant *g_dbus_connection_call_sync(
    GDBusConnection *connection, const gchar *destination, const gchar *path,
    const gchar *interface, const gchar *method, GVariant *args, const GVariantType *type,
    GDBusCallFlags flags, gint timeout, GCancellable *cancel, GError **error)
{
    static const auto actual = reinterpret_cast<decltype(&g_dbus_connection_call_sync)>(
        dlsym(RTLD_NEXT, "g_dbus_connection_call_sync"));
    static thread_local bool committed = false;
    if (committed && std::strcmp(method, "GetSecret") == 0) {
        committed = false;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "synthetic reread refusal");
        return nullptr;
    }
    if (std::strcmp(method, "ReadAlias") == 0 && g_getenv("MUZAITEN_TEST_VOLATILE_KEYRING")) {
        const char *alias = nullptr;
        g_variant_get(args, "(&s)", &alias);
        if (std::strcmp(alias, "session") == 0) args = g_variant_new("(s)", "default");
    }
    const auto *gate = g_getenv("MUZAITEN_TEST_KEYRING_DELETE_GATE");
    if (gate && std::strcmp(method, "Delete") == 0) {
        g_autofree char *arm = g_build_filename(gate, "arm", nullptr);
        if (g_unlink(arm) == 0) {
            g_autofree char *held = g_build_filename(gate, "held", nullptr);
            g_autofree char *release = g_build_filename(gate, "release", nullptr);
            g_autofree char *refuse = g_build_filename(gate, "refuse", nullptr);
            g_file_set_contents(held, "", 0, nullptr);
            const auto deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
            while (!g_file_test(release, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < deadline)
                g_usleep(5000);
            if (!g_file_test(release, G_FILE_TEST_EXISTS) || g_file_test(refuse, G_FILE_TEST_EXISTS)) {
                g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "synthetic delete refusal");
                return nullptr;
            }
        }
    }
    auto *reply = actual(connection, destination, path, interface, method, args, type, flags, timeout, cancel, error);
    if (reply && std::strcmp(method, "CreateItem") == 0) {
        if (g_getenv("MUZAITEN_TEST_FAIL_KEYRING_REREAD")) committed = true;
        if (g_getenv("MUZAITEN_TEST_UNCERTAIN_KEYRING_WRITE")) {
            g_variant_unref(reply);
            g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY, "synthetic lost create acknowledgement");
            return nullptr;
        }
    }
    return reply;
}
