#pragma once

#include "domain/CoreTypes.h"
#include "scanner/FileRatingMirror.h"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace muzaiten::scanner {

using CoreRatingStageError = std::variant<domain::CoreError, FileRatingMirrorFailure>;

class CoreRatingStage {
public:
    struct StagingDirectory {
        std::filesystem::path path;
        explicit StagingDirectory(std::filesystem::path p) : path(std::move(p)) {}
        StagingDirectory(const StagingDirectory &) = delete;
        StagingDirectory &operator=(const StagingDirectory &) = delete;
        ~StagingDirectory()
        {
            if (!path.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
            }
        }
    };

    const domain::RatingMirrorClaim &claim() const { return authorization; }
    const VerifiedRatingFile &before() const { return original; }
    const PreparedRatingMirror &prepared() const { return staged; }
    const std::string &rootPath() const { return scanRoot; }

private:
    CoreRatingStage(domain::RatingMirrorClaim claim, VerifiedRatingFile before, PreparedRatingMirror prepared,
        std::unique_ptr<StagingDirectory> directory, std::string root)
        : authorization(std::move(claim)), original(std::move(before)), staged(std::move(prepared)),
          stagingDirectory(std::move(directory)), scanRoot(std::move(root)) {}

    domain::RatingMirrorClaim authorization;
    VerifiedRatingFile original;
    PreparedRatingMirror staged;
    std::unique_ptr<StagingDirectory> stagingDirectory;
    std::string scanRoot;

    friend std::expected<CoreRatingStage, CoreRatingStageError> prepareCoreRatingMirror(
        const domain::CorePath &, std::int64_t, std::string_view, const std::string &);
};

// Worker-thread operations. A prepared stage owns its scratch directory and
// is valid only at a cut where the claim, source and output still match.
[[nodiscard]] std::expected<CoreRatingStage, CoreRatingStageError> prepareCoreRatingMirror(
    const domain::CorePath &core, std::int64_t intent, std::string_view attempt, const std::string &privateStageRoot);
[[nodiscard]] domain::CoreResult<void> checkCoreRatingStage(const domain::CorePath &core, const CoreRatingStage &stage);

}
