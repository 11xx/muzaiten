#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playback/AudioDeviceControl.h"

#include <string>
#include <string_view>

// Resolves the direct card right before it is used. Card numbers change only
// when a sound card appears or disappears. A found card is reused until then;
// an absent one is looked for again at every use, since PipeWire may register
// it after the device node appears.
class DirectDeviceResolver final {
public:
    explicit DirectDeviceResolver(muzaiten::native::EventLoop *loop = nullptr);
    ~DirectDeviceResolver();

    DirectDeviceResolver(const DirectDeviceResolver &) = delete;
    DirectDeviceResolver &operator=(const DirectDeviceResolver &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    AudioDeviceControl::DirectTarget resolve(std::string_view stableId, std::string_view savedDevice);
    // Forget the reused answer.
    void invalidate();

    // A sound card appeared or went away, after PipeWire had a moment to
    // register the change.
    muzaiten::native::Signal<> cardsChanged;

private:
    void handleInotifyReadable();
    void handleDeviceNodesChanged();

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    int m_inotifyFd = -1;
    int m_watchDescriptor = -1;
    bool m_fdWatched = false;
    muzaiten::native::NativeTimer m_settle;
    bool m_watching = false;
    std::string m_cachedId;
    AudioDeviceControl::DirectTarget m_cached;
};
