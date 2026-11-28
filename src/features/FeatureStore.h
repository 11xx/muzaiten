#pragma once

#include "core/ScanFile.h"

#include <QHash>
#include <QList>
#include <QPair>
#include <QSqlDatabase>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <memory>
#include <optional>

namespace muzaiten::projections {
class FeaturesProjection;
}

class FeatureStore final {
public:
    static constexpr int maximumSchemaVersion = 5;
    struct Scalars {
        double tempoBpm = -1.0;
        double loudness = 0.0;
        double energy = -1.0;
        double brightness = -1.0;
        bool valid = false;
    };

    struct Status {
        qint64 files = 0;
        qint64 ok = 0;
        qint64 failed = 0;
        qint64 groups = 0;
        qint64 featured = 0;
        // Split of `featured` by row `version` against the DSP version this
        // binary expects; stale rows exist mid-migration (cancel/resume) or
        // when an old store meets a newer binary, and are never served as
        // current scalars.
        qint64 featuredFresh = 0;
        qint64 featuredStale = 0;
        QString dspVersion;
        QString expectedDspVersion;
        qint64 embeddedGroups = 0;
        QString embeddingModel;
        QString embeddingVersion;
        qint64 neighborRows = 0;
    };

    struct SemanticGeneration {
        qint64 id = -1;
        QString capability;
        QString model;
        QString checkpointSha256;
        QString featureRevision;
        int vectorDimension = 0;

        bool valid() const { return id >= 0 && vectorDimension > 0; }
    };

    struct SelectedFile {
        QString path;
        ScanReadWitness captured;
    };

    struct SemanticRankMatch {
        qint64 groupId = -1;
        double score = 0.0;
    };

    explicit FeatureStore(const QString &path);
    static std::unique_ptr<FeatureStore> openInspected(const QString &path, QString *error);
    static std::unique_ptr<FeatureStore> closed();
    // Owns a read snapshot of the analysis store and the qualified paths in
    // one selected catalogue cut. Open a new view for the next request.
    std::unique_ptr<FeatureStore> forSelectedFiles(const QList<SelectedFile> &files) const;
    // Returns the live qualified paths for every duplicate content group
    // witnessed by this selected view.
    QHash<qint64, QStringList> selectedGroupPeers() const;
    // Resolves the qualified content-group peers for a single selected file
    // without scanning the entire library.
    QStringList selectedGroupPathsForFile(const SelectedFile &file,
        const std::function<std::optional<ScanReadWitness>(const QString &)> &witnessForPath,
        const std::function<QStringList(qint64 groupId, const QStringList &contentKeys)> &extraPeersForGroup = {}) const;
    ~FeatureStore();

    FeatureStore(const FeatureStore &) = delete;
    FeatureStore &operator=(const FeatureStore &) = delete;

    bool isOpen() const;
    QString databasePath() const;
    std::shared_ptr<const muzaiten::projections::FeaturesProjection> mappedProjection() const;
    void releaseCacheMemory();
    int schemaVersion() const;
    qint64 contentGroupForPath(const QString &path) const;
    QHash<QString, qint64> contentGroupsForPaths(const QStringList &paths) const;
    // Returns path -> content_group_id for SongIdentity clustering. In selected
    // mode, verifies live disk witnesses on multi-member duplicate groups while
    // avoiding upfront lstat() across singleton groups (which are verified
    // lazily when consumed for scoring or playback).
    QHash<QString, qint64> contentGroupsForSongIdentity() const;
    QVector<qint64> contentGroupIds(int minSize = 1) const;
    QStringList pathsInGroup(qint64 groupId) const;
    Scalars scalarsForGroup(qint64 groupId) const;
    QHash<qint64, Scalars> scalarsForGroups(const QList<qint64> &groupIds) const;
    bool hasUsableEmbedding() const;
    QVector<float> embeddingForGroup(qint64 groupId) const;
    QHash<qint64, QVector<float>> embeddingsForGroups(const QList<qint64> &groupIds) const;
    QVector<SemanticRankMatch> rankSemantic(const QVector<float> &queryVector,
                                            int limit,
                                            qsizetype *embeddingCountOut = nullptr) const;
    QList<QPair<qint64, double>> neighborsOfGroup(qint64 groupId, int limit) const;
    SemanticGeneration activeSemanticGeneration() const;
    Status status() const;
    // FeatureStoreIndexes entries the store lacks, read from its schema; empty
    // when the store is closed.
    QStringList missingIndexes() const;

private:
    FeatureStore() = default;
    void close();
    void attachMappedProjection(bool qualifiedMode);
    QHash<qint64, QVector<float>> readEmbeddings(const QList<qint64> &groupIds, bool firstOnly) const;
    bool selectedPathCurrent(const QString &path) const;

    QString m_connectionName;
    QSqlDatabase m_db;
    int m_schemaVersion = -1;
    bool m_connectionAdded = false;
    bool m_hasTransaction = false;
    std::shared_ptr<const muzaiten::projections::FeaturesProjection> m_projection;
    struct SelectedPaths {
        QHash<QString, qint64> byPath;
        QHash<QString, ScanReadWitness> witnessed;
        QHash<qint64, QStringList> byGroup;
        mutable QHash<QString, bool> liveVerified;
    };
    std::optional<SelectedPaths> m_selected;
};
