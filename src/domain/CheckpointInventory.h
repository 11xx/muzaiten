#pragma once

#include "domain/Checkpoint.h"
#include "domain/CoreSql.h"
#include "musicdata/TransformRecords.h"

class QJsonObject;

namespace muzaiten::domain::detail {

QJsonObject checkpointEventBody(const QJsonObject &source);

inline constexpr auto checkpointListenerMember = "org.muzaiten.recovery-listener.v1";

class CheckpointInventory final : public musicdata::RecordVisitor {
public:
    enum Side : RowId { Held, Previous };
    explicit CheckpointInventory(std::uint64_t budget);

    void capture(const PairedRead &read, CheckpointManifest &manifest, CheckpointMode mode, const CheckpointLimits &limits,
        CheckpointMetrics &metrics, const std::function<bool()> &cancelled);

    void replay(const std::function<void(musicdata::RecordVisitor &)> &read);
    void resetPrevious();
    void begin(musicdata::Carrier) override;
    void record(musicdata::Carrier, musicdata::RecordKind kind, const musicdata::Value &body,
        musicdata::ByteView raw) override;
    void finish(const musicdata::Digest &) override {}

    musicdata::Digest writeDocument(std::ostream &output, Side side, const CheckpointManifest &manifest,
        const musicdata::BundleRecoveryPoint *base, CheckpointMetrics &metrics, const std::function<bool()> &cancelled);
    std::uint64_t bytes() const;
    bool requiresOccurrenceAncestor() const;
    void pruneExtensions(const std::function<bool()> &cancelled);
    void placeListenWitnesses(const std::function<bool()> &cancelled);
    bool compareAdvance(const std::function<bool()> &cancelled);

private:
    void shared(Side side, musicdata::RecordKind kind, const musicdata::Value &body, musicdata::ByteView raw);
    void section(Side side, std::string_view playlist, musicdata::RecordKind kind, RowId seq,
        std::string_view order, musicdata::ByteView raw);
    void holding(musicdata::RecordKind kind, std::string_view id, musicdata::ByteView body);
    void archivePlace(std::string_view playlist, musicdata::RecordKind kind, RowId seq, musicdata::ByteView raw);
    void archivePortable(std::string_view name, std::string_view owner, musicdata::Value payload);
    void collectPortable(const Database &core, std::string_view origin, const std::function<void()> &check);
    void collectSections(const Database &core, const std::function<void()> &check);
    void collectRuntime(const Database &history, const std::function<void()> &check);
    void collectTrust(const Database &core, const std::function<void()> &check);

    Database db;
    std::string previousSection;
    RowId previousSeq = 0;
};

musicdata::Value checkpointFrontier(const CheckpointManifest &manifest);

}
