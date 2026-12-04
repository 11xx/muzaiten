# Run with a symbol-bearing host. Filter stdout and stderr to lines beginning with PLAY.
set pagination off
set confirm off
set verbose off
set auto-solib-add off
set breakpoint pending on
set print thread-events off
set debuginfod enabled off
set follow-fork-mode parent
set detach-on-fork on
handle SIGPIPE nostop noprint pass
python
import gdb
import time

start = time.monotonic()

class Stage(gdb.Breakpoint):
    def __init__(self, location, label):
        super().__init__(location, internal=True)
        self.label = label

    def stop(self):
        gdb.write(f"PLAY {time.monotonic() - start:.3f} {self.label}\n")
        return False

class Playing(Stage):
    def stop(self):
        try:
            if int(gdb.parse_and_eval("_t1")) == 1:
                return super().stop()
        except gdb.error:
            gdb.write("PLAY state-symbol-unavailable\n")
        return False

# An optimized function can have several source locations for one invocation.
Stage("*'PlayerCore::playAt(int, bool, bool, bool, bool, ResolvePurpose)'", "play-row")
Stage("ExtensionMediaResolver::resolve", "resolve")
Stage("PlayerCore::admitResolvedTrack", "handle-accepted")
Stage("GStreamerPlaybackBackend::play", "backend-open")
Stage("GStreamerPlaybackBackend::stop", "teardown")
Playing("*'PlaybackBackend::stateChanged(PlaybackBackend::State)'", "backend-playing")
Stage("PlaybackSessionTracker::recordResolveFailed", "resolve-failed")
Stage("PlayerCore::trackStartBlocked", "blocked")
Stage("PlayerCore::trackStartSkipped", "skipped")
Stage("PlaybackBackend::errorOccurred", "backend-error")
Stage("PlaybackBackend::serviceDeliveryStalled", "stream-timeout")
gdb.write("PLAY capture-ready\n")
end
run
