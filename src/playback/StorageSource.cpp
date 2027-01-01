#include "playback/StorageSource.h"

#include <gst/base/gstbasesrc.h>
#include <gst/gst.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// One read from storage. Demuxers ask for a few KiB at a time.
constexpr std::uint64_t kWindow = 256 * 1024;
// The playing position, the one after it, and an index read on the side.
constexpr std::size_t kWindows = 4;
// Threads that may wait for storage at once, stuck ones included.
constexpr int kMaxReaders = 32;

std::atomic<int> readers{0};

// The file and its reader thread. The thread holds a reference, so a call that
// is stuck in the kernel outlives the element that wanted it.
class Reader final : public std::enable_shared_from_this<Reader> {
public:
    enum class Result { Ok, End, Interrupted, Failed };

    explicit Reader(std::string path)
        : m_path(std::move(path))
    {
    }

    void start()
    {
        if (readers.fetch_add(1) >= kMaxReaders) {
            --readers;
            fail(ETIMEDOUT);
            return;
        }
        try {
            std::thread([self = shared_from_this()] {
                ::pthread_setname_np(::pthread_self(), "mzt-file-read");
                self->run();
                --readers;
            }).detach();
        } catch (const std::system_error &error) {
            --readers;
            fail(error.code().value());
        }
    }

    void close()
    {
        std::scoped_lock lock(m_mutex);
        m_closing = true;
        m_changed.notify_all();
    }

    void interrupt(bool on)
    {
        std::scoped_lock lock(m_mutex);
        m_interrupted = on;
        m_changed.notify_all();
    }

    std::chrono::milliseconds waited()
    {
        std::scoped_lock lock(m_mutex);
        if (!m_since) return {};
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - *m_since);
    }

    int error()
    {
        std::scoped_lock lock(m_mutex);
        return m_error;
    }

    // The size as last seen, without waiting.
    std::optional<std::uint64_t> knownSize()
    {
        std::scoped_lock lock(m_mutex);
        return m_open ? std::optional(m_size) : std::nullopt;
    }

    std::optional<std::uint64_t> waitForSize()
    {
        std::unique_lock lock(m_mutex);
        m_changed.wait(lock, [&] { return m_open || m_error || m_interrupted; });
        return m_open ? std::optional(m_size) : std::nullopt;
    }

    // Copies up to size bytes. Fewer only at the end of the file.
    Result read(std::uint64_t offset, char *out, std::size_t size, std::size_t &copied)
    {
        copied = 0;
        std::unique_lock lock(m_mutex);
        while (copied < size) {
            const std::uint64_t at = offset + copied;
            Window *window = nullptr;
            m_changed.wait(lock, [&] {
                window = find(at);
                if (window || m_error || m_interrupted) {
                    if (m_open || m_error) m_since.reset();
                    return true;
                }
                if (!m_since) m_since = std::chrono::steady_clock::now();
                if (m_wanted != at / kWindow) {
                    m_wanted = at / kWindow;
                    m_changed.notify_all();
                }
                return false;
            });
            if (m_interrupted) return Result::Interrupted;
            if (!window) return Result::Failed;
            window->used = ++m_uses;
            const std::uint64_t inside = at - window->index * kWindow;
            if (inside >= window->length) break;
            const auto count = std::min<std::uint64_t>(size - copied, window->length - inside);
            std::memcpy(out + copied, window->bytes.get() + inside, count);
            copied += count;
            if (window->length < kWindow && inside + count == window->length) break;
            // Have the next piece ready before it is needed.
            if (inside + count > kWindow / 2 && !m_wanted && !find((window->index + 1) * kWindow)) {
                m_wanted = window->index + 1;
                m_changed.notify_all();
            }
        }
        return copied > 0 ? Result::Ok : Result::End;
    }

