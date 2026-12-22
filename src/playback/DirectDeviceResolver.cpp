#include "playback/DirectDeviceResolver.h"

#include <cerrno>
#include <sys/inotify.h>
#include <unistd.h>

DirectDeviceResolver::DirectDeviceResolver(QObject *parent)
    : QObject(parent)
{
    m_inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (m_inotifyFd >= 0) {
        m_watchDescriptor = ::inotify_add_watch(
            m_inotifyFd,
            "/dev/snd",
            IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
        if (m_watchDescriptor >= 0) {
            m_watching = true;
            m_notifier = new QSocketNotifier(m_inotifyFd, QSocketNotifier::Read, this);
            connect(m_notifier, &QSocketNotifier::activated, this, &DirectDeviceResolver::handleInotifyReadable);
        } else {
            ::close(m_inotifyFd);
            m_inotifyFd = -1;
        }
    }
    m_settle.setSingleShot(true);
    m_settle.setInterval(1500);
    connect(&m_settle, &QTimer::timeout, this, [this]() {
        invalidate();
        emit cardsChanged();
    });
}

DirectDeviceResolver::~DirectDeviceResolver()
{
    if (m_notifier != nullptr) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier = nullptr;
    }
    if (m_inotifyFd >= 0) {
        ::close(m_inotifyFd);
        m_inotifyFd = -1;
    }
}

void DirectDeviceResolver::handleInotifyReadable()
{
    if (m_inotifyFd < 0) {
        return;
    }
    alignas(struct inotify_event) char buf[4096];
    bool anyEvent = false;
    for (;;) {
        const ssize_t n = ::read(m_inotifyFd, buf, sizeof(buf));
        if (n > 0) {
            anyEvent = true;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    if (anyEvent) {
        handleDeviceNodesChanged();
    }
}

AudioDeviceControl::DirectTarget DirectDeviceResolver::resolve(const QString &stableId,
                                                               const QString &savedDevice)
{
    using Status = AudioDeviceControl::DirectTarget::Status;
    if (m_watching && !stableId.isEmpty() && stableId == m_cachedId)
        return m_cached;
    const AudioDeviceControl::DirectTarget target = AudioDeviceControl::resolveDirect(stableId, savedDevice);
    // Only a found card is reused; an absent one is looked for again at the
    // next use, since PipeWire may register it after the device node appears.
    if (target.status == Status::Resolved) {
        m_cachedId = stableId;
        m_cached = target;
    } else {
        invalidate();
    }
    return target;
}

void DirectDeviceResolver::handleDeviceNodesChanged()
{
    invalidate();
    m_settle.start();
}

void DirectDeviceResolver::invalidate()
{
    AudioDeviceControl::invalidateSnapshot();
    m_cachedId.clear();
    m_cached = {};
}
