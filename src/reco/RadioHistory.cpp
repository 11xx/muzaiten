#include "reco/RadioHistory.h"

#include "musicdata/ReaderRules.h"
#include "native/Json.h"

#include <optional>
#include <utility>

namespace RadioHistory {
using namespace muzaiten::musicdata;
using muzaiten::native::Json;

namespace {

std::string text(const Value &value, std::string_view key)
{
    return std::string(textMember(value, key));
}

std::int64_t number(const Value &value, std::string_view key)
{
    const auto *item = get<std::uint64_t>(member(value, key));
    return item && std::in_range<std::int64_t>(*item) ? static_cast<std::int64_t>(*item) : 0;
}

} // namespace

CoreResult<void> visitRuntime(const HistoryStore &history, std::string_view kind,
    const std::function<void(const Json &)> &visit)
{
    return history.visitRuntimeRecords(kind, [&](std::string_view bytes) {
        auto parsed = muzaiten::native::parseJson(bytes);
        if (parsed && parsed->is_object()) {
            visit(*parsed);
        }
    });
}

CoreResult<void> visitPlays(const HistoryStore &history, const std::function<void(const Play &)> &visit)
{
    const auto native = visitRuntime(history, "play-event/1", [&](const Json &body) {
        const Json *track = muzaiten::native::getObject(body, "track");
        const auto trackField = [&](std::string_view key) -> std::string {
            return track ? muzaiten::native::getString(*track, key) : std::string{};
        };
        visit({trackField("path"), trackField("file"), trackField("recording"),
            muzaiten::native::getString(body, "outcome"),
            muzaiten::native::getString(body, "source"),
            muzaiten::native::getInt64(body, "started_at", 0),
            muzaiten::native::getInt64(body, "played_ms", 0),
            muzaiten::native::getInt64(body, "duration_ms", 0)});
    });
    if (!native) return native;
    std::optional<muzaiten::domain::CoreError> failure;
    const auto bridged = history.visitRadioEvidence("org.muzaiten.native-row/1", [&](const Value &body) {
        if (failure) return;
        const auto *value = member(body, "value");
        if (!value || textMember(*value, "table") != "play_events") return;
        const auto *columns = member(*value, "columns");
        if (!columns) return;
        const auto listen = history.find(textMember(body, "subject"));
        if (!listen) {
            failure = listen.error();
            return;
        }
        if (!*listen || (*listen)->kind != "listen") return;
        const auto parent = decodeRecord((*listen)->body);
        const auto *source = member(parent, "source");
        Play play{text(*columns, "track_path"), source ? text(*source, "file") : std::string{},
            text(parent, "recording"), text(*columns, "outcome"), text(*columns, "source"),
            number(*columns, "started_at"), number(*columns, "played_ms"), number(*columns, "duration_ms")};
        const auto playback = history.evidenceFor(textMember(parent, "id"), "playback/1", 1);
        if (!playback) {
            failure = playback.error();
            return;
        }
        if (!playback->empty()) {
            const auto evidence = decodeRecord(playback->front().body);
            if (const auto *fields = member(evidence, "value")) {
                play.started = number(*fields, "start") / 1000;
                play.playedMs = number(*fields, "rendered_ms");
                play.outcome = text(*fields, "end_reason");
                play.source = text(*fields, "source");
            }
        }
        visit(play);
    });
    if (!bridged) return bridged;
    if (failure) return std::unexpected(*failure);
    return {};
}

} // namespace RadioHistory
