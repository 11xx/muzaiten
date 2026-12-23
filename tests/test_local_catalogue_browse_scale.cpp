#include "app/AppPaths.h"
#include "core/MetadataBlob.h"
#include "domain/CoreStore.h"
#include "domain/DomainStoreFixture.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "runtime/LocalCatalogue.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

std::string makeId(std::string_view prefix, std::uint64_t seed)
{
    TypeId::Entropy entropy{};
    const std::uint64_t mix = (seed * 11400714819323198485ULL) ^ 0x9e3779b97f4a7c15ULL;
    entropy[0] = static_cast<std::uint8_t>((seed >> 8) & 0xFFu);
    entropy[1] = static_cast<std::uint8_t>(seed & 0xFFu);
    for (int i = 0; i < 8; ++i) entropy[2 + i] = static_cast<std::uint8_t>((mix >> (i * 8)) & 0xFFu);
    return TypeId::mint(prefix, 1700000000000LL + static_cast<std::int64_t>(seed >> 12), entropy).format();
}

QString syntheticText(std::uint64_t seed, int len)
{
    QString out(len, Qt::Uninitialized);
    std::uint64_t s = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    for (int i = 0; i < len; ++i) {
        s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
        const std::uint64_t v = s * 2685821657736338717ULL;
        out[i] = QChar(u' ' + static_cast<char16_t>((v >> 32) % 95));
    }
    return out;
}

void cborHead(Bytes &out, std::uint8_t major, std::uint64_t arg)
{
    const auto hi = static_cast<std::uint8_t>(major << 5);
    if (arg < 24) { out.push_back(static_cast<std::uint8_t>(hi | arg)); return; }
    if (arg < 256) { out.push_back(static_cast<std::uint8_t>(hi | 24)); out.push_back(static_cast<std::uint8_t>(arg)); return; }
    if (arg < 65536) {
        out.push_back(static_cast<std::uint8_t>(hi | 25));
        out.push_back(static_cast<std::uint8_t>(arg >> 8));
        out.push_back(static_cast<std::uint8_t>(arg & 0xFFu));
        return;
    }
    out.push_back(static_cast<std::uint8_t>(hi | 26));
    for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>((arg >> s) & 0xFFu));
}

void cborText(Bytes &out, std::string_view text)
{
    cborHead(out, 3, text.size());
    out.insert(out.end(), reinterpret_cast<const std::uint8_t *>(text.data()),
               reinterpret_cast<const std::uint8_t *>(text.data() + text.size()));
}

Bytes encodeSourceGroup(std::string_view recId, std::string_view fileId, std::string_view fullPath,
    std::string_view lkRec, std::string_view trackId, std::string_view lkTrack, std::string_view lkPlay,
    std::string_view releaseId)
{
    Bytes out;
    out.reserve(512);
    cborHead(out, 4, 2);
    cborHead(out, 4, 1); cborText(out, recId);
    cborHead(out, 4, 1); cborHead(out, 4, 3); cborText(out, fileId);
    cborHead(out, 4, 3); cborText(out, fullPath); out.push_back(0xF5u); cborHead(out, 0, 1);
    cborHead(out, 4, trackId.empty() ? 1 : 2);
    cborHead(out, 4, 4); cborText(out, recId); cborHead(out, 4, 1); cborText(out, lkRec); cborHead(out, 4, 0); out.push_back(0xF6u);
    if (!trackId.empty()) {
        cborHead(out, 4, 4); cborText(out, trackId);
        cborHead(out, 4, 1); cborText(out, lkTrack);
        cborHead(out, 4, 1); cborText(out, lkPlay);
        cborText(out, releaseId);
    }
    return out;
}

Bytes makeEvidenceBlob(std::string_view evId, std::string_view subjectId, std::string_view originId,
    std::string_view fileId, Value fields, std::optional<Value> ext = std::nullopt,
    std::string_view kind = "private-metadata/1", std::uint64_t at = 1700000000000ULL)
{
    auto val = object();
    if (kind == "catalogue-metadata/1") {
        setMember(val, "service", stringValue("fixture"));
        setMember(val, "item", stringValue("album"));
        setMember(val, "key", stringValue(subjectId));
    } else {
        auto src = object(); setMember(src, "file", stringValue(fileId));
        setMember(val, "source", std::move(src));
        if (ext) { auto exts = object(); setMember(exts, "org.muzaiten.file-tags", std::move(*ext)); setMember(val, "extensions", std::move(exts)); }
    }
    setMember(val, "fields", std::move(fields));
    auto body = object();
    setMember(body, "id", stringValue(evId));
    setMember(body, "class", stringValue(kind == "catalogue-metadata/1" ? "public" : "private"));
    setMember(body, "subject", stringValue(subjectId));
    setMember(body, "kind", stringValue(kind));
    setMember(body, "value", std::move(val));
    auto attr = object();
    if (kind != "catalogue-metadata/1") setMember(attr, "scope", stringValue("private"));
    setMember(body, "attribution", std::move(attr));
    setMember(body, "method", stringValue("observed"));
    setMember(body, "at", Value{at});
    setMember(body, "origin", stringValue(originId));
    return encodeRecord(body);
}

struct SeedConfig {
    int capturedFiles = 420, placeholderFiles = 8, albumArtists = 30, albums = 42;
    int concreteEditionAlbums = 4, bareReleaseFiles = 10, artistAliases = 6;
    int extraRecordsPerFile = 0, residualTagBytes = 256, noAlbumArtistPercent = 30;
};