private:
    struct Window {
        std::unique_ptr<char[]> bytes;
        std::uint64_t index = 0;
        std::uint64_t length = 0;
        std::uint64_t used = 0;
        bool valid = false;
    };

    Window *find(std::uint64_t at)
    {
        const auto it = std::ranges::find_if(m_windows, [&](const Window &window) {
            return window.valid && window.index == at / kWindow;
        });
        return it == m_windows.end() ? nullptr : &*it;
    }

    void fail(int error)
    {
        std::scoped_lock lock(m_mutex);
        m_error = error ? error : EIO;
        m_since.reset();
        m_changed.notify_all();
    }

    void run()
    {
        const int fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return fail(errno);
        struct stat info{};
        if (::fstat(fd, &info) != 0) {
            fail(errno);
        } else if (!S_ISREG(info.st_mode)) {
            fail(S_ISDIR(info.st_mode) ? EISDIR : ESPIPE);
        } else {
            {
                std::scoped_lock lock(m_mutex);
                m_size = static_cast<std::uint64_t>(info.st_size);
                m_open = true;
                m_since.reset();
                m_changed.notify_all();
            }
            serve(fd);
        }
        ::close(fd);
    }

    void serve(int fd)
    {
        for (;;) {
            std::uint64_t index = 0;
            {
                std::unique_lock lock(m_mutex);
                m_changed.wait(lock, [&] { return m_closing || m_wanted; });
                if (m_closing) return;
                index = *m_wanted;
            }
            auto bytes = std::make_unique_for_overwrite<char[]>(kWindow);
            std::uint64_t length = 0;
            while (length < kWindow) {
                const auto count = ::pread(fd, bytes.get() + length, kWindow - length,
                                           static_cast<off_t>(index * kWindow + length));
                if (count < 0 && errno == EINTR) continue;
                if (count < 0) return fail(errno);
                if (count == 0) break;
                length += static_cast<std::uint64_t>(count);
            }

            std::scoped_lock lock(m_mutex);
            auto &oldest = *std::ranges::min_element(m_windows, {}, [](const Window &window) {
                return window.valid ? window.used : 0;
            });
            oldest = {std::move(bytes), index, length, ++m_uses, true};
            if (m_wanted == index) m_wanted.reset();
            m_changed.notify_all();
        }
    }

    const std::string m_path;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    // Everything below is guarded by m_mutex.
    std::array<Window, kWindows> m_windows;
    std::optional<std::uint64_t> m_wanted;
    std::uint64_t m_uses = 0;
    std::uint64_t m_size = 0;
    // Set while the open, or a reader, waits for storage.
    std::optional<std::chrono::steady_clock::time_point> m_since = std::chrono::steady_clock::now();
    int m_error = 0;
    bool m_open = false;
    bool m_closing = false;
    bool m_interrupted = false;
};

// Read from any thread, so every access holds the mutex.
struct Fields {
    std::mutex mutex;
    std::string uri;
    std::string path;
    std::shared_ptr<Reader> reader;
};

struct MztFileSrc {
    GstBaseSrc parent;
    Fields *fields;
};

struct MztFileSrcClass {
    GstBaseSrcClass parent;
};

GstStaticPadTemplate sourcePad = GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS_ANY);

void uriHandlerInit(gpointer iface, gpointer);

G_DEFINE_TYPE_WITH_CODE(MztFileSrc, mzt_file_src, GST_TYPE_BASE_SRC,
                        G_IMPLEMENT_INTERFACE(GST_TYPE_URI_HANDLER, uriHandlerInit))

Fields &fieldsOf(gpointer object) { return *reinterpret_cast<MztFileSrc *>(object)->fields; }

std::shared_ptr<Reader> readerOf(gpointer object)
{
    auto &fields = fieldsOf(object);
    std::scoped_lock lock(fields.mutex);
    return fields.reader;
}

// Closes the reader in use and puts another in its place.
void replaceReader(gpointer object, std::shared_ptr<Reader> reader)
{
    auto &fields = fieldsOf(object);
    {
        std::scoped_lock lock(fields.mutex);
        std::swap(fields.reader, reader);
    }
    if (reader) reader->close();
}

GstFlowReturn failed(GstBaseSrc *base, int error)
{
    const std::string reason = std::generic_category().message(error);
    if (error == ENOENT)
        GST_ELEMENT_ERROR(base, RESOURCE, NOT_FOUND, ("The file does not exist."), ("%s", reason.c_str()));
    else
        GST_ELEMENT_ERROR(base, RESOURCE, READ, ("Could not read the file: %s.", reason.c_str()), (nullptr));
    return GST_FLOW_ERROR;
}

gboolean start(GstBaseSrc *base)
{
    std::string path;
    {
        auto &fields = fieldsOf(base);
        std::scoped_lock lock(fields.mutex);
        path = fields.path;
    }
    if (path.empty()) {
        GST_ELEMENT_ERROR(base, RESOURCE, NOT_FOUND, ("No file name."), (nullptr));
        return FALSE;
    }
    auto reader = std::make_shared<Reader>(std::move(path));
    reader->start();
    replaceReader(base, std::move(reader));
    return TRUE;
}

gboolean stop(GstBaseSrc *base)
{
    replaceReader(base, nullptr);
    return TRUE;
}

gboolean unlock(GstBaseSrc *base)
{
    if (const auto reader = readerOf(base)) reader->interrupt(true);
    return TRUE;
}

gboolean unlockStop(GstBaseSrc *base)
{
    if (const auto reader = readerOf(base)) reader->interrupt(false);
    return TRUE;
}

// The base class asks while the source starts, which must not wait, and again
// with every read. Until the file is open the end is found by reading.
gboolean getSize(GstBaseSrc *base, guint64 *size)
{
    const auto reader = readerOf(base);
    const auto known = reader ? reader->knownSize() : std::nullopt;
    if (!known) return FALSE;
    *size = *known;
    return TRUE;
}

gboolean isSeekable(GstBaseSrc *) { return TRUE; }

