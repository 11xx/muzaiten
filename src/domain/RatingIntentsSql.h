#pragma once

#include "domain/CoreGraph.h"
#include "domain/DomainCommands.h"
#include "domain/RatingIntents.h"

namespace muzaiten::domain::detail {

musicdata::Bytes encodeRatingWitness(const ScanReadWitness &witness);
std::optional<ScanReadWitness> readNativeCapture(const Query &row, int offset, ScanFileSignature signature);

void checkLocalRatingSelection(const Database &db, const RatingSelection &selected, const AliasGroup &subjects,
    const std::function<bool()> &cancelled);
std::optional<RatingSelection> selectFileRating(const Database &db, std::string_view path);
std::vector<RatingTargetDecision> keepRatingIntents(const Database &db, std::string_view act,
    const EditAnnotation &edit, const RatingSelection &selected, const AliasGroup &listeners, const AliasGroup &subjects,
    bool previousRating, std::span<const std::string> revisions, const std::function<bool()> &cancelled);
std::vector<RatingIntentStatus> readRatingIntents(const Database &db, std::string_view act, RowId after,
    unsigned limit);
RatingMirrorClaim readRatingClaim(const Database &db, RowId intent, std::string_view attempt);
void changeRatingIntent(const Database &db, const ChangeRatingIntent &change, std::string_view attempt);
std::vector<RatingReviewRow> readRatingReview(const Database &db, std::optional<RowId> before);
bool localRatingInstallation(const Database &db);

}
