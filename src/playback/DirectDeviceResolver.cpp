#include "playback/DirectDeviceResolver.h"

#include "native/EventLoop.h"

#include <cerrno>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <unistd.h>

DirectDeviceResolver::DirectDeviceResolver(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_settle(*m_loop)
{
    m_inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (m_inotifyFd >= 0) {
        m_watchDescriptor = ::inotify_add_watch(
            m_inotifyFd,
            "/dev/snd",
            IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
        if (m_watchDescriptor >= 0) {
            m_watching = true;
            m_fdWatched = m_loop->addFd(m_inotifyFd, EPOLLIN, [this, alive = m_alive.token()](uint32_t) {
                if (alive) {
                    handleInotifyReadable();
                }
            });
        } else {
            ::close(m_inotifyFd);
            m_inotifyFd = -1;
        }
    }
    m_settle.setSingleShot(true);
    m_settle.setInterval(1500);
    m_settle.onTimeout([this, alive = m_alive.token()]() {
        if (!alive) return;
        invalidate();
        cardsChanged();
    });
}

DirectDeviceResolver::~DirectDeviceResolver()
{
    m_alive.invalidate();
    m_settle.stop();
    if (m_fdWatched && m_inotifyFd >= 0 && m_loop != nullptr) {
        m_loop->removeFd(m_inotifyFd);
        m_fdWatched = false;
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

AudioDeviceControl::DirectTarget DirectDeviceResolver::resolve(std::string_view stableId,
                                                               std::string_view savedDevice)
{
    using Status = AudioDeviceControl::DirectTarget::Status;
    if (m_watching && !stableId.empty() && stableId == m_cachedId)
        return m_cached;
    const AudioDeviceControl::DirectTarget target = AudioDeviceControl::resolveDirect(stableId, savedDevice);
    // Only a found card is reused; an absent one is looked for again at the
    // next use, since PipeWire may register it after the device node appears.
    if (target.status == Status::Resolved) {
        m_cachedId = std::string(stableId);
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
