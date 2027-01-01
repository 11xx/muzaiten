#include "app/RecoveryFolder.h"
#include "app/StoreGeneration.h"
#include "domain/Checkpoint.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace muzaiten::domain;
using muzaiten::native::Json;

namespace {

std::string child(const std::string &parent) { return parent + "/Muzaiten Recovery"; }
std::string marker(const std::string &directory) { return directory + "/.muzaiten-recovery-folder"; }

bool makeLink(const std::string &target, const std::string &link)
{
    return ::symlink(target.c_str(), link.c_str()) == 0;
}

bool writeMarker(const std::string &directory, std::string_view identity)
{
    const std::string path = marker(directory);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    const ssize_t n = ::write(fd, identity.data(), identity.size());
    const int closeRc = ::close(fd);
    return n == static_cast<ssize_t>(identity.size()) && closeRc == 0;
}

AppPaths::Profile makeTestProfile(const std::filesystem::path &root)
{
    return {
        root.string(),
        (root / "data").string(),
        (root / "state").string(),
        (root / "cache").string(),
        (root / "config").string(),
    };
}

bool writeFileBytes(const std::string &path, std::string_view bytes, mode_t mode = 0600U)
{
    const std::filesystem::path p(path);
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    if (ec) {
        return false;
    }
    if (!nt::writeFile(p, bytes)) {
        return false;
    }
    return ::chmod(path.c_str(), mode) == 0;
}

std::string readFileBytesStr(const std::string &path)
{
    return nt::readFile(path).value_or(std::string{});
}

bool hasExactMode(const std::string &path, mode_t expectedMode, bool expectDir)
{
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return false;
    }
    if (expectDir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
        return false;
    }
    return (st.st_mode & 0777U) == expectedMode;
}

bool isUuidString(std::string_view s)
{
    if (s.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') {
                return false;
            }
        } else if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return true;
}

bool mkpath(const std::filesystem::path &p)
{
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return !ec;
}

} // namespace

class RecoveryDirectoryTest final {
public:
    NT_SUITE(RecoveryDirectoryTest)
        NT_DATA_CASE(acceptsExistingParent)
        NT_CASE(keepsTheArchiveThatIsSavedAgain)
        NT_CASE(refusesUnsafeChoices)
        NT_CASE(completesInterruptedMarker)
        NT_CASE(detectsReplacementAtSavedPath)
        NT_CASE(refusesMutatedNewSegmentDuringPublication)
        NT_CASE(pausesAutomaticRetriesOnDeterministicFailure)
        NT_CASE(pausesAfterSlowCopy)
        NT_CASE(rollsOverSixteenSegmentsAndCleansScratch)
        NT_CASE(keepsNoNamedScratchWhileCopying)
        NT_CASE(uiConfigSnapshotRoundTripAndStaleCleanup)
        NT_CASE(uiConfigWritesOnlyChangedFiles)
        NT_CASE(uiConfigRestoreDetectsCorruptionWithoutOverwriting)
        NT_CASE(uiConfigRejectsSymlinksTraversalAndNonRegular)
        NT_CASE(uiConfigEmptyAndAbsentDirectoriesSucceed)
        NT_CASE(uiConfigReplacesInterruptedFiles)
        NT_CASE(storeGenerationContainedProfileValidatesUiAndUmberPaths)
    NT_END_SUITE()

    void initTestCase();
    void acceptsExistingParent_data();
    void acceptsExistingParent();
    void keepsTheArchiveThatIsSavedAgain();
    void refusesUnsafeChoices();
    void completesInterruptedMarker();
    void detectsReplacementAtSavedPath();
    void refusesMutatedNewSegmentDuringPublication();
    void pausesAutomaticRetriesOnDeterministicFailure();
    void pausesAfterSlowCopy();
    void rollsOverSixteenSegmentsAndCleansScratch();
    void keepsNoNamedScratchWhileCopying();
    void uiConfigSnapshotRoundTripAndStaleCleanup();
    void uiConfigWritesOnlyChangedFiles();
    void uiConfigRestoreDetectsCorruptionWithoutOverwriting();
    void uiConfigRejectsSymlinksTraversalAndNonRegular();
    void uiConfigEmptyAndAbsentDirectoriesSucceed();
    void uiConfigReplacesInterruptedFiles();
    void storeGenerationContainedProfileValidatesUiAndUmberPaths();

private:
    nt::TempDir m_fixture;
    std::filesystem::path m_root;
    AppPaths::Profile m_profile;
    std::string m_choiceFile;
    std::optional<CoreResult<void>> m_ready;
    muzaiten::test::ProcessCoordinator m_owner;
};

void RecoveryDirectoryTest::initTestCase()
{
    NT_VERIFY(m_fixture.isValid());
    std::error_code ec;
    m_root = std::filesystem::canonical(m_fixture.path(), ec);
    NT_VERIFY(!ec && !m_root.empty());
    for (const auto *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"}) {
        NT_COMPARE(::setenv(variable, (m_root / variable).c_str(), 1), 0);
    }

    const auto installation = m_root / "installation";
    m_profile = {
        installation.string(),
        (installation / "data").string(),
        (installation / "state").string(),
        (installation / "cache").string(),
        (installation / "config").string(),
    };
    NT_COMPARE(::mkdir(m_profile.root.c_str(), 0700), 0);
    NT_COMPARE(::mkdir(m_profile.state.c_str(), 0700), 0);
    const auto pair = HistoryPath::checked(m_profile, GenerationId::mint());
    NT_VERIFY2(pair.has_value(), pair ? "" : pair.error().detail);
    m_owner = muzaiten::test::makeProcessCoordinator(*pair, DomainOpen::InitializePair,
        [this](CoreResult<void> ready) { m_ready = std::move(ready); });
    NT_VERIFY(nt::waitFor([this] { return m_ready.has_value(); }, 10000));
    NT_VERIFY2(m_ready->has_value(), *m_ready ? "" : m_ready->error().detail);
    NT_VERIFY(m_owner->identity().has_value());
    m_choiceFile = (std::filesystem::path(m_profile.state)
        / ("recovery-" + m_owner->identity()->installation + ".json")).string();
}

void RecoveryDirectoryTest::acceptsExistingParent_data()
{
    nt::addRow("direct", std::string("real/music"));
    nt::addRow("trailing-separators", std::string("real/music///"));
    nt::addRow("symbolic-link", std::string("shortcut"));
    nt::addRow("symbolic-link-with-separator", std::string("shortcut/"));
    nt::addRow("physical-link-parent", std::string("shortcut/../music"));
}

// The directory choice stores the real destination and its identity even when
// the picker spelling includes separators or traverses a symbolic link.
void RecoveryDirectoryTest::acceptsExistingParent()
{
    const auto &selection = nt::fetch<std::string>();
    const auto area = m_root / std::string(nt::currentRowName());
    const std::string parent = (area / "real/music").string();
    NT_VERIFY(mkpath(parent));
    NT_VERIFY(makeLink(parent, (area / "shortcut").string()));

    RecoveryFolder recovery(*m_owner, m_profile);
    const auto message = recovery.choose(area.string() + "/" + selection);
    NT_VERIFY2(message.empty(), message);
    const auto destination = child(parent);
    NT_COMPARE(muzaiten::native::getString(recovery.status(), "folder"), destination);

    struct stat info {};
    NT_COMPARE(::lstat(destination.c_str(), &info), 0);
    NT_VERIFY(S_ISDIR(info.st_mode));
    NT_COMPARE(info.st_uid, ::geteuid());
    NT_COMPARE(info.st_mode & 077U, 0U);

    const auto identity = nt::readFile(marker(destination));
    NT_VERIFY(identity.has_value());
    NT_VERIFY2(isUuidString(*identity), *identity);
    const auto choiceBytes = nt::readFile(m_choiceFile);
    NT_VERIFY(choiceBytes.has_value());
    const auto saved = muzaiten::native::parseJsonObject(*choiceBytes);
    NT_VERIFY(saved.has_value());
    NT_COMPARE(muzaiten::native::getString(*saved, "decision"), std::string("enabled"));
    NT_COMPARE(muzaiten::native::getString(*saved, "folder"), destination);
    NT_COMPARE(muzaiten::native::getString(*saved, "stateDirectory"), m_profile.state);
    NT_COMPARE(muzaiten::native::getString(*saved, "identity"), *identity);
}