struct SeedSummary {
    QString coreFile;
    GenerationId generation = GenerationId::mint();
    std::string overriddenEditionRelease, overriddenScannerRelease, aliasedEditionRelease;
    std::string aliasedCanonicalArtist, concreteEditionRelease, fallbackPerformerFile, fallbackPerformerArtist;
    qint64 totalRecordRows = 0, totalArchiveRawBytes = 0;
};

void bindArg(detail::Query &q, int idx, detail::RowId v) { q.bindInteger(idx, v); }
void bindArg(detail::Query &q, int idx, std::string_view v) { q.bindText(idx, v); }
void bindArg(detail::Query &q, int idx, const Bytes &v) { q.bindBytes(idx, v); }
void bindArg(detail::Query &q, int idx, ByteView v) { q.bindBytes(idx, v); }
template<class... Args>
void execStmt(detail::Query &q, const Args &...args)
{
    int idx = 0;
    (bindArg(q, ++idx, args), ...);
    (void)q.next();
    q.reset();
}

bool seedHighMetadataCore(const QString &stateRoot, const SeedConfig &cfg, SeedSummary &out, QString *errOut)
{
    try {
        QDir().mkpath(stateRoot);
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot));
        const auto profile = AppPaths::resolveProfile();
        out.generation = GenerationId::mint();
        const auto corePath = CorePath::checked(profile, out.generation);
        if (!corePath) { if (errOut) *errOut = QString::fromStdString(corePath.error().detail); return false; }
        std::string originId;
        {
            auto store = DomainStoreFixture::open(*corePath, CoreOpen::Initialize);
            if (!store) { if (errOut) *errOut = QString::fromStdString(store.error().detail); return false; }
            const auto inst = store->installation();
            if (!inst) { if (errOut) *errOut = QString::fromStdString(inst.error().detail); return false; }
            originId = inst->writerOrigin;
        }
        out.coreFile = QString::fromStdString(corePath->filePath());
        detail::Database db(std::filesystem::path(QFile::encodeName(out.coreFile).toStdString()), true);
        db.exec("PRAGMA foreign_keys=ON; PRAGMA synchronous=OFF; PRAGMA cache_size=-65536; PRAGMA temp_store=MEMORY;");
        detail::Transaction tx(db);
        db.exec("INSERT INTO ops_file_root(root,absolute_path,epoch) VALUES(1,'/synthetic-music',1)");

        detail::RowId originRid = 0;
        {
            detail::Query originQ(db, "SELECT rid FROM identity WHERE public_id=?1", std::string_view(originId));
            if (!originQ.next()) return false;
            originRid = originQ.integer(0);
        }

        detail::Query qId(db, "INSERT INTO identity(rid,public_id,required_kind) VALUES(?1,?2,?3)");
        detail::Query qRec(db, "INSERT INTO record(rid,kind,body) VALUES(?1,?2,?3)");
        detail::Query qEnt(db, "INSERT INTO entity(rid,kind) VALUES(?1,?2)");
        detail::Query qTrkOwn(db, "INSERT INTO track_owner(track_rid,release_rid) VALUES(?1,?2)");
        detail::Query qTrk(db, "INSERT INTO track(track_rid,release_rid,body) VALUES(?1,?2,?3)");
        detail::Query qEv(db, "INSERT INTO evidence(rid,subject_rid,kind,origin_rid) VALUES(?1,?2,?3,?4)");
        detail::Query qLkKey(db, "INSERT INTO link_key(k,from_rid,relation,to_term,to_rid,state,negative,verifies) VALUES(?1,?2,?3,?4,?5,3,0,0)");
        detail::Query qLk(db, "INSERT INTO link(rid,k,origin_rid,state,private_rid,private_derived) VALUES(?1,?2,?3,'accepted',NULL,0)");
        detail::Query qLkHead(db, "INSERT INTO link_head(k,rid) VALUES(?1,?2)");
        detail::Query qAlias(db, "INSERT INTO alias(relation,member_rid,pre_rid,canon_rid) VALUES('same-as',?1,?1,?2)");
        detail::Query qPlace(db, "INSERT INTO ops_file_placement(root,relative_path,file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,present,pending) VALUES(1,?1,?2,1,24000000,1700000000,0,1,?3)");
        detail::Query qCapSlot(db, "INSERT INTO ops_file_capture(file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,recording,track,assignments,evidence,archive,archive_size,comparable,subject_evidence,observed_at) VALUES(?1,1,24000000,1700000000,0,?2,?3,?4,?5,?6,?7,?8,?9,1700000000000)");
        detail::Query qCapBare(db, "INSERT INTO ops_file_capture(file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,recording,track,assignments,evidence,archive,archive_size,comparable,subject_evidence,observed_at) VALUES(?1,1,24000000,1700000000,0,?2,NULL,?3,?4,?5,?6,?7,?8,1700000000000)");
        detail::Query qSlot(db, "INSERT INTO ops_file_slot_assertion(file_rid,track_rid,revision_rid) VALUES(?1,?2,?3)");
        detail::Query qCont(db, "INSERT INTO ops_binding_content(file_rid,first_serial,version,root_device,root_inode,file_device,file_inode,ctime_seconds,ctime_nanoseconds) VALUES(?1,?2,1,'1','1','1',?3,1700000000,0)");
        detail::Query qGrp(db, "INSERT INTO ops_source_group(canonical,body) VALUES(?1,?2)");

        detail::RowId nextRid = 1000, nextKey = 1;
        std::uint64_t idSeq = 1;
        const auto addEntity = [&](std::string_view id, std::string_view kind, const Bytes &body) -> detail::RowId {
            const detail::RowId rid = nextRid++;
            execStmt(qId, rid, id, kind);
            execStmt(qRec, rid, kind, body);
            execStmt(qEnt, rid, kind);
            return rid;
        };
        const auto addEvidence = [&](std::string_view id, detail::RowId subjRid, std::string_view kind, const Bytes &body) {
            const detail::RowId rid = nextRid++;
            execStmt(qId, rid, id, std::string_view("evidence"));
            execStmt(qRec, rid, std::string_view("evidence"), body);
            execStmt(qEv, rid, subjRid, kind, originRid);
        };
        const auto addLink = [&](detail::RowId fromRid, std::string_view rel, std::string_view toId, detail::RowId toRid,
                                 std::string &linkIdOut) -> detail::RowId {
            linkIdOut = makeId("link", idSeq++);
            auto lb = object(); setMember(lb, "id", stringValue(linkIdOut)); setMember(lb, "relation", stringValue(rel)); setMember(lb, "state", stringValue("accepted"));
            const detail::RowId rid = nextRid++;
            execStmt(qId, rid, std::string_view(linkIdOut), std::string_view("link"));
            execStmt(qRec, rid, std::string_view("link"), encodeRecord(lb));
            const detail::RowId k = nextKey++;
            execStmt(qLkKey, k, fromRid, rel, toId, toRid);
            execStmt(qLk, rid, k, originRid);
            execStmt(qLkHead, k, rid);
            return rid;
        };

        constexpr int kArchivePool = 64;
        std::array<MetadataBlob::Encoded, kArchivePool> archivePool;
        for (int p = 0; p < kArchivePool; ++p) {
            MetadataBlob::FullMetadata meta;
            meta.codec = "flac"; meta.sampleRateHz = 44100; meta.bitrateKbps = 920; meta.channels = 2; meta.bitDepth = 16;
            meta.tags.emplace("TITLE", std::vector<std::string>{"Track " + std::to_string(p)});
            meta.tags.emplace("ARTIST", std::vector<std::string>{"Artist " + std::to_string(p % 16)});
            meta.tags.emplace("ALBUM", std::vector<std::string>{"Album " + std::to_string(p % 8)});
            meta.tags.emplace("COMMENT", std::vector<std::string>{syntheticText(static_cast<std::uint64_t>(p + 1), std::max(16, cfg.residualTagBytes)).toStdString()});
            meta.tags.emplace("LYRICS", std::vector<std::string>{syntheticText(static_cast<std::uint64_t>(p + 101), std::max(16, cfg.residualTagBytes)).toStdString()});
            archivePool[static_cast<std::size_t>(p)] = MetadataBlob::encode(meta);
        }
        auto compObj = object(); setMember(compObj, "duration", Value{std::uint64_t{210000}});
        const Bytes comparableBytes = encodeRecord(compObj), emptyMapBytes = encodeRecord(object());
        const std::string residualNotes(static_cast<std::size_t>(std::max(16, cfg.residualTagBytes)), 'm');

        struct ArtistInfo { std::string id, name; detail::RowId rid = 0; };
        std::vector<ArtistInfo> artists(static_cast<std::size_t>(cfg.albumArtists));
        for (int a = 0; a < cfg.albumArtists; ++a) {
            auto &art = artists[static_cast<std::size_t>(a)];
            art.id = makeId("artist", idSeq++); art.name = "Artist " + std::to_string(a);
            auto ab = object(); setMember(ab, "id", stringValue(art.id)); setMember(ab, "name", stringValue(art.name));
            art.rid = addEntity(art.id, "artist", encodeRecord(ab));
        }
        std::vector<ArtistInfo> aliases(static_cast<std::size_t>(cfg.artistAliases));
        for (int a = 0; a < cfg.artistAliases; ++a) {
            auto &m = aliases[static_cast<std::size_t>(a)];
            const auto &canon = artists[static_cast<std::size_t>(a % cfg.albumArtists)];
            m.id = makeId("artist", idSeq++); m.name = canon.name + " (Alias)";
            auto ab = object(); setMember(ab, "id", stringValue(m.id)); setMember(ab, "name", stringValue(m.name));
            m.rid = addEntity(m.id, "artist", encodeRecord(ab));
            execStmt(qAlias, m.rid, canon.rid);
        }
        if (!aliases.empty()) out.aliasedCanonicalArtist = artists[0].id;

        struct ConcreteEdition { std::string releaseId; detail::RowId releaseRid = 0; std::vector<std::pair<std::string, detail::RowId>> tracks; };
        const int concreteCount = std::min(cfg.concreteEditionAlbums, cfg.albums);
        std::vector<ConcreteEdition> editions(static_cast<std::size_t>(concreteCount));
        std::vector<int> filesPerAlbum(static_cast<std::size_t>(cfg.albums), 0);
        for (int i = 0; i < cfg.capturedFiles; ++i) filesPerAlbum[static_cast<std::size_t>(i % cfg.albums)]++;

        for (int a = 0; a < concreteCount; ++a) {
            auto &ed = editions[static_cast<std::size_t>(a)];
            ed.releaseId = makeId("release", idSeq++);
            const bool useAlias = (a == 1 && !aliases.empty());
            const auto &art = useAlias ? aliases[0] : artists[static_cast<std::size_t>(a % cfg.albumArtists)];
            const int nTrk = std::max(1, filesPerAlbum[static_cast<std::size_t>(a)]);
            Value::Array mediaArr;
            for (int d = 1; d <= (a == 0 ? 2 : 1); ++d) {
                Value::Array dt;
                const int lo = (a == 0 && d == 2) ? nTrk / 2 : 0;
                const int hi = (a == 0 && d == 1) ? nTrk / 2 : nTrk;
                for (int t = lo; t < hi; ++t) {
                    const std::string tid = makeId("track", idSeq++);
                    ed.tracks.push_back({tid, 0});
                    auto to = object();
                    setMember(to, "id", stringValue(tid));
                    setMember(to, "position", Value{static_cast<std::uint64_t>(t - lo + 1)});
                    setMember(to, "title", stringValue("Edition Track " + std::to_string(t + 1)));
                    dt.push_back(std::move(to));
                }
                if (!dt.empty()) { auto m = object(); setMember(m, "position", Value{static_cast<std::uint64_t>(d)}); setMember(m, "tracks", Value{std::move(dt)}); mediaArr.push_back(std::move(m)); }
            }
            auto rb = object();
            setMember(rb, "id", stringValue(ed.releaseId));
            if (a != 2) setMember(rb, "title", stringValue("Concrete Edition " + std::to_string(a)));
            setMember(rb, "released", stringValue("2021-06-15")); setMember(rb, "original_released", stringValue("2020-01-10"));
            auto cr = object(); setMember(cr, "artist", stringValue(art.id)); if (a != 2) setMember(cr, "name", stringValue(art.name));
            Value::Array crs; crs.push_back(std::move(cr)); setMember(rb, "credits", Value{std::move(crs)});
            setMember(rb, "media", Value{std::move(mediaArr)});
            ed.releaseRid = addEntity(ed.releaseId, "release", encodeRecord(rb));
            for (std::size_t t = 0; t < ed.tracks.size(); ++t) {
                ed.tracks[t].second = nextRid++;
                execStmt(qId, ed.tracks[t].second, std::string_view(ed.tracks[t].first), std::string_view("track"));
                execStmt(qTrkOwn, ed.tracks[t].second, ed.releaseRid);
                auto tb = object(); setMember(tb, "id", stringValue(ed.tracks[t].first)); setMember(tb, "position", Value{static_cast<std::uint64_t>(t + 1)});
                execStmt(qTrk, ed.tracks[t].second, ed.releaseRid, encodeRecord(tb));
            }
            if (a == 0) out.concreteEditionRelease = ed.releaseId;
            if (a == 1 && useAlias) out.aliasedEditionRelease = ed.releaseId;
            if (a == 2) {
                out.overriddenEditionRelease = ed.releaseId;
                const std::string ovId = makeId("evidence", idSeq++);
                auto ovF = object(); setMember(ovF, "title", stringValue("Catalogue Override Edition"));
                addEvidence(ovId, ed.releaseRid, "catalogue-metadata/1", makeEvidenceBlob(ovId, ed.releaseId, originId, {}, std::move(ovF), std::nullopt, "catalogue-metadata/1", 1700000005000ULL));
            }
        }

        std::vector<int> edCursor(static_cast<std::size_t>(concreteCount), 0);
        int bareRemaining = cfg.bareReleaseFiles;
        constexpr std::array<const char *, 6> genres{"Electronic", "Jazz", "Classical", "Rock", "Ambient", "Folk"};

        for (int i = 0; i < cfg.capturedFiles; ++i) {
            const int albIdx = i % cfg.albums, artIdx = albIdx % cfg.albumArtists, trkOrd = i / cfg.albums;
            const bool isConcrete = albIdx < concreteCount;
            const bool isBare = !isConcrete && bareRemaining > 0 && (albIdx == concreteCount);
            if (isBare) --bareRemaining;

            const std::string fileId = makeId("file", idSeq++), recId = makeId("recording", idSeq++);
            char relPath[96];
            const int relLen = std::snprintf(relPath, sizeof(relPath), "alb%05d/d%02d_t%03d_f%06d.flac",
                albIdx, (trkOrd / 12) + 1, isConcrete ? (999 - trkOrd) : ((trkOrd % 12) + 1), i);
            const std::string fullPath = std::string("/synthetic-music/").append(relPath, static_cast<std::size_t>(relLen));

            auto fb = object(); setMember(fb, "id", stringValue(fileId)); setMember(fb, "locator", stringValue(fullPath));
            const detail::RowId fileRid = addEntity(fileId, "file", encodeRecord(fb));
            auto recObj = object(); setMember(recObj, "id", stringValue(recId));
            const detail::RowId recRid = addEntity(recId, "recording", encodeRecord(recObj));

            std::string releaseId, trackId;
            detail::RowId releaseRid = 0, trackRid = 0;
            bool isScannerSlot = false;
            if (isConcrete) {
                auto &ed = editions[static_cast<std::size_t>(albIdx)];
                const auto &tp = ed.tracks[static_cast<std::size_t>(edCursor[static_cast<std::size_t>(albIdx)]++)];
                releaseId = ed.releaseId; releaseRid = ed.releaseRid; trackId = tp.first; trackRid = tp.second;
            } else {
                releaseId = makeId("release", idSeq++);
                auto rb = object(); setMember(rb, "id", stringValue(releaseId));
                if (!isBare) {
                    isScannerSlot = true; trackId = makeId("track", idSeq++);
                    auto to = object(); setMember(to, "id", stringValue(trackId)); setMember(to, "position", Value{static_cast<std::uint64_t>((trkOrd % 12) + 1)});
                    Value::Array ta; ta.push_back(std::move(to));
                    auto med = object(); setMember(med, "position", Value{static_cast<std::uint64_t>((trkOrd / 12) + 1)}); setMember(med, "tracks", Value{std::move(ta)});
                    Value::Array ma; ma.push_back(std::move(med)); setMember(rb, "media", Value{std::move(ma)});
                }
                releaseRid = addEntity(releaseId, "release", encodeRecord(rb));
                if (!isBare) {
                    trackRid = nextRid++;
                    execStmt(qId, trackRid, std::string_view(trackId), std::string_view("track"));
                    execStmt(qTrkOwn, trackRid, releaseRid);
                    auto tb = object(); setMember(tb, "id", stringValue(trackId)); setMember(tb, "position", Value{static_cast<std::uint64_t>((trkOrd % 12) + 1)});
                    execStmt(qTrk, trackRid, releaseRid, encodeRecord(tb));
                }
            }

            const std::string relEvId = makeId("evidence", idSeq++);
            const bool dropAA = !isConcrete && ((albIdx * 100 / std::max(1, cfg.albums)) < cfg.noAlbumArtistPercent);
            {
                auto rf = object();
                setMember(rf, "title", stringValue("Synthetic Album " + std::to_string(albIdx)));
                setMember(rf, "released", stringValue(std::to_string(1980 + (albIdx % 45)) + "-03-14"));
                setMember(rf, "original_released", stringValue(std::to_string(1980 + (albIdx % 45))));
                setMember(rf, "country", stringValue("JP"));
                Value::Array lb; lb.push_back(stringValue("Label " + std::to_string(albIdx % 50))); setMember(rf, "labels", Value{std::move(lb)});
                Value::Array ct; ct.push_back(stringValue("CAT-" + std::to_string(albIdx))); setMember(rf, "catalogue_numbers", Value{std::move(ct)});
                if (!dropAA) {
                    auto cr = object(); setMember(cr, "artist", stringValue(artists[static_cast<std::size_t>(artIdx)].id)); setMember(cr, "name", stringValue(artists[static_cast<std::size_t>(artIdx)].name));
                    Value::Array crs; crs.push_back(std::move(cr)); setMember(rf, "credits", Value{std::move(crs)});
                }
                addEvidence(relEvId, releaseRid, "private-metadata/1", makeEvidenceBlob(relEvId, releaseId, originId, fileId, std::move(rf)));
            }
            if (isScannerSlot && out.overriddenScannerRelease.empty()) {
                out.overriddenScannerRelease = releaseId;
                const std::string ovId = makeId("evidence", idSeq++);
                auto ovF = object(); setMember(ovF, "title", stringValue("Catalogue Override Scanner Single"));
                addEvidence(ovId, releaseRid, "catalogue-metadata/1", makeEvidenceBlob(ovId, releaseId, originId, {}, std::move(ovF), std::nullopt, "catalogue-metadata/1", 1700000005000ULL));
            }

            const std::string recEvId = makeId("evidence", idSeq++);
            {
                const auto &pArt = artists[static_cast<std::size_t>((artIdx + (dropAA ? 0 : (i % 3))) % cfg.albumArtists)];
                if (dropAA && out.fallbackPerformerFile.empty()) { out.fallbackPerformerFile = fullPath; out.fallbackPerformerArtist = pArt.name; }
                auto pf = object();
                setMember(pf, "title", stringValue("Synthetic Track " + std::to_string(i)));
                setMember(pf, "duration_ms", Value{std::uint64_t{210000}});
                Value::Array ga; ga.push_back(stringValue(genres[static_cast<std::size_t>(albIdx % 6)])); setMember(pf, "genres", Value{std::move(ga)});
                auto cr = object(); setMember(cr, "artist", stringValue(pArt.id)); setMember(cr, "name", stringValue(pArt.name));
                Value::Array crs; crs.push_back(std::move(cr)); setMember(pf, "credits", Value{std::move(crs)});
                auto tags = object();
                Value::Array nv; nv.push_back(stringValue(residualNotes)); setMember(tags, "NOTES", Value{std::move(nv)});
                Value::Array cv; cv.push_back(stringValue("Composer " + std::to_string(albIdx % 12))); setMember(tags, "COMPOSER", Value{std::move(cv)});
                auto ext = object(); setMember(ext, "capture", stringValue("taglib-property-map")); setMember(ext, "version", Value{std::uint64_t{1}}); setMember(ext, "tags", std::move(tags));
                addEvidence(recEvId, recRid, "private-metadata/1", makeEvidenceBlob(recEvId, recId, originId, fileId, std::move(pf), std::move(ext)));
            }
            for (int e = 0; e < cfg.extraRecordsPerFile; ++e) {
                const std::string exId = makeId("evidence", idSeq++);
                auto ef = object(); setMember(ef, "id", stringValue(exId)); setMember(ef, "note", stringValue("aux-" + std::to_string(e)));
                const detail::RowId rid = nextRid++;
                execStmt(qId, rid, std::string_view(exId), std::string_view("evidence"));
                execStmt(qRec, rid, std::string_view("evidence"), encodeRecord(ef));
            }

            std::string lkRec, lkTrk, lkPlay;
            (void)addLink(fileRid, "file-of", recId, recRid, lkRec);
            detail::RowId lkTrkRid = 0;
            if (!trackId.empty()) {
                lkTrkRid = addLink(fileRid, "file-of", trackId, trackRid, lkTrk);
                (void)addLink(trackRid, "plays-recording", recId, recRid, lkPlay);
            }
            execStmt(qPlace, std::string_view(relPath, static_cast<std::size_t>(relLen)), fileRid, detail::RowId(0));

            auto subjEv = object(); setMember(subjEv, releaseId, stringValue(relEvId)); setMember(subjEv, recId, stringValue(recEvId));
            const Bytes subjBytes = encodeRecord(subjEv);
            const auto &arc = archivePool[static_cast<std::size_t>(i % kArchivePool)];
            const ByteView arcView(arc.data.data(), arc.data.size());
            out.totalArchiveRawBytes += arc.rawSize;
            if (trackId.empty()) execStmt(qCapBare, fileRid, std::string_view(recId), emptyMapBytes, std::string_view(recEvId), arcView, detail::RowId(arc.rawSize), comparableBytes, subjBytes);
            else execStmt(qCapSlot, fileRid, std::string_view(recId), std::string_view(trackId), emptyMapBytes, std::string_view(recEvId), arcView, detail::RowId(arc.rawSize), comparableBytes, subjBytes);
            if (isScannerSlot) execStmt(qSlot, fileRid, trackRid, lkTrkRid);
            execStmt(qCont, fileRid, detail::RowId(i + 1), std::string_view(std::to_string(200000 + i)));
            execStmt(qGrp, std::string_view(recId), encodeSourceGroup(recId, fileId, fullPath, lkRec, trackId, lkTrk, lkPlay, releaseId));
        }
        for (int p = 0; p < cfg.placeholderFiles; ++p) {
            const std::string fid = makeId("file", idSeq++), rel = "pending/p" + std::to_string(p) + ".flac";
            auto fb = object(); setMember(fb, "id", stringValue(fid)); setMember(fb, "locator", stringValue("/synthetic-music/" + rel));
            const detail::RowId frid = addEntity(fid, "file", encodeRecord(fb));
            execStmt(qPlace, std::string_view(rel), frid, detail::RowId(1));
        }
        db.exec("UPDATE ops_catalogue_revision SET revision=5 WHERE singleton=1");
        tx.commit();
        db.exec("PRAGMA synchronous=FULL; PRAGMA wal_checkpoint(TRUNCATE);");
        if (detail::Query(db, "PRAGMA foreign_key_check").next()) { if (errOut) *errOut = QStringLiteral("foreign_key_check failed"); return false; }
        detail::Query cnt(db, "SELECT count(*) FROM record");
        if (cnt.next()) out.totalRecordRows = cnt.integer(0);
        return true;
    } catch (const detail::Failure &f) {
        if (errOut) *errOut = QString::fromStdString(f.error.detail);
        return false;
    } catch (const std::exception &ex) {
        if (errOut) *errOut = QString::fromUtf8(ex.what());
        return false;
    }
}

