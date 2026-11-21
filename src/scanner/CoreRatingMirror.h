#pragma once

#include "domain/CoreStore.h"
#include "scanner/FileRatingMirror.h"

#include <QTemporaryDir>

namespace muzaiten::scanner {

using CoreRatingStageError = std::variant<domain::CoreError, FileRatingMirrorFailure>;

class CoreRatingStage {
public:
    const domain::RatingMirrorClaim &claim() const { return authorization; }
    const VerifiedRatingFile &before() const { return original; }
    const PreparedRatingMirror &prepared() const { return staged; }

private:
    CoreRatingStage(domain::RatingMirrorClaim claim, VerifiedRatingFile before, PreparedRatingMirror prepared,
        std::unique_ptr<QTemporaryDir> directory)
        : authorization(std::move(claim)), original(std::move(before)), staged(std::move(prepared)),
          stagingDirectory(std::move(directory)) {}

    domain::RatingMirrorClaim authorization;
    VerifiedRatingFile original;
    PreparedRatingMirror staged;
    std::unique_ptr<QTemporaryDir> stagingDirectory;

    friend std::expected<CoreRatingStage, CoreRatingStageError> prepareCoreRatingMirror(
        const domain::CorePath &, std::int64_t, std::string_view, const QString &);
};

// Worker-thread operations. A prepared stage owns its scratch directory and
// is valid only at a cut where the claim, source and output still match.
[[nodiscard]] std::expected<CoreRatingStage, CoreRatingStageError> prepareCoreRatingMirror(
    const domain::CorePath &core, std::int64_t intent, std::string_view attempt, const QString &privateStageRoot);
[[nodiscard]] domain::CoreResult<void> checkCoreRatingStage(const domain::CorePath &core, const CoreRatingStage &stage);

}