// The archive and the directory around it name the same place, so saving what
// the page shows keeps the location and what is known about the last copy.
void RecoveryDirectoryTest::keepsTheArchiveThatIsSavedAgain()
{
    using muzaiten::native::getObjectOrEmpty;
    using muzaiten::native::getString;
    const auto parent = (m_root / "saved-again").string();
    NT_VERIFY(mkpath(parent));
    RecoveryFolder recovery(*m_owner, m_profile);
    NT_COMPARE(recovery.choose(parent), std::string());
    const auto current = [&] { return muzaiten::native::getBool(recovery.status(), "current"); };
    NT_VERIFY(nt::waitFor(current, 15000));
    const auto last = getObjectOrEmpty(recovery.status(), "last");
    for (const auto &saved : {child(parent), child(parent) + "/", parent}) {
        NT_COMPARE(recovery.choose(saved), std::string());
        NT_COMPARE(getString(recovery.status(), "folder"), child(parent));
        NT_VERIFY(getObjectOrEmpty(recovery.status(), "last") == last);
        NT_VERIFY(nt::waitFor(current, 15000));
        NT_VERIFY(getObjectOrEmpty(recovery.status(), "last") == last);
    }
    NT_VERIFY(!nt::fileExists(child(child(parent))));

    // An archive that lies in another one stays there, and so does the outer one.
    const auto inner = child(child(parent));
    NT_COMPARE(::mkdir(inner.c_str(), 0700), 0);
    const std::string identity = "2b0f7a52-5f0e-4f6c-9d53-0f6f3d1c8a11";
    NT_VERIFY(writeMarker(inner, identity));
    NT_COMPARE(recovery.choose(inner), std::string());
    NT_COMPARE(getString(recovery.status(), "folder"), inner);
    NT_COMPARE(readFileBytesStr(marker(inner)), identity);
    NT_VERIFY(nt::waitFor(current, 15000));
    NT_COMPARE(recovery.choose(inner), std::string());
    NT_COMPARE(getString(recovery.status(), "folder"), inner);
    NT_VERIFY(!nt::fileExists(child(inner)));
    NT_VERIFY(nt::waitFor(current, 15000));
    for (const auto &archive : {inner, child(parent)}) {
        const auto found = discoverCheckpoints(archive);
        NT_VERIFY2(found.has_value(), found ? "" : found.error().detail);
        NT_COMPARE(found->lineages.size(), std::size_t(1));
        NT_COMPARE(found->lineages.front().points.size(), std::size_t(1));
    }
    NT_COMPARE(recovery.choose(parent), std::string());
    NT_COMPARE(getString(recovery.status(), "folder"), child(parent));
}

// Refused paths leave the prior choice intact and do not initialize a marker
// at the unsafe destination.
void RecoveryDirectoryTest::refusesUnsafeChoices()
{
    const auto area = m_root / "refusals";
    NT_VERIFY(mkpath(area));
    const std::string missing = (area / "missing").string();
    const std::string dangling = (area / "dangling").string();
    NT_VERIFY(makeLink(missing, dangling));
    const std::string regular = (area / "file").string();
    NT_VERIFY(nt::writeFile(regular, ""));

    const std::string stateAlias = (area / "state-alias").string();
    NT_VERIFY(makeLink(m_profile.state, stateAlias));
    const std::string ordinary = AppPaths::ordinaryProfile().data;
    NT_VERIFY(mkpath(ordinary));
    const std::string ordinaryAlias = (area / "ordinary-alias").string();
    NT_VERIFY(makeLink(ordinary, ordinaryAlias));

    const std::string real = (area / "real").string();
    NT_VERIFY(mkpath(real));
    const std::string linkedChild = (area / "linked-child").string();
    NT_VERIFY(mkpath(linkedChild));
    NT_VERIFY(makeLink(real, child(linkedChild)));
    const std::string danglingChild = (area / "dangling-child").string();
    NT_VERIFY(mkpath(danglingChild));
    NT_VERIFY(makeLink(missing, child(danglingChild)));

    const std::string sharedChild = (area / "shared-child").string();
    NT_VERIFY(mkpath(child(sharedChild)));
    NT_COMPARE(::chmod(child(sharedChild).c_str(), 0755), 0);
    const std::string badMarker = (area / "bad-marker").string();
    NT_VERIFY(mkpath(badMarker));
    NT_COMPARE(::mkdir(child(badMarker).c_str(), 0700), 0);
    NT_VERIFY(writeMarker(child(badMarker), "invalid"));
    const std::string linkedMarker = (area / "linked-marker").string();
    NT_VERIFY(mkpath(linkedMarker));
    NT_COMPARE(::mkdir(child(linkedMarker).c_str(), 0700), 0);
    NT_VERIFY(makeLink(marker(child(area.string())), marker(child(linkedMarker))));

    RecoveryFolder recovery(*m_owner, m_profile);
    const auto accepted = recovery.choose(area.string());
    NT_VERIFY2(accepted.empty(), accepted);
    const auto before = nt::readFile(m_choiceFile);
    NT_VERIFY(before.has_value());

    for (const auto &parent : {missing, dangling + "/", regular}) {
        NT_VERIFY(recovery.choose(parent).contains("another existing directory"));
    }
    for (const auto &parent : {m_profile.state, stateAlias, ordinaryAlias}) {
        NT_VERIFY(recovery.choose(parent).contains("outside application"));
    }
    for (const auto &parent : {linkedChild, danglingChild}) {
        NT_VERIFY(recovery.choose(parent).contains("symbolic link"));
    }
    NT_VERIFY(recovery.choose(sharedChild).contains("private directory owned by you"));
    NT_VERIFY(recovery.choose(badMarker).contains("identity is missing or invalid"));
    NT_VERIFY(recovery.choose(linkedMarker).contains("Cannot safely read the recovery identity file"));

    NT_COMPARE(muzaiten::native::getString(recovery.status(), "folder"), child(area.string()));
    NT_COMPARE(readFileBytesStr(m_choiceFile), *before);
    for (const auto &path : {child(m_profile.state), child(ordinary), marker(real), missing, marker(child(sharedChild))}) {
        NT_VERIFY2(!nt::fileExists(path), path);
    }
    NT_COMPARE(readFileBytesStr(marker(child(badMarker))), std::string("invalid"));
}

// A folder whose marker was created but never written can still be chosen.
void RecoveryDirectoryTest::completesInterruptedMarker()
{
    const auto area = (m_root / "interrupted-marker").string();
    NT_VERIFY(mkpath(area));
    NT_COMPARE(::mkdir(child(area).c_str(), 0700), 0);
    NT_VERIFY(writeMarker(child(area), ""));
    RecoveryFolder recovery(*m_owner, m_profile);
    const auto message = recovery.choose(area);
    NT_VERIFY2(message.empty(), message);
    const auto identity = nt::readFile(marker(child(area)));
    NT_VERIFY(identity.has_value());
    NT_VERIFY2(isUuidString(*identity), *identity);
}