QByteArray digestBrowseIndex(const LocalCatalogue::BrowseIndex &idx)
{
    QCryptographicHash h(QCryptographicHash::Sha256);
    const auto addInt = [&](qint64 v) { h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v))); };
    const auto addBytes = [&](const QByteArray &b) { addInt(b.size()); h.addData(b); };
    const auto addStr = [&](const std::string &s) { addInt(static_cast<qint64>(s.size())); h.addData(QByteArrayView(s.data(), static_cast<qsizetype>(s.size()))); };
    addInt(static_cast<qint64>(idx.artists.size()));
    for (const auto &[artKey, art] : idx.artists) {
        addStr(artKey); addStr(art.display.browseId); addStr(art.display.name); addStr(art.display.browseDetail); addInt(art.display.albumCount);
        addInt(static_cast<qint64>(art.albums.size()));
        for (const auto &[albKey, offsets] : art.albums) { addStr(albKey); addInt(static_cast<qint64>(offsets.size())); for (const std::size_t o : offsets) addInt(static_cast<qint64>(o)); }
    }
    addInt(static_cast<qint64>(idx.albums.size()));
    for (const auto &[albKey, alb] : idx.albums) {
        addStr(albKey); addStr(alb.display.browseId); addStr(alb.display.title); addStr(alb.display.albumArtistName);
        addStr(alb.display.date); addStr(alb.display.originalDate); addStr(alb.display.representativeDir); addStr(alb.display.browseDetail);
        addInt(alb.display.trackCount); addStr(alb.artistKey); addInt(static_cast<qint64>(alb.commonAlbumArtists.size()));
        for (const auto &aa : alb.commonAlbumArtists) addStr(aa);
        addInt(static_cast<qint64>(alb.sources.size()));
        for (const auto &src : alb.sources) {
            addStr(src.path); addStr(src.file); addStr(src.slot); addInt(src.version); addInt(src.medium); addInt(src.position); addStr(src.title);
            const auto id = alb.identity(src);
            addStr(id.artistKey); addStr(id.albumKey); addStr(id.release); addStr(id.slot); addStr(id.recording);
            addStr(id.canonicalRecording); addStr(id.observedRecording);
            addInt(static_cast<qint64>(id.albumArtists.size())); for (const auto &aa : id.albumArtists) addStr(aa);
            addInt(static_cast<qint64>(id.sourceLinks.size())); for (const auto &l : id.sourceLinks) addStr(l);
            addInt(static_cast<qint64>(id.playLinks.size())); for (const auto &l : id.playLinks) addStr(l);
            const auto recId = alb.recordingId(src);
            addBytes(QByteArray(recId.data(), static_cast<qsizetype>(recId.size())));
        }
    }
    return h.result().toHex();
}

} // namespace