gboolean query(GstBaseSrc *base, GstQuery *query)
{
    if (GST_QUERY_TYPE(query) == GST_QUERY_SCHEDULING) {
        // The answer of the base class starts and stops the source to find out.
        gst_query_set_scheduling(query, GST_SCHEDULING_FLAG_SEEKABLE, 1, -1, 0);
        gst_query_add_scheduling_mode(query, GST_PAD_MODE_PULL);
        gst_query_add_scheduling_mode(query, GST_PAD_MODE_PUSH);
        return TRUE;
    }
    if (GST_QUERY_TYPE(query) == GST_QUERY_DURATION) {
        GstFormat format = GST_FORMAT_UNDEFINED;
        gst_query_parse_duration(query, &format, nullptr);
        // Finding the type of a file starts with its size, on a streaming thread.
        // The base class would claim to know the length and give none, and a
        // decoder that knows the length would then stay silent.
        const auto reader = readerOf(base);
        const auto size = format == GST_FORMAT_BYTES && reader ? reader->waitForSize() : std::nullopt;
        if (size) gst_query_set_duration(query, GST_FORMAT_BYTES, static_cast<gint64>(*size));
        return size.has_value();
    }
    return GST_BASE_SRC_CLASS(mzt_file_src_parent_class)->query(base, query);
}

GstFlowReturn create(GstBaseSrc *base, guint64 offset, guint size, GstBuffer **out)
{
    const auto reader = readerOf(base);
    if (!reader) return GST_FLOW_FLUSHING;
    GstBuffer *buffer = *out;
    if (!buffer) buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
    if (!buffer) return GST_FLOW_ERROR;
    std::size_t copied = 0;
    auto result = Reader::Result::Failed;
    GstMapInfo map;
    if (gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        result = reader->read(offset, reinterpret_cast<char *>(map.data), std::min<std::size_t>(size, map.size), copied);
        gst_buffer_unmap(buffer, &map);
    }
    if (result == Reader::Result::Ok) {
        gst_buffer_set_size(buffer, static_cast<gssize>(copied));
        GST_BUFFER_OFFSET(buffer) = offset;
        GST_BUFFER_OFFSET_END(buffer) = offset + copied;
        *out = buffer;
        return GST_FLOW_OK;
    }
    if (buffer != *out) gst_buffer_unref(buffer);
    if (result == Reader::Result::Interrupted) return GST_FLOW_FLUSHING;
    if (result == Reader::Result::End) return GST_FLOW_EOS;
    return failed(base, reader->error());
}

void finalize(GObject *object)
{
    replaceReader(object, nullptr);
    delete &fieldsOf(object);
    G_OBJECT_CLASS(mzt_file_src_parent_class)->finalize(object);
}

void mzt_file_src_class_init(MztFileSrcClass *type)
{
    G_OBJECT_CLASS(type)->finalize = finalize;
    auto *elementClass = GST_ELEMENT_CLASS(type);
    gst_element_class_add_static_pad_template(elementClass, &sourcePad);
    gst_element_class_set_static_metadata(elementClass, "Patient file source", "Source/File",
        "Reads a local file without making the pipeline wait for storage", "muzaiten");
    auto *base = GST_BASE_SRC_CLASS(type);
    base->start = start;
    base->stop = stop;
    base->unlock = unlock;
    base->unlock_stop = unlockStop;
    base->get_size = getSize;
    base->is_seekable = isSeekable;
    base->query = query;
    base->create = create;
}

void mzt_file_src_init(MztFileSrc *self)
{
    self->fields = new Fields;
    gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_BYTES);
}

GstURIType uriType(GType) { return GST_URI_SRC; }

const gchar *const *uriProtocols(GType)
{
    static const gchar *protocols[] = {"file", nullptr};
    return protocols;
}

gchar *getUri(GstURIHandler *handler)
{
    auto &fields = fieldsOf(handler);
    std::scoped_lock lock(fields.mutex);
    return fields.uri.empty() ? nullptr : g_strdup(fields.uri.c_str());
}

gboolean setUri(GstURIHandler *handler, const gchar *uri, GError **error)
{
    gchar *path = g_filename_from_uri(uri, nullptr, nullptr);
    if (!path) {
        g_set_error(error, GST_URI_ERROR, GST_URI_ERROR_BAD_URI, "Not the address of a local file");
        return FALSE;
    }
    auto &fields = fieldsOf(handler);
    std::scoped_lock lock(fields.mutex);
    fields.uri = uri;
    fields.path = path;
    g_free(path);
    return TRUE;
}

void uriHandlerInit(gpointer iface, gpointer)
{
    auto *handler = static_cast<GstURIHandlerInterface *>(iface);
    handler->get_type = uriType;
    handler->get_protocols = uriProtocols;
    handler->get_uri = getUri;
    handler->set_uri = setUri;
}

} // namespace

bool muzaiten::StorageSource::isSource(const GstObject *object)
{
    return object && G_TYPE_CHECK_INSTANCE_TYPE(const_cast<GstObject *>(object), mzt_file_src_get_type());
}

std::chrono::milliseconds muzaiten::StorageSource::waited(GstElement *source)
{
    if (!isSource(GST_OBJECT_CAST(source))) return {};
    const auto reader = readerOf(source);
    return reader ? reader->waited() : std::chrono::milliseconds{};
}

void muzaiten::StorageSource::registerElement()
{
    static std::once_flag once;
    std::call_once(once, [] {
        // filesrc has the primary rank and stays in place for explicit use.
        gst_element_register(nullptr, "mztfilesrc", GST_RANK_PRIMARY + 100, mzt_file_src_get_type());
    });
}