// Reopening a saved choice still uses the original directory after the
// selected link is retargeted. A replacement marker makes it unavailable.
void RecoveryDirectoryTest::detectsReplacementAtSavedPath()
{
    const auto area = m_root / "replacement";
    const std::string original = (area / "original").string();
    const std::string other = (area / "other").string();
    const std::string link = (area / "selection").string();
    NT_VERIFY(mkpath(original));
    NT_VERIFY(mkpath(other));
    NT_VERIFY(makeLink(original, link));
    {
        RecoveryFolder recovery(*m_owner, m_profile);
        const auto message = recovery.choose(link);
        NT_VERIFY2(message.empty(), message);
    }
    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(link, ec) && !ec);
    NT_VERIFY(makeLink(other, link));

    RecoveryFolder reopened(*m_owner, m_profile);
    const auto saved = child(original);
    reopened.retry();
    NT_COMPARE(muzaiten::native::getString(reopened.status(), "folder"), saved);
    NT_VERIFY(!muzaiten::native::getBool(reopened.status(), "unavailable"));
    NT_VERIFY(!nt::fileExists(child(other)));

    std::filesystem::rename(saved, area / "retired", ec);
    NT_VERIFY(!ec);
    NT_COMPARE(::mkdir(saved.c_str(), 0700), 0);
    const auto identity = nt::randomUuid();
    NT_VERIFY(writeMarker(saved, identity));
    // Saving the path that is shown does not take over the other directory.
    const auto choice = readFileBytesStr(m_choiceFile);
    const auto refused = reopened.choose(saved);
    NT_VERIFY2(refused.contains("was replaced") && refused.contains("the directory around it"), refused);
    NT_VERIFY(muzaiten::native::getBool(reopened.status(), "unavailable"));
    NT_COMPARE(readFileBytesStr(m_choiceFile), choice);
    reopened.retry();
    const auto status = reopened.status();
    NT_VERIFY(muzaiten::native::getBool(status, "unavailable"));
    NT_VERIFY(muzaiten::native::getString(status, "error").contains("was replaced"));
    NT_VERIFY(!muzaiten::native::getBool(status, "busy"));

    // Entering the directory around it is a choice of its own.
    NT_COMPARE(reopened.choose(original), std::string());
    NT_VERIFY(!muzaiten::native::getBool(reopened.status(), "unavailable"));
    NT_COMPARE(muzaiten::native::getString(*muzaiten::native::parseJsonObject(readFileBytesStr(m_choiceFile)), "identity"), identity);
}