class TestLocalCatalogueBrowseScale : public QObject {
    Q_OBJECT

private slots:
    void highMetadataBrowseInvariants()
    {
        QTemporaryDir stateDir;
        QVERIFY(stateDir.isValid());
        const auto prevEnv = qgetenv("MUZAITEN_STATE_ROOT");
        const auto restoreEnv = qScopeGuard([prevEnv] { qputenv("MUZAITEN_STATE_ROOT", prevEnv); });

        SeedConfig cfg; SeedSummary sum; QString err;
        QVERIFY2(seedHighMetadataCore(stateDir.path(), cfg, sum, &err), qPrintable(err));
        const auto corePath = CorePath::checked(AppPaths::resolveProfile(), sum.generation);
        QVERIFY(corePath);
        auto core = CoreStore::openReusableReader(*corePath);
        QVERIFY(core);
        const auto rev = core->localCatalogueRevision();
        QVERIFY(rev);

        const auto idx = LocalCatalogue::makeBrowseIndex(*core, *rev, std::nullopt, true, [] { return false; });
        const auto idxNoPh = LocalCatalogue::makeBrowseIndex(*core, *rev, std::nullopt, false, [] { return false; });
        int totalSrc = 0, noPhSrc = 0;
        for (const auto &[k, alb] : idx.albums) totalSrc += static_cast<int>(alb.sources.size());
        for (const auto &[k, alb] : idxNoPh.albums) noPhSrc += static_cast<int>(alb.sources.size());
        QCOMPARE(totalSrc, cfg.capturedFiles + cfg.placeholderFiles);
        QCOMPARE(noPhSrc, cfg.capturedFiles);

        // Multi-disc concrete edition ordering and identity round-trip.
        const std::string concKey = sum.concreteEditionRelease;
        QVERIFY(idx.albums.contains(concKey));
        const auto &conc = idx.albums.at(concKey);
        QCOMPARE(conc.display.title, std::string("Concrete Edition 0"));
        QCOMPARE(conc.sources.front().medium, 1); QCOMPARE(conc.sources.front().position, 1); QCOMPARE(conc.sources.back().medium, 2);
        for (std::size_t i = 1; i < conc.sources.size(); ++i) {
            const auto &a = conc.sources[i - 1], &b = conc.sources[i];
            QVERIFY(std::tie(a.medium, a.position, a.path, a.file, a.slot) <= std::tie(b.medium, b.position, b.path, b.file, b.slot));
        }
        for (const auto &src : conc.sources) {
            const auto id = conc.identity(src);
            QCOMPARE(id.release, concKey); QCOMPARE(id.albumKey, concKey); QVERIFY(!id.slot.empty());
            QCOMPARE(conc.recordingId(src), id.recording);
            QCOMPARE(id.sourceLinks.size(), std::size_t{1}); QCOMPARE(id.playLinks.size(), std::size_t{1});
        }

        // catalogue-metadata/1 overrides on concrete edition and scanner release.
        const std::string ovEdKey = sum.overriddenEditionRelease;
        QCOMPARE(idx.albums.at(ovEdKey).display.title, std::string("Catalogue Override Edition"));
        QCOMPARE(idx.albums.at(ovEdKey).display.albumArtistName, std::string("Artist 2"));
        bool sawScanOv = false, sawFallback = false;
        for (const auto &[k, alb] : idx.albums) {
            if (alb.display.title == "Catalogue Override Scanner Single") {
                sawScanOv = true; QCOMPARE(alb.display.trackCount, cfg.capturedFiles / cfg.albums);
            }
            for (const auto &src : alb.sources) {
                if (src.path == sum.fallbackPerformerFile) {
                    sawFallback = true; QCOMPARE(alb.display.albumArtistName, sum.fallbackPerformerArtist);
                    QVERIFY(alb.commonAlbumArtists.empty());
                }
            }
        }
        QVERIFY(sawScanOv); QVERIFY(sawFallback);

        // Artist alias merge and group mode coverage.
        const std::string canonArt = "core-artist/" + sum.aliasedCanonicalArtist;
        QVERIFY(idx.artists.at(canonArt).albums.contains(concKey));
        QVERIFY(idx.artists.at(canonArt).albums.contains(sum.aliasedEditionRelease));
        for (const auto mode : {BrowseGroupMode::AlbumArtistCombined, BrowseGroupMode::TrackArtist,
                                BrowseGroupMode::Genre, BrowseGroupMode::Year, BrowseGroupMode::Composer}) {
            const auto mIdx = LocalCatalogue::makeBrowseIndex(*core, *rev, std::nullopt, false, [] { return false; }, 128 * 1024 * 1024, mode);
            int mSrc = 0; for (const auto &[k, alb] : mIdx.albums) mSrc += static_cast<int>(alb.sources.size());
            QCOMPARE(mSrc, cfg.capturedFiles); QVERIFY(!mIdx.artists.empty());
        }
        auto transientCore = CoreStore::open(*corePath);
        QVERIFY(transientCore);
        QCOMPARE(digestBrowseIndex(LocalCatalogue::makeBrowseIndex(*transientCore, *rev, std::nullopt, true, [] { return false; })), digestBrowseIndex(idx));
    }

