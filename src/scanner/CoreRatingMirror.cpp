#include "scanner/CoreRatingMirror.h"
#include "domain/CoreStore.h"

#include "core/ScanReadWitness.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::scanner {
namespace {

using namespace domain;

auto refuse(CoreErrorCode code, std::string detail)
{
    return std::unexpected(CoreRatingStageError(CoreError{code, std::move(detail)}));
}

std::string toLowerHex(std::string_view bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char ch : bytes) {
        const auto u = static_cast<unsigned char>(ch);
        out.push_back(kHex[u >> 4]);
        out.push_back(kHex[u & 0x0fu]);
    }
    return out;
}

bool sourceStillSelected(const RatingMirrorClaim &claim)
{
    struct stat info {};
    return lstat(claim.path.c_str(), &info) == 0 && info.st_nlink == 1
        && scanWitnessMatchesPersisted(claim.witness, scanReadWitness(info));
}

struct Work {
    RatingMirrorClaim claim;
    MetadataBlob::FullMetadata archive;
    std::string rootPath;
};

CoreResult<Work> readWork(const CorePath &path, std::int64_t intent, std::string_view attempt)
{
    auto reader = CoreStore::open(path);
    if (!reader) return std::unexpected(reader.error());
    auto claim = reader->ratingMirrorClaim(intent, attempt);
    if (!claim) return std::unexpected(claim.error());
    auto capture = reader->currentFileCapture(claim->file);
    if (!capture) return std::unexpected(capture.error());
    if (!*capture || (*capture)->version != claim->version || (*capture)->evidence != claim->evidence
        || !scanWitnessMatchesPersisted((*capture)->witness, claim->witness))
        return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Rating claim lost its capture"});
    auto placement = reader->ratingIntentPlacement(intent);
    if (!placement) return std::unexpected(placement.error());
    std::string rootPath = *placement ? std::move((*placement)->first) : std::string{};
    const auto &bytes = (*capture)->archive;
    auto archive = MetadataBlob::decodeChecked(std::span<const std::uint8_t>(bytes.data(), bytes.size()),
        (*capture)->archiveSize, 256 * 1024);
    if (!archive)
        return std::unexpected(CoreError{CoreErrorCode::Storage, "Invalid rating claim archive"});
    return Work{std::move(*claim), std::move(*archive), std::move(rootPath)};
}

}

std::expected<CoreRatingStage, CoreRatingStageError> prepareCoreRatingMirror(
    const CorePath &path, std::int64_t intent, std::string_view attempt, const std::string &privateStageRoot)
{
    auto work = readWork(path, intent, attempt);
    if (!work) return std::unexpected(CoreRatingStageError(std::move(work.error())));
    struct stat selected {};
    const auto liveWitness = lstat(work->claim.path.c_str(), &selected) == 0 ? scanReadWitness(selected) : std::nullopt;
    if (!liveWitness || !scanWitnessMatchesPersisted(work->claim.witness, *liveWitness))
        return refuse(CoreErrorCode::StaleRevision, "Rating source changed");
    if (selected.st_nlink != 1)
        return refuse(CoreErrorCode::UnsafePath, "Rating source has multiple hard links");
    auto source = captureRatingMirrorSource(work->claim.path, *liveWitness, work->archive);
    if (!source) return std::unexpected(CoreRatingStageError(std::move(source.error())));
    if (work->claim.capturedContent && toLowerHex(source->file().bytes.whole) != work->claim.capturedContent)
        return refuse(CoreErrorCode::StaleRevision, "Rating source differs from its captured content proof");
    struct stat info {};
    if (privateStageRoot.empty() || privateStageRoot.front() != '/'
        || privateStageRoot.find('\0') != std::string::npos
        || ::lstat(privateStageRoot.c_str(), &info) != 0
        || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077))
        return refuse(CoreErrorCode::UnsafePath, "Rating stages require an owned private directory");
    std::string stagePattern = privateStageRoot;
    if (!stagePattern.ends_with('/')) {
        stagePattern.push_back('/');
    }
    stagePattern += "rating-XXXXXX";
    if (::mkdtemp(stagePattern.data()) == nullptr) {
        return refuse(CoreErrorCode::Storage, "Cannot create a rating stage directory");
    }
    auto directory = std::make_unique<CoreRatingStage::StagingDirectory>(
        std::filesystem::path(stagePattern));
    const std::string claimFileName = std::filesystem::path(work->claim.path).filename().string();
    const std::size_t dot = claimFileName.rfind('.');
    const std::string suffix = (dot != std::string::npos) ? claimFileName.substr(dot + 1) : std::string{};
    const std::string output = (directory->path / ("audio." + suffix)).string();
    FileRatingEdit edit = ClearFileRating{};
    if (work->claim.correction) edit = RestoreFileRating{*work->claim.correction};
    else if (work->claim.score) edit = SetFileRating{static_cast<int>(*work->claim.score)};
    auto prepared = prepareRatingMirror(*source, edit, output);
    if (!prepared) return std::unexpected(CoreRatingStageError(std::move(prepared.error())));

    auto stage = CoreRatingStage(std::move(work->claim), source->file(), std::move(*prepared),
        std::move(directory), std::move(work->rootPath));
    auto current = checkCoreRatingStage(path, stage);
    if (!current) return std::unexpected(CoreRatingStageError(std::move(current.error())));
    return stage;
}

domain::CoreResult<void> checkCoreRatingStage(const domain::CorePath &path, const CoreRatingStage &stage)
{
    const auto &claim = stage.claim();
    auto reader = CoreStore::open(path);
    if (!reader) return std::unexpected(reader.error());
    auto current = reader->ratingMirrorClaim(claim.intent, claim.attempt);
    if (!current) return std::unexpected(current.error());
    const auto &output = stage.prepared().file;
    if (*current != claim || !sourceStillSelected(claim) || scanPathWitness(output.nativePath) != output.witness)
        return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Rating source, stage or claim changed"});
    return {};
}

}