// Mutating or replacing the newly linked segment during publication must refuse
// before returning verified status and leave the preceding verified point discoverable.
void RecoveryDirectoryTest::refusesMutatedNewSegmentDuringPublication()
{
    namespace fs = std::filesystem;
    using namespace muzaiten::musicdata;

    const auto advanceStore = [&](std::string_view suffix) {
        auto body = object();
        setMember(body, "id", stringValue(TypeId::mint("recording").format()));
        setMember(body, "title", stringValue(std::string("Title ") + std::string(suffix)));
        AdmitCatalogue batch;
        batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
        std::optional<CoreResult<CoreCommandOutcome>> done;
        auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{
            "pub-mut-" + std::string(suffix), std::move(batch), {}
        }, [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
        NT_VERIFY2(req.has_value(), req ? "" : req.error().detail);
        NT_VERIFY(nt::waitFor([&] { return done.has_value(); }, 10000));
        NT_VERIFY2(done->has_value(), *done ? "" : done->error().detail);
    };

    const auto runCheckpoint = [&](const fs::path &folder, CheckpointProgress progress,
                                   std::optional<CoreResult<CheckpointOutcome>> &done) {
        done.reset();
        auto req = checkpoint(*m_owner, m_owner->aliveToken(), folder, CheckpointMode::Advance,
            [&](CoreResult<CheckpointOutcome> reply) { done = std::move(reply); }, {}, std::move(progress));
        NT_VERIFY2(req.has_value(), req ? "" : req.error().detail);
        NT_VERIFY(nt::waitFor([&] { return done.has_value(); }, 15000));
    };

    struct Case {
        const char *name;
        CheckpointPhase phase;
        bool replaceInode;
    };
    const Case cases[] = {
        {"segment-durable-inplace", CheckpointPhase::SegmentDurable, false},
        {"before-manifest-replace", CheckpointPhase::BeforeManifest, true},
        {"manifest-visible-inplace", CheckpointPhase::ManifestVisible, false},
    };

    for (const auto &item : cases) {
        const auto area = m_root / (std::string("pub-mut-") + item.name);
        NT_VERIFY(mkpath(area));
        const fs::path folder = area / "recovery";
        NT_COMPARE(::mkdir(folder.c_str(), 0700), 0);

        std::optional<CoreResult<CheckpointOutcome>> first;
        runCheckpoint(folder, {}, first);
        NT_VERIFY(first.has_value());
        NT_VERIFY2(first->has_value(), *first ? "" : first->error().detail);
        const auto &firstTip = (*first)->manifest.segments.back();
        const fs::path ns = folder / ((*first)->manifest.lineage.installation + "_"
            + (*first)->manifest.lineage.coreOrigin + "_" + (*first)->manifest.lineage.historyOrigin);
        const std::string firstName = firstTip.generation + ".mlb";

        advanceStore(item.name);

        bool mutated = false;
        std::optional<CoreResult<CheckpointOutcome>> second;
        runCheckpoint(folder, [&](CheckpointPhase at) {
            if (at != item.phase) {
                return;
            }
            for (const auto &entry : fs::directory_iterator(ns)) {
                const auto name = entry.path().filename().string();
                if (!name.ends_with(".mlb") || name == firstName) {
                    continue;
                }
                struct stat st {};
                if (::lstat(entry.path().c_str(), &st) != 0) {
                    return;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                in.close();
                if (bytes.empty()) {
                    return;
                }
                bytes[bytes.size() / 2] ^= '\xFF';
                if (item.replaceInode) {
                    const auto tmp = entry.path().native() + ".replaced";
                    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    out.close();
                    ::chmod(tmp.c_str(), 0600);
                    ::rename(tmp.c_str(), entry.path().c_str());
                } else {
                    std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
                    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    out.close();
                    const struct timespec times[2]{st.st_atim, st.st_mtim};
                    ::utimensat(AT_FDCWD, entry.path().c_str(), times, AT_SYMLINK_NOFOLLOW);
                }
                mutated = true;
                return;
            }
        }, second);
        NT_VERIFY2(mutated, item.name);
        NT_VERIFY(second.has_value());
        NT_VERIFY2(!second->has_value(), item.name);
        NT_COMPARE(second->error().code, CoreErrorCode::RecoveryRequired);

        const auto scan = discoverCheckpoints(folder);
        NT_VERIFY2(scan.has_value(), scan ? "" : scan.error().detail);
        NT_COMPARE(scan->lineages.size(), std::size_t{1});
        const auto &lineage = scan->lineages.front();
        NT_COMPARE(lineage.points.size(), std::size_t{1});
        NT_COMPARE(lineage.points.front().manifest.segments.back().generation, firstTip.generation);
        NT_COMPARE(lineage.points.front().manifest.segments.back().digest, firstTip.digest);
        if (item.phase == CheckpointPhase::ManifestVisible) {
            NT_COMPARE(lineage.current, CheckpointRecoveryLineage::Current::Damaged);
            NT_COMPARE(lineage.points.front().kind, CheckpointPointKind::Retained);
        } else {
            NT_COMPARE(lineage.current, CheckpointRecoveryLineage::Current::Verified);
            NT_COMPARE(lineage.points.front().kind, CheckpointPointKind::Current);
        }
    }
}

// Structural checkpoint failures must pause automatic retries so subsequent
// commits do not re-run failing checkpoints in a tight loop, while explicit
// retry resumes protection once the destination is repaired.
void RecoveryDirectoryTest::pausesAutomaticRetriesOnDeterministicFailure()
{
    namespace fs = std::filesystem;
    using namespace muzaiten::musicdata;

    const auto area = m_root / "deterministic-pause";
    NT_VERIFY(mkpath(area));

    RecoveryFolder recovery(*m_owner, m_profile);
    const auto chosen = recovery.choose(area.string());
    NT_VERIFY2(chosen.empty(), chosen);
    NT_VERIFY(nt::waitFor([&] { return muzaiten::native::getBool(recovery.status(), "current"); }, 15000));

    const fs::path folder(muzaiten::native::getString(recovery.status(), "folder"));
    fs::path manifestPath;
    for (const auto &entry : fs::directory_iterator(folder)) {
        if (!entry.is_directory()) {
            continue;
        }
        const auto candidate = entry.path() / "current.cbor";
        if (fs::exists(candidate)) {
            manifestPath = candidate;
            break;
        }
    }
    NT_VERIFY(!manifestPath.empty());

    // Corrupt current.cbor to induce a deterministic RecoveryRequired failure.
    {
        std::ofstream corrupt(manifestPath, std::ios::binary | std::ios::trunc);
        corrupt << "corrupted-manifest";
    }
    recovery.retry();
    NT_VERIFY(nt::waitFor([&] {
        const auto s = recovery.status();
        return !muzaiten::native::getBool(s, "busy") && !muzaiten::native::getString(s, "error").empty();
    }, 15000));
    NT_VERIFY(!muzaiten::native::getBool(recovery.status(), "current"));

    int busyTransitions = 0;
    auto changedConn = recovery.changed.connectScoped([&] {
        if (muzaiten::native::getBool(recovery.status(), "busy")) {
            ++busyTransitions;
        }
    });

    // Advance the store: observe() should report newer work without restarting
    // the failing checkpoint job automatically.
    auto body = object();
    setMember(body, "id", stringValue(TypeId::mint("recording").format()));
    setMember(body, "title", stringValue("Paused retry check"));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
    std::optional<CoreResult<CoreCommandOutcome>> done;
    auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{"pause-retry-1", std::move(batch), {}},
        [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
    NT_VERIFY(req.has_value());
    NT_VERIFY(nt::waitFor([&] { return done.has_value(); }, 10000));
    NT_VERIFY(done->has_value());
    NT_WAIT(2600);
    NT_COMPARE(busyTransitions, 0);
    NT_VERIFY(muzaiten::native::getBool(recovery.status(), "newer"));

    // Removing the corrupt manifest and invoking explicit retry recovers cleanly.
    std::error_code ec;
    fs::remove(manifestPath, ec);
    NT_VERIFY(!ec);
    recovery.retry();
    NT_VERIFY(nt::waitFor([&] { return muzaiten::native::getBool(recovery.status(), "current"); }, 15000));
    NT_VERIFY(muzaiten::native::getString(recovery.status(), "error").empty());
}

// A copy that took long is not followed by another one right after the next
// change. An explicit retry does not wait.
void RecoveryDirectoryTest::pausesAfterSlowCopy()
{
    using namespace muzaiten::musicdata;

    const auto area = m_root / "slow-copy";
    NT_VERIFY(mkpath(area));

    RecoveryFolder recovery(*m_owner, m_profile);
    int copies = 0;
    bool wasBusy = false;
    auto changedConn = recovery.changed.connectScoped([&] {
        const bool busy = muzaiten::native::getBool(recovery.status(), "busy");
        // Holding the event loop delays the reply of the first copy.
        if (busy && !wasBusy && ++copies == 1) std::this_thread::sleep_for(std::chrono::milliseconds(1300));
        wasBusy = busy;
    });
    const auto chosen = recovery.choose(area.string());
    NT_VERIFY2(chosen.empty(), chosen);
    NT_VERIFY(nt::waitFor([&] { return muzaiten::native::getBool(recovery.status(), "current"); }, 15000));
    NT_COMPARE(copies, 1);

    auto body = object();
    setMember(body, "id", stringValue(TypeId::mint("recording").format()));
    setMember(body, "title", stringValue("Added after a slow copy"));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
    std::optional<CoreResult<CoreCommandOutcome>> done;
    auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{"slow-copy-1", std::move(batch), {}},
        [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
    NT_VERIFY(req.has_value());
    NT_VERIFY(nt::waitFor([&] { return done.has_value(); }, 10000));
    NT_VERIFY(done->has_value());
    NT_WAIT(4000);
    NT_COMPARE(copies, 1);
    NT_VERIFY(muzaiten::native::getBool(recovery.status(), "newer"));

    recovery.retry();
    NT_VERIFY(nt::waitFor([&] { return muzaiten::native::getBool(recovery.status(), "current"); }, 15000));
    NT_COMPARE(copies, 2);
}

// Rolling over a 16-segment chain must succeed via content-addressed scratch
// storage under XDG_CACHE_HOME without leaving stray scratch files behind.
void RecoveryDirectoryTest::rollsOverSixteenSegmentsAndCleansScratch()
{
    namespace fs = std::filesystem;
    using namespace muzaiten::musicdata;

    const auto area = m_root / "rollover-16";
    NT_VERIFY(mkpath(area));
    const fs::path folder = area / "recovery";
    NT_COMPARE(::mkdir(folder.c_str(), 0700), 0);

    for (int i = 0; i < 17; ++i) {
        auto body = object();
        setMember(body, "id", stringValue(TypeId::mint("recording").format()));
        setMember(body, "title", stringValue("Rollover track " + std::to_string(i)));
        AdmitCatalogue batch;
        batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
        std::optional<CoreResult<CoreCommandOutcome>> committed;
        auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{
            "rollover-16-" + std::to_string(i), std::move(batch), {}
        }, [&](CoreResult<CoreCommandOutcome> reply) { committed = std::move(reply); });
        NT_VERIFY2(req.has_value(), req ? "" : req.error().detail);
        NT_VERIFY(nt::waitFor([&] { return committed.has_value(); }, 10000));
        NT_VERIFY2(committed->has_value(), *committed ? "" : committed->error().detail);

        std::optional<CoreResult<CheckpointOutcome>> done;
        auto cp = checkpoint(*m_owner, m_owner->aliveToken(), folder, CheckpointMode::Rollover,
            [&](CoreResult<CheckpointOutcome> reply) { done = std::move(reply); });
        NT_VERIFY2(cp.has_value(), cp ? "" : cp.error().detail);
        NT_VERIFY(nt::waitFor([&] { return done.has_value(); }, 20000));
        NT_VERIFY2(done->has_value(), *done ? "" : done->error().detail);
        if (i == 16) {
            NT_COMPARE((*done)->manifest.segments.size(), std::size_t{1});
        }
    }

    const fs::path scratchDir = m_root / "XDG_CACHE_HOME" / "muzaiten" / "checkpoint-scratch";
    NT_VERIFY(fs::is_directory(scratchDir));
    int remaining = 0;
    for (const auto &entry : fs::directory_iterator(scratchDir)) {
        (void)entry;
        ++remaining;
    }
    NT_COMPARE(remaining, 0);

    const auto scan = discoverCheckpoints(folder);
    NT_VERIFY2(scan.has_value(), scan ? "" : scan.error().detail);
    NT_COMPARE(scan->lineages.size(), std::size_t{1});
    NT_COMPARE(scan->lineages.front().current, CheckpointRecoveryLineage::Current::Verified);
}

// A player that is killed during a copy must not leave its scratch file in the
// cache, and a file that such a player left there is removed.
void RecoveryDirectoryTest::keepsNoNamedScratchWhileCopying()
{
    namespace fs = std::filesystem;
    const auto folder = m_root / "scratch-names";
    NT_COMPARE(::mkdir(folder.c_str(), 0700), 0);
    const fs::path scratchDir = m_root / "XDG_CACHE_HOME" / "muzaiten" / "checkpoint-scratch";
    const auto left = scratchDir / "scratch-abcdef";
    const auto unrelated = scratchDir / "notes";
    for (const auto &file : {left, unrelated}) {
        NT_VERIFY(writeFileBytes(file.string(), "left behind"));
        fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours(1));
    }

    std::vector<std::string> during;
    std::optional<CoreResult<CheckpointOutcome>> done;
    auto cp = checkpoint(*m_owner, m_owner->aliveToken(), folder, CheckpointMode::Advance,
        [&](CoreResult<CheckpointOutcome> reply) { done = std::move(reply); }, {},
        [&](CheckpointPhase phase) {
            if (phase != CheckpointPhase::BeforeSegment) return;
            for (const auto &entry : fs::directory_iterator(scratchDir))
                during.push_back(entry.path().filename().string());
        });
    NT_VERIFY2(cp.has_value(), cp ? "" : cp.error().detail);
    NT_VERIFY(nt::waitFor([&] { return done.has_value(); }, 20000));
    NT_VERIFY2(done->has_value(), *done ? "" : done->error().detail);
    NT_COMPARE(during.size(), std::size_t{1});
    NT_COMPARE(during.front(), std::string("notes"));
    fs::remove(unrelated);
}

// Companion UI configuration snapshots round-trip config, layouts, skins and
// umber workspace state with private 0700/0600 permissions, deterministic
// manifest digests, stale-file cleanup and live checkpoint publication.
void RecoveryDirectoryTest::uiConfigSnapshotRoundTripAndStaleCleanup()
{
    const auto area = m_root / "ui-config-roundtrip";
    NT_VERIFY(mkpath(area));

    const auto source = makeTestProfile(area / "source");
    const auto target = makeTestProfile(area / "target");
    const std::string recoveryDir = (area / "recovery").string();
    NT_COMPARE(::mkdir(recoveryDir.c_str(), 0700U), 0);

    const std::string confBytes = "[ui]\ntheme=dark\n";
    const std::string layoutBytes("layout-v1\0binary-safe\n", 22);
    const std::string jsonLayoutBytes = "{\"pane\":\"tracks\"}\n";
    const std::string skinBytes = "accent=#ff8800\n";
    const std::string workspaceBytes = "{\"split\":0.42}\n";

    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", confBytes, 0644U));
    NT_VERIFY(writeFileBytes(source.config + "/layouts/mine.layout", layoutBytes, 0644U));
    NT_VERIFY(writeFileBytes(source.config + "/layouts/extra.json", jsonLayoutBytes, 0644U));
    NT_VERIFY(writeFileBytes(source.config + "/layouts/ignored.txt", "skip", 0644U));
    NT_VERIFY(writeFileBytes(source.config + "/skins/custom.skin", skinBytes, 0644U));
    NT_VERIFY(writeFileBytes(source.config + "/skins/readme.md", "skip", 0644U));
    NT_VERIFY(writeFileBytes(source.state + "/umber/workspace.state", workspaceBytes, 0600U));

    std::string err;
    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir, &err), err);
    NT_VERIFY(err.empty());

    const std::string uiRoot = recoveryDir + "/ui-config";
    for (const auto &dirPath : {uiRoot, uiRoot + "/config", uiRoot + "/config/layouts",
                                uiRoot + "/config/skins", uiRoot + "/state", uiRoot + "/state/umber"}) {
        NT_VERIFY2(hasExactMode(dirPath, 0700U, true), dirPath);
    }

    const std::string manifestPath = uiRoot + "/manifest.json";
    const std::vector<std::string> expectedRel{
        "config/layouts/extra.json",
        "config/layouts/mine.layout",
        "config/muzaiten.conf",
        "config/skins/custom.skin",
        "state/umber/workspace.state",
    };
    const std::vector<std::string> expectedPayload{jsonLayoutBytes, layoutBytes, confBytes, skinBytes, workspaceBytes};

    NT_VERIFY(hasExactMode(manifestPath, 0600U, false));
    for (const auto &rel : expectedRel) {
        NT_VERIFY2(hasExactMode(uiRoot + "/" + rel, 0600U, false), rel);
    }
    NT_VERIFY(!nt::fileExists(uiRoot + "/config/layouts/ignored.txt"));
    NT_VERIFY(!nt::fileExists(uiRoot + "/config/skins/readme.md"));

    const auto manifestOpt = muzaiten::native::parseJsonObject(readFileBytesStr(manifestPath));
    NT_VERIFY(manifestOpt.has_value());
    NT_COMPARE(muzaiten::native::getString(*manifestOpt, "schema"), std::string("muzaiten-ui-config-snapshot/1"));
    const auto files = muzaiten::native::getArrayOrEmpty(*manifestOpt, "files");
    NT_COMPARE(files.size(), expectedRel.size());
    for (std::size_t i = 0; i < expectedRel.size(); ++i) {
        const Json &item = files.at(i);
        NT_COMPARE(muzaiten::native::getString(item, "rel"), expectedRel.at(i));
        NT_COMPARE(muzaiten::native::getInt64(item, "size", -1), static_cast<std::int64_t>(expectedPayload.at(i).size()));
        NT_COMPARE(muzaiten::native::getString(item, "sha256"), nt::sha256Hex(expectedPayload.at(i)));
    }

    NT_VERIFY2(RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, target, &err), err);
    NT_VERIFY(err.empty());

    NT_COMPARE(readFileBytesStr(target.config + "/muzaiten.conf"), confBytes);
    NT_COMPARE(readFileBytesStr(target.config + "/layouts/mine.layout"), layoutBytes);
    NT_COMPARE(readFileBytesStr(target.config + "/layouts/extra.json"), jsonLayoutBytes);
    NT_COMPARE(readFileBytesStr(target.config + "/skins/custom.skin"), skinBytes);
    NT_COMPARE(readFileBytesStr(target.state + "/umber/workspace.state"), workspaceBytes);
    for (const auto &restoredDir : {target.config, target.config + "/layouts", target.config + "/skins",
                                    target.state, target.state + "/umber"}) {
        NT_VERIFY2(hasExactMode(restoredDir, 0700U, true), restoredDir);
    }
    for (const auto &restoredFile : {target.config + "/muzaiten.conf", target.config + "/layouts/mine.layout",
                                     target.config + "/layouts/extra.json", target.config + "/skins/custom.skin",
                                     target.state + "/umber/workspace.state"}) {
        NT_VERIFY2(hasExactMode(restoredFile, 0600U, false), restoredFile);
    }

    // Removing files from the source profile prunes stale snapshot files and empty directories.
    const std::string updatedConf = "[ui]\ntheme=light\n";
    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(source.config + "/layouts/extra.json", ec) && !ec);
    NT_VERIFY(std::filesystem::remove(source.config + "/skins/custom.skin", ec) && !ec);
    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", updatedConf, 0644U));
    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir, &err), err);

    NT_VERIFY(!nt::fileExists(uiRoot + "/config/layouts/extra.json"));
    NT_VERIFY(!nt::fileExists(uiRoot + "/config/skins/custom.skin"));
    NT_VERIFY(!nt::fileExists(uiRoot + "/config/skins"));
    const auto prunedManifest = muzaiten::native::parseJsonObject(readFileBytesStr(manifestPath));
    NT_VERIFY(prunedManifest.has_value());
    const auto prunedFiles = muzaiten::native::getArrayOrEmpty(*prunedManifest, "files");
    NT_COMPARE(prunedFiles.size(), std::size_t{3});
    NT_COMPARE(muzaiten::native::getString(prunedFiles.at(0), "rel"), std::string("config/layouts/mine.layout"));
    NT_COMPARE(muzaiten::native::getString(prunedFiles.at(1), "rel"), std::string("config/muzaiten.conf"));
    NT_COMPARE(muzaiten::native::getString(prunedFiles.at(1), "sha256"), nt::sha256Hex(updatedConf));
    NT_COMPARE(muzaiten::native::getString(prunedFiles.at(2), "rel"), std::string("state/umber/workspace.state"));

    // A live verified checkpoint run also publishes the companion ui-config snapshot.
    const std::string liveLayout = m_profile.config + "/layouts/live.layout";
    const std::string livePayload = "live-checkpoint-layout";
    NT_VERIFY(writeFileBytes(liveLayout, livePayload, 0600U));
    const auto cleanupLive = nt::makeScopeGuard([&] {
        std::error_code rmEc;
        std::filesystem::remove_all(m_profile.config, rmEc);
    });

    const std::string liveParent = (area / "live-parent").string();
    NT_VERIFY(mkpath(liveParent));
    RecoveryFolder recovery(*m_owner, m_profile);
    const std::string chosen = recovery.choose(liveParent);
    NT_VERIFY2(chosen.empty(), chosen);
    NT_VERIFY(nt::waitFor([&] { return muzaiten::native::getBool(recovery.status(), "current"); }, 15000));

    const std::string liveManifestPath = child(liveParent) + "/ui-config/manifest.json";
    NT_VERIFY(hasExactMode(liveManifestPath, 0600U, false));
    const auto liveManifest = muzaiten::native::parseJsonObject(readFileBytesStr(liveManifestPath));
    NT_VERIFY(liveManifest.has_value());
    const auto liveFiles = muzaiten::native::getArrayOrEmpty(*liveManifest, "files");
    NT_COMPARE(liveFiles.size(), std::size_t{1});
    NT_COMPARE(muzaiten::native::getString(liveFiles.at(0), "rel"), std::string("config/layouts/live.layout"));
    NT_COMPARE(muzaiten::native::getString(liveFiles.at(0), "sha256"), nt::sha256Hex(livePayload));
}