    void rejectTrailingEvidence()
    {
        QTemporaryDir stateDir;
        QVERIFY(stateDir.isValid());
        const auto prevEnv = qgetenv("MUZAITEN_STATE_ROOT");
        const auto restoreEnv = qScopeGuard([prevEnv] { qputenv("MUZAITEN_STATE_ROOT", prevEnv); });
        SeedSummary sum;
        QString err;
        QVERIFY2(seedHighMetadataCore(stateDir.path(), SeedConfig{}, sum, &err), qPrintable(err));
        const auto path = CorePath::checked(AppPaths::resolveProfile(), sum.generation);
        QVERIFY(path);
        {
            detail::Database db(std::filesystem::path(QFile::encodeName(sum.coreFile).toStdString()), true);
            db.exec("UPDATE ops_file_capture SET subject_evidence=CAST(subject_evidence||X'00' AS BLOB)"
                    " WHERE file_rid=(SELECT MIN(file_rid) FROM ops_file_capture WHERE length(subject_evidence)>0)");
            QCOMPARE(sqlite3_changes(db.get()), 1);
        }
        auto reader = CoreStore::open(*path);
        QVERIFY(reader);
        const auto visited = reader->visitLocalCatalogue(std::nullopt, [](const LocalCatalogueFile &) {}, {});
        QVERIFY2(!visited, "A prefix of a damaged evidence record cannot authorize a Library result");
    }

