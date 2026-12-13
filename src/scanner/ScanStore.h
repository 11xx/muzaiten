#pragma once

#include "core/ScanRoot.h"
#include "core/Track.h"
#include "core/TrackFingerprint.h"

#include <QHash>
#include <QObject>
#include <QStringList>

#include <expected>
#include <functional>
#include <memory>

class ScanDelivery;
class ScanPipeline;

// Reads and commits for a single selected scan store. The root and the paths
// within it locate files. They do not assign identities to music or occurrences.
class ScanStore : public QObject {
    Q_OBJECT
public:
    enum class Kind { Directory, MetadataFill };
    struct Run {
        quint64 id;
        Kind kind;
        QString rootPath;
        int rootId;
        QString priorityDirectory;
    };

    using QObject::QObject;

    virtual QVector<ScanRoot> enabledRoots() const = 0;
    virtual QStringList pendingPaths(const QString &directory, int limit) const = 0;
    virtual int pendingCount() const = 0;
    virtual void clearPendingFill(std::function<void(bool ok, QString error)> done) { if (done) done(true, {}); }
    // Called on the producer thread. Open any thread-local reader there.
    virtual std::expected<QHash<QString, TrackFingerprint>, QString> fingerprints(const QString &root) const = 0;

    virtual bool ownsFilePlacements() const { return false; }
    virtual qint64 committedCaptures(quint64) const { return 0; }
    virtual qint64 deferredCaptures(quint64) const { return 0; }
    virtual void cancelRun(quint64) {}
    virtual void beginSession() = 0;
    virtual void endSession() = 0;
    Run attach(ScanPipeline *pipeline, Kind kind, const QString &rootPath, int rootId,
               const std::shared_ptr<ScanDelivery> &delivery, const QString &priorityDirectory = {});
    virtual void configurePipeline(ScanPipeline *, const Run &, const std::shared_ptr<ScanDelivery> &) {}

    // Submissions run on the producer thread and enqueue work on the selected
    // store. A refusal emits failed and closes the gate before releasing its slot.
    virtual void submitPlaceholders(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) = 0;
    virtual void submitTracks(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) = 0;
    virtual void submitMissing(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) = 0;
    virtual void submitPresent(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) = 0;

    // After a complete directory scan, reconcile dependent views from committed
    // evidence before the root stamp and finished receipt.
    virtual void reconcileAvailability(const Run &, const std::shared_ptr<ScanDelivery> &) {}
    virtual void stampRoot(const Run &run, QString error, ScanRootAvailability availability) = 0;
    // On the owner thread, after preceding writes and their receipts settle.
    virtual void settleBindings(quint64, bool, std::function<void()> done) { done(); }
    virtual void whenCommitted(std::function<void()> done) = 0;
    virtual void shutdown() = 0;
    virtual bool isStopped() const = 0;

signals:
    void stopped();
    void placeholdersCommitted(quint64 run, qsizetype rows);
    void tracksCommitted(quint64 run, QVector<Track> tracks);
    void missingCommitted(QStringList paths);
    void presentCommitted(QStringList paths);
    void playlistsChanged();
    void failed(quint64 run, QString error);
    void bindingNotice(QString message);

private:
    quint64 m_lastRun = 0;
};