// A snapshot follows every checkpoint on the runtime thread, so a file that
// already holds the current settings is not written and synced again.
void RecoveryDirectoryTest::uiConfigWritesOnlyChangedFiles()
{
    const auto area = m_root / "ui-config-unchanged";
    NT_VERIFY(mkpath(area));
    const auto source = makeTestProfile(area / "source");
    const std::string recoveryDir = (area / "recovery").string();
    NT_COMPARE(::mkdir(recoveryDir.c_str(), 0700U), 0);
    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", "first\n"));
    NT_VERIFY(writeFileBytes(source.config + "/layouts/mine.layout", "layout\n"));

    const std::string uiRoot = recoveryDir + "/ui-config";
    const auto inodeOf = [](const std::string &path) {
        struct stat st {};
        return ::lstat(path.c_str(), &st) == 0 ? st.st_ino : ino_t{0};
    };
    const std::vector<std::string> files{uiRoot + "/config/muzaiten.conf", uiRoot + "/config/layouts/mine.layout",
        uiRoot + "/manifest.json"};
    // An open descriptor keeps each inode number in use after a replacement.
    const auto snapshot = [&] {
        std::string err;
        NT_VERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir, &err), err);
        std::vector<ino_t> inodes;
        for (const auto &file : files) {
            NT_VERIFY(::open(file.c_str(), O_RDONLY | O_CLOEXEC) >= 0);
            inodes.push_back(inodeOf(file));
        }
        return inodes;
    };
    const auto first = snapshot();
    NT_VERIFY(first == snapshot());

    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", "second\n"));
    const auto changed = snapshot();
    NT_VERIFY(changed.at(0) != first.at(0));
    NT_COMPARE(changed.at(1), first.at(1));
    NT_VERIFY(changed.at(2) != first.at(2));
    NT_COMPARE(readFileBytesStr(files.at(0)), std::string("second\n"));
}

