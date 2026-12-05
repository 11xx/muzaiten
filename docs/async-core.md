# Asynchronous core

The desktop is a client of a headless runtime. The `muzaiten_runtime` target
uses Qt Core, SQL, Network, DBus and Concurrent, with no Qt Gui, Widgets or
Multimedia dependency. Artwork decoding and desktop integration belong to
the front end. The optional Qt playback backend belongs to the test target.

## Ownership and commands

`RuntimeHost` constructs `AppCore`, `PlayerCore`, the playback backend and
their timers on one runtime thread. Their synchronous gapless decisions share
that thread. MPRIS, IPC, radio and extension orchestration belong to the same
runtime, independently of the window's lifetime.

`CoreClient` lives with the front end. Its player and backend facades read
cached snapshots and post commands; they do not expose runtime objects or
database connections. Commands are queued in both threaded and inline modes.
Queue edits check the revision, row, and occurrence ID. Every repeat has a
distinct occurrence ID, even when two rows use the same media.

A pending Play resolution follows its occurrence across moves, appends,
and removal of other rows. Removing that occurrence, replacing the queue,
or superseding the start revokes the request. The callback checks both the
start generation and occurrence ID before playing. Gapless preparation has
its own generation and occurrence guard. Stream leases must extend more than
30 seconds past the handoff. A successor with a stale lease is resolved again
at the boundary. Playback session events carry an occurrence ID and a
runtime-local session generation.

During the last eight seconds of shared PCM playback, the runtime can arm
a usable prepared extension source. A reporting provider's start must commit
before arming. Its pending session has its own identity while the outgoing
session continues to collect position and listening time. The streaming
callback claims the published generation and gives playbin its private
appsrc URI. Each appsrc and its byte-seek probe retain their own reader.
A transport or queue mutation withdraws the generation or observes its
claim before changing playback. An unused committed start ends as replaced
with zero audible time. Without an armed successor, end of stream starts
the next occurrence through the ordinary admission path.

Library readers and writers own separate connections on their workers.
Results cross the boundary as values with a request identity and generation.
A superseded query cannot replace a newer view, and callbacks cannot outlive
their receiving object. Views retain their current rows while loading.

History flushes report persistence failures independently of input validation.
A rejected history event does not make a healthy flush fail or hide an earlier
storage failure; a successful write establishes recovery.

The settings mirror shares an in-memory cache and serial write queue for each
database and settings table. Accepted edits are visible immediately and are
coalesced for up to 250 ms. Acceptance does not mean persistence: write errors
and flush completion are reported separately. The running app is the sole
writer of its settings; external tools request mutations through its IPC.

## Lifetime

The desktop shell owns the tray, window and artwork cache. It releases the
window without waiting for the runtime and asks the runtime to save the session
state the window owned; a release the runtime originates applies only when no
newer show has superseded it. Releasing a window does not stop playback,
analysis, scans, imports or extension reporting. Shutdown is an asynchronous
request with a deadline. An unclean result is
reported when a worker cannot finish; the GUI does not join a live worker or
destroy its thread to conceal the failure.

Moving a blocking playback operation to the runtime thread protects the GUI
event loop. A GStreamer state transition that deadlocks can still stall the
runtime, including transport and IPC. Thread isolation is not a cure for that
backend defect.

## Extensions

[Extensions](extensions.md) run in separate processes. Their media have stable
`muzaiten-ext:` identities in queues and saved state. Resolved stream URLs
remain ephemeral. Playback facts carry session and event identities through
a durable reporting outbox; provider-specific accounting belongs to the
extension. [The protocol reference](extension-protocol.md) defines the boundary.