    void fullScaleBenchmarkIfRequested()
    {
        const QByteArray benchDirBytes = qgetenv("MUZAITEN_BROWSE_BENCH_DIR");
        if (benchDirBytes.isEmpty()) QSKIP("Set MUZAITEN_BROWSE_BENCH_DIR to run the 99K synthetic benchmark");
        const QString benchDir = QFile::decodeName(benchDirBytes);
        const auto prevEnv = qgetenv("MUZAITEN_STATE_ROOT");
        const auto restoreEnv = qScopeGuard([prevEnv] { qputenv("MUZAITEN_STATE_ROOT", prevEnv); });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(benchDir));

        const QString genFile = QDir(benchDir).filePath(QStringLiteral("generation.txt"));
        std::optional<GenerationId> gen;
        if (QFile::exists(genFile)) {
            QFile f(genFile); QVERIFY(f.open(QIODevice::ReadOnly));
            const auto parsed = GenerationId::parse(f.readAll().trimmed().toStdString()); QVERIFY(parsed); gen = *parsed;
        } else {
            SeedConfig cfg{98831, 593, 2500, 7053, 120, 2000, 200, 11, 1400, 25};
            if (const QByteArray nEnv = qgetenv("MUZAITEN_BENCH_FILES"); !nEnv.isEmpty()) cfg.capturedFiles = nEnv.toInt();
            QVERIFY(cfg.capturedFiles >= 1000 && cfg.capturedFiles <= 100000);
            QVERIFY(!QDir(benchDir).exists() || QDir(benchDir).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden));
            QElapsedTimer t; t.start(); SeedSummary sum; QString err;
            QVERIFY2(seedHighMetadataCore(benchDir, cfg, sum, &err), qPrintable(err));
            gen = sum.generation;
            QFile f(genFile); QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QByteArray::fromStdString(gen->text()));
            qInfo() << "Seeded synthetic core in" << t.elapsed() << "ms records=" << sum.totalRecordRows
                    << "rawArchiveMB=" << (sum.totalArchiveRawBytes / 1048576.0) << "dbSizeMB=" << (QFileInfo(sum.coreFile).size() / 1048576.0);
            if (qgetenv("MUZAITEN_BENCH_SEED_ONLY") == "1") return;
        }
        const auto corePath = CorePath::checked(AppPaths::resolveProfile(), *gen); QVERIFY(corePath);
        const bool useTransient = qgetenv("MUZAITEN_BENCH_TRANSIENT") == "1";
        const auto mode = qgetenv("MUZAITEN_BENCH_MODE") == "track_artist" ? BrowseGroupMode::TrackArtist : BrowseGroupMode::AlbumArtist;
        const int runs = std::max(1, qEnvironmentVariableIntValue("MUZAITEN_BENCH_RUNS"));
        const bool wantDigest = qgetenv("MUZAITEN_BENCH_DIGEST") != "0";
        for (int r = 0; r < runs; ++r) {
            auto core = useTransient ? CoreStore::open(*corePath) : CoreStore::openReusableReader(*corePath);
            QVERIFY(core);
            const auto rev = core->localCatalogueRevision(); QVERIFY(rev);
            struct rusage before {}, after {}; getrusage(RUSAGE_SELF, &before);
            QElapsedTimer clock; clock.start();
            const auto idx = LocalCatalogue::makeBrowseIndex(*core, *rev, std::nullopt, false, [] { return false; }, 128 * 1024 * 1024, mode);
            const qint64 elapsedMs = clock.elapsed(); getrusage(RUSAGE_SELF, &after);
            const auto toMs = [](timeval tv) { return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0; };
            int sources = 0; for (const auto &[k, alb] : idx.albums) sources += static_cast<int>(alb.sources.size());
            qInfo().noquote() << QStringLiteral("BENCH run=%1 reader=%2 group=%3 wall_ms=%4 user_ms=%5 sys_ms=%6 rss_kib=%7 artists=%8 albums=%9 sources=%10 digest=%11")
                .arg(r).arg(useTransient ? QStringLiteral("transient") : QStringLiteral("reusable"))
                .arg(mode == BrowseGroupMode::TrackArtist ? QStringLiteral("track_artist") : QStringLiteral("album_artist"))
                .arg(elapsedMs).arg(toMs(after.ru_utime) - toMs(before.ru_utime), 0, 'f', 1).arg(toMs(after.ru_stime) - toMs(before.ru_stime), 0, 'f', 1)
                .arg(after.ru_maxrss).arg(idx.artists.size()).arg(idx.albums.size()).arg(sources)
                .arg(QString::fromLatin1(wantDigest ? digestBrowseIndex(idx) : QByteArrayLiteral("skipped")));
        }
    }
};

QTEST_MAIN(TestLocalCatalogueBrowseScale)
#include "test_local_catalogue_browse_scale.moc"