// Tampering with any snapshot file or manifest entry must fail verification
// cleanly before any target destination file is overwritten.
void RecoveryDirectoryTest::uiConfigRestoreDetectsCorruptionWithoutOverwriting()
{
    const auto area = m_root / "ui-config-corrupt";
    NT_VERIFY(mkpath(area));

    const auto source = makeTestProfile(area / "source");
    const auto target = makeTestProfile(area / "target");
    const std::string recoveryDir = (area / "recovery").string();
    NT_COMPARE(::mkdir(recoveryDir.c_str(), 0700U), 0);

    const std::string skinBytes = "accent=#112233\n";
    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", "fresh-conf\n"));
    NT_VERIFY(writeFileBytes(source.config + "/layouts/mine.layout", "fresh-layout\n"));
    NT_VERIFY(writeFileBytes(source.config + "/skins/custom.skin", skinBytes));
    NT_VERIFY(writeFileBytes(source.state + "/umber/workspace.state", "fresh-state\n"));

    std::string err;
    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir, &err), err);

    const std::string sentinelConf = "sentinel-conf\n";
    const std::string sentinelState = "sentinel-state\n";
    NT_VERIFY(writeFileBytes(target.config + "/muzaiten.conf", sentinelConf));
    NT_VERIFY(writeFileBytes(target.state + "/umber/workspace.state", sentinelState));

    const std::string snapshotSkin = recoveryDir + "/ui-config/config/skins/custom.skin";
    std::string tampered = skinBytes;
    tampered[0] = 'X';
    NT_VERIFY(writeFileBytes(snapshotSkin, tampered, 0600U));

    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, target, &err));
    NT_VERIFY2(err.contains("checksum"), err);
    NT_COMPARE(readFileBytesStr(target.config + "/muzaiten.conf"), sentinelConf);
    NT_COMPARE(readFileBytesStr(target.state + "/umber/workspace.state"), sentinelState);
    NT_VERIFY(!nt::fileExists(target.config + "/layouts/mine.layout"));
    NT_VERIFY(!nt::fileExists(target.config + "/skins/custom.skin"));

    // Restore valid skin bytes and test unsupported manifest schema and duplicate entries.
    NT_VERIFY(writeFileBytes(snapshotSkin, skinBytes, 0600U));
    const std::string manifestPath = recoveryDir + "/ui-config/manifest.json";
    const std::string originalManifest = readFileBytesStr(manifestPath);
    const auto parsedOrig = muzaiten::native::parseJsonObject(originalManifest);
    NT_VERIFY(parsedOrig.has_value());

    Json badSchema = *parsedOrig;
    badSchema["schema"] = "muzaiten-ui-config-snapshot/99";
    NT_VERIFY(writeFileBytes(manifestPath, muzaiten::native::dumpJson(badSchema, 4), 0600U));
    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, target, &err));
    NT_VERIFY2(err.contains("schema"), err);
    NT_COMPARE(readFileBytesStr(target.config + "/muzaiten.conf"), sentinelConf);

    Json duplicate = *parsedOrig;
    Json dupFiles = duplicate["files"];
    dupFiles.push_back(dupFiles.asArray().front());
    duplicate["files"] = std::move(dupFiles);
    NT_VERIFY(writeFileBytes(manifestPath, muzaiten::native::dumpJson(duplicate, 4), 0600U));
    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, target, &err));
    NT_VERIFY2(err.contains("Duplicate"), err);
    NT_COMPARE(readFileBytesStr(target.config + "/muzaiten.conf"), sentinelConf);
}

// Symlinks, path traversal components, non-regular entries and oversized files
// are rejected on both export and restore without modifying destinations.
void RecoveryDirectoryTest::uiConfigRejectsSymlinksTraversalAndNonRegular()
{
    const auto area = m_root / "ui-config-unsafe";
    NT_VERIFY(mkpath(area));

    const std::string outsideDir = (area / "outside").string();
    const std::string outsideFile = outsideDir + "/secret.txt";
    const std::string outsideBytes = "outside-secret";
    NT_VERIFY(writeFileBytes(outsideFile, outsideBytes, 0600U));

    const std::string recoveryDir = (area / "recovery").string();
    NT_COMPARE(::mkdir(recoveryDir.c_str(), 0700U), 0);
    NT_VERIFY(mkpath(area / "sub"));

    std::string err;

    // 1. Export traversal checks.
    const auto cleanSource = makeTestProfile(area / "clean-source");
    NT_VERIFY(writeFileBytes(cleanSource.config + "/muzaiten.conf", "ok=1\n"));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(cleanSource, (area / "sub/../recovery").string(), &err));
    NT_VERIFY(!err.empty());

    AppPaths::Profile traversalSource = cleanSource;
    traversalSource.config = (area / "sub/../clean-source/config").string();
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(traversalSource, recoveryDir, &err));
    NT_VERIFY(!err.empty());

    // 2. Export symlinked muzaiten.conf.
    const auto symConf = makeTestProfile(area / "sym-conf");
    NT_VERIFY(mkpath(symConf.config));
    NT_VERIFY(makeLink(outsideFile, symConf.config + "/muzaiten.conf"));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(symConf, recoveryDir, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);

    // 3. Export symlinked layouts directory.
    const auto symLayoutsDir = makeTestProfile(area / "sym-layouts-dir");
    NT_VERIFY(mkpath(symLayoutsDir.config));
    NT_VERIFY(makeLink(outsideDir, symLayoutsDir.config + "/layouts"));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(symLayoutsDir, recoveryDir, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);

    // 4. Export symlinked layout file.
    const auto symLayoutFile = makeTestProfile(area / "sym-layout-file");
    NT_VERIFY(mkpath(symLayoutFile.config + "/layouts"));
    NT_VERIFY(makeLink(outsideFile, symLayoutFile.config + "/layouts/evil.layout"));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(symLayoutFile, recoveryDir, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);

    // 5. Export non-regular entry (directory with .skin suffix).
    const auto dirSkin = makeTestProfile(area / "dir-skin");
    NT_VERIFY(mkpath(dirSkin.config + "/skins/folder.skin"));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(dirSkin, recoveryDir, &err));
    NT_VERIFY2(err.contains("non-regular"), err);

    // 6. Export symlinked umber/workspace.state.
    const auto symState = makeTestProfile(area / "sym-state");
    NT_VERIFY(mkpath(symState.state + "/umber"));
    NT_VERIFY(makeLink(outsideFile, symState.state + "/umber/workspace.state"));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(symState, recoveryDir, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);

    // 7. Export file exceeding the 1 MiB per-file limit.
    const auto hugeSource = makeTestProfile(area / "huge-source");
    NT_VERIFY(writeFileBytes(hugeSource.config + "/layouts/huge.layout", std::string(1024 * 1024 + 1, 'a')));
    NT_VERIFY(!RecoveryFolder::snapshotUiConfig(hugeSource, recoveryDir, &err));
    NT_VERIFY2(err.contains("maximum"), err);

    // Seed a valid snapshot for restore-side rejection checks.
    NT_VERIFY(writeFileBytes(cleanSource.state + "/umber/workspace.state", "ws=1\n"));
    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(cleanSource, recoveryDir, &err), err);

    // 8. Restore rejects traversal paths in manifest.json.
    const std::string manifestPath = recoveryDir + "/ui-config/manifest.json";
    const std::string validManifest = readFileBytesStr(manifestPath);
    for (const std::string &badRel : {std::string("../escape.conf"), std::string("config/layouts/../skins/a.skin"), std::string("/etc/passwd")}) {
        const Json badManifest = Json::object({
            {"schema", "muzaiten-ui-config-snapshot/1"},
            {"files", Json::array({Json::object({
                {"rel", badRel},
                {"size", 4},
                {"sha256", nt::sha256Hex("test")},
            })})},
        });
        NT_VERIFY(writeFileBytes(manifestPath, muzaiten::native::dumpJson(badManifest, 4), 0600U));
        const auto unusedTarget = makeTestProfile(area / "unused-target");
        NT_VERIFY2(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, unusedTarget, &err), badRel);
        NT_VERIFY2(err.contains("disallowed"), err);
    }
    NT_VERIFY(writeFileBytes(manifestPath, validManifest, 0600U));

    // 9. Restore rejects a symlink planted inside ui-config/.
    const std::string snapConf = recoveryDir + "/ui-config/config/muzaiten.conf";
    const std::string savedSnapConf = readFileBytesStr(snapConf);
    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(snapConf, ec) && !ec);
    NT_VERIFY(makeLink(outsideFile, snapConf));
    const auto symSnapTarget = makeTestProfile(area / "sym-snap-target");
    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, symSnapTarget, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);
    NT_VERIFY(std::filesystem::remove(snapConf, ec) && !ec);
    NT_VERIFY(writeFileBytes(snapConf, savedSnapConf, 0600U));

    // 10. Restore rejects a symlinked target subdirectory before overwriting earlier files.
    const auto linkedTargetDir = makeTestProfile(area / "linked-target-dir");
    const std::string keepMe = "keep-me\n";
    NT_VERIFY(writeFileBytes(linkedTargetDir.config + "/muzaiten.conf", keepMe));
    NT_VERIFY(mkpath(linkedTargetDir.state));
    NT_VERIFY(makeLink(outsideDir, linkedTargetDir.state + "/umber"));
    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, linkedTargetDir, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);
    NT_COMPARE(readFileBytesStr(linkedTargetDir.config + "/muzaiten.conf"), keepMe);
    NT_VERIFY(!nt::fileExists(outsideDir + "/workspace.state"));

    // 11. Restore rejects a symlinked target file without modifying its link target.
    const auto linkedTargetFile = makeTestProfile(area / "linked-target-file");
    NT_VERIFY(mkpath(linkedTargetFile.config));
    NT_VERIFY(makeLink(outsideFile, linkedTargetFile.config + "/muzaiten.conf"));
    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, linkedTargetFile, &err));
    NT_VERIFY2(err.contains("symbolic link"), err);
    NT_COMPARE(readFileBytesStr(outsideFile), outsideBytes);
}

// Absent or empty UI configuration directories produce a valid empty manifest
// and restore cleanly as a no-op.
void RecoveryDirectoryTest::uiConfigEmptyAndAbsentDirectoriesSucceed()
{
    const auto area = m_root / "ui-config-empty";
    NT_VERIFY(mkpath(area));

    std::string err;

    // Absent config and state directories.
    const auto absentSource = makeTestProfile(area / "absent-source");
    const auto absentTarget = makeTestProfile(area / "absent-target");
    const std::string recoveryA = (area / "recovery-absent").string();
    NT_COMPARE(::mkdir(recoveryA.c_str(), 0700U), 0);

    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(absentSource, recoveryA, &err), err);
    NT_VERIFY(err.empty());
    const std::string manifestA = recoveryA + "/ui-config/manifest.json";
    NT_VERIFY(hasExactMode(recoveryA + "/ui-config", 0700U, true));
    NT_VERIFY(hasExactMode(manifestA, 0600U, false));
    const auto objA = muzaiten::native::parseJsonObject(readFileBytesStr(manifestA));
    NT_VERIFY(objA.has_value());
    NT_COMPARE(muzaiten::native::getString(*objA, "schema"), std::string("muzaiten-ui-config-snapshot/1"));
    NT_VERIFY(objA->contains("files") && (*objA)["files"].is_array());
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(*objA, "files").size(), std::size_t{0});
    NT_VERIFY2(RecoveryFolder::restoreUiConfigSnapshot(recoveryA, absentTarget, &err), err);
    NT_VERIFY(err.empty());

    // Existing but empty layouts, skins and umber directories.
    const auto emptySource = makeTestProfile(area / "empty-source");
    const auto emptyTarget = makeTestProfile(area / "empty-target");
    NT_VERIFY(mkpath(emptySource.config + "/layouts"));
    NT_VERIFY(mkpath(emptySource.config + "/skins"));
    NT_VERIFY(mkpath(emptySource.state + "/umber"));
    const std::string recoveryB = (area / "recovery-empty").string();
    NT_COMPARE(::mkdir(recoveryB.c_str(), 0700U), 0);

    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(emptySource, recoveryB, &err), err);
    NT_VERIFY(err.empty());
    const auto objB = muzaiten::native::parseJsonObject(readFileBytesStr(recoveryB + "/ui-config/manifest.json"));
    NT_VERIFY(objB.has_value());
    NT_COMPARE(muzaiten::native::getString(*objB, "schema"), std::string("muzaiten-ui-config-snapshot/1"));
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(*objB, "files").size(), std::size_t{0});
    NT_VERIFY2(RecoveryFolder::restoreUiConfigSnapshot(recoveryB, emptyTarget, &err), err);
    NT_VERIFY(err.empty());
}

// A player that ends between the publication of a file and its private mode
// must not keep every later snapshot from being made.
void RecoveryDirectoryTest::uiConfigReplacesInterruptedFiles()
{
    const auto area = m_root / "ui-config-interrupted";
    NT_VERIFY(mkpath(area));
    const auto source = makeTestProfile(area / "source");
    const std::string recoveryDir = (area / "recovery").string();
    NT_COMPARE(::mkdir(recoveryDir.c_str(), 0700U), 0);
    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", "first\n"));
    std::string err;
    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir, &err), err);

    const std::string published = recoveryDir + "/ui-config/config/muzaiten.conf";
    const std::string partial = recoveryDir + "/ui-config/config/muzaiten.conf.XXXX.tmp";
    NT_COMPARE(::chmod(published.c_str(), 0644), 0);
    NT_VERIFY(writeFileBytes(partial, "fir", 0644U));
    NT_VERIFY(writeFileBytes(source.config + "/muzaiten.conf", "second\n"));
    NT_VERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir, &err), err);
    NT_COMPARE(readFileBytesStr(published), std::string("second\n"));
    NT_VERIFY(hasExactMode(published, 0600U, false));
    NT_VERIFY(!std::filesystem::exists(partial));

    // A restore still refuses files that others could have changed.
    NT_COMPARE(::chmod(published.c_str(), 0644), 0);
    NT_VERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir, makeTestProfile(area / "target"), &err));
}

// Isolated profile containment validates config/layouts, config/skins,
// state/umber, state/umber/workspace.state, cache/artwork-files and cache/umber
// and rejects symlink escapes out of the state root.
void RecoveryDirectoryTest::storeGenerationContainedProfileValidatesUiAndUmberPaths()
{
    const auto area = m_root / "store-generation-containment";
    const std::string isoRoot = (area / "isolated").string();
    const std::string outside = (area / "outside").string();
    const std::string outsideFile = outside + "/escaped-file";
    NT_VERIFY(mkpath(isoRoot + "/data"));
    NT_VERIFY(mkpath(isoRoot + "/state/umber"));
    NT_VERIFY(mkpath(isoRoot + "/cache/artwork-files"));
    NT_VERIFY(mkpath(isoRoot + "/cache/umber"));
    NT_VERIFY(mkpath(isoRoot + "/config/layouts"));
    NT_VERIFY(mkpath(isoRoot + "/config/skins"));
    NT_VERIFY(writeFileBytes(isoRoot + "/state/umber/workspace.state", "ok\n"));
    NT_VERIFY(writeFileBytes(outsideFile, "escape\n"));

    nt::ScopedEnv envStateRoot("MUZAITEN_STATE_ROOT", isoRoot);
    auto envGeneration = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");
    auto envDevState = nt::ScopedEnv::unset("MUZAITEN_DEV_STATE");
    auto envDataDir = nt::ScopedEnv::unset("MUZAITEN_DATA_DIR");
    auto envStateDir = nt::ScopedEnv::unset("MUZAITEN_STATE_DIR");
    auto envCacheDir = nt::ScopedEnv::unset("MUZAITEN_CACHE_DIR");
    auto envConfigDir = nt::ScopedEnv::unset("MUZAITEN_CONFIG_DIR");

    // All real contained paths validate cleanly.
    StoreGeneration::select().checkIsolatedProfile();

    struct EscapeCase {
        std::string relPath;
        bool isFile;
    };
    const EscapeCase cases[] = {
        {"config/layouts", false},
        {"config/skins", false},
        {"state/umber", false},
        {"state/umber/workspace.state", true},
        {"cache/artwork-files", false},
        {"cache/umber", false},
    };
    for (const auto &item : cases) {
        const std::string fullPath = isoRoot + "/" + item.relPath;
        std::error_code ec;
        if (item.isFile) {
            NT_VERIFY(std::filesystem::remove(fullPath, ec) && !ec);
            NT_VERIFY(makeLink(outsideFile, fullPath));
        } else {
            (void)std::filesystem::remove_all(fullPath, ec);
            NT_VERIFY(!ec);
            NT_VERIFY(makeLink(outside, fullPath));
        }

        bool refused = false;
        try {
            StoreGeneration::select().checkIsolatedProfile();
        } catch (const StoreGeneration::Refusal &) {
            refused = true;
        }
        NT_VERIFY2(refused, item.relPath);

        NT_VERIFY(std::filesystem::remove(fullPath, ec) && !ec);
        if (item.isFile) {
            NT_VERIFY(writeFileBytes(fullPath, "ok\n"));
        } else {
            NT_VERIFY(mkpath(fullPath));
            if (item.relPath == "state/umber") {
                NT_VERIFY(writeFileBytes(isoRoot + "/state/umber/workspace.state", "ok\n"));
            }
        }
    }

    StoreGeneration::select().checkIsolatedProfile();
}

NT_MAIN(RecoveryDirectoryTest)
