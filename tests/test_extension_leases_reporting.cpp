#include "test_extension_leases_reporting_common.h"

using namespace ext_leases_test;

void ExtensionLeasesReportingTest::initTestCase()
{
    ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
    NT_VERIFY2(isExecutableFile(e1bFixturePath()), e1bFixturePath().c_str());
    NT_VERIFY2(isExecutableFile(v1FixturePath()), v1FixturePath().c_str());
}

void ExtensionLeasesReportingTest::mediaResolveQualityPolicyAndPerTrackEntitlement()
{
    const std::string id = "example.e1b";
    const std::string dishonestId = "example.strictlie";
    const std::string badUrlId = "example.badurl";
    const std::string shortTtlId = "example.shortttl";
    const std::string badCtxId = "example.badctx";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.addE1b(dishonestId, "strict-lie"));
    NT_VERIFY(fx.addE1b(badUrlId, "bad-url"));
    NT_VERIFY(fx.addE1b(shortTtlId, "short-ttl"));
    NT_VERIFY(fx.addE1b(badCtxId, "url-in-context"));
    NT_VERIFY(fx.start());
    const std::vector<std::string> grants{"connections", "lease"};
    NT_VERIFY(fx.enableAndConnect(id, grants));
    NT_VERIFY(fx.enableAndConnect(dishonestId, grants));
    NT_VERIFY(fx.enableAndConnect(badUrlId, grants));
    NT_VERIFY(fx.enableAndConnect(shortTtlId, grants));
    NT_VERIFY(fx.enableAndConnect(badCtxId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // 1. BestAvailable policy with 24/96 requested on a track whose album advertises hi-res
    //    but whose own entitlement is 16/44.1: resolves with actual 16/44.1 (never album quality).
    QualityPolicy bestPolicy;
    bestPolicy.mode = QualityPolicy::Mode::BestAvailable;
    bestPolicy.requested = {.codec = "flac", .bitDepth = 24, .sampleRateHz = 96000, .channels = 2};
    player.setQualityPolicy(bestPolicy);

    const std::string listingId = TypeId::mint("listing").format();
    player.resetQueue({makeExtTrack(id, "track-cd-on-hires-album", "CD Track on HiRes Album", listingId)});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));

    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 16);
    NT_COMPARE(player.activeSource().actualRendition.sampleRateHz, 44100);
    NT_COMPARE(player.activeSource().requestedRendition.bitDepth, 24);
    NT_VERIFY(player.activeSource().lease.valid());
    NT_VERIFY(!player.activeSource().connectionId.empty());
    NT_COMPARE(player.currentTrack().extensionArtworkRef, "art-ref-track-cd-on-hires-album");
    NT_COMPARE(player.currentTrack().sourceAttribution, "Synthetic Provider Label");
    NT_COMPARE(player.currentTrack().extensionListingId, listingId);

    // Verify wire request carried occurrence, listing, connection, purpose=play, policy.
    const auto resolves = readJsonl((fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string());
    NT_VERIFY(!resolves.empty());
    NT_COMPARE(nj::getString(resolves.back(), "purpose"), "play");
    NT_COMPARE(nj::getString(resolves.back(), "occurrence"), player.currentOccurrenceId());
    NT_COMPARE(nj::getString(resolves.back(), "listing"), listingId);
    NT_VERIFY(!nj::getString(resolves.back(), "connection").empty());

    // 2. Strict policy requesting 24-bit on 16-bit track refuses with rendition_unavailable
    //    and records terminal resolve_failed event into the outbox.
    player.stop();
    QualityPolicy strict24;
    strict24.mode = QualityPolicy::Mode::Strict;
    strict24.requested = {.codec = "flac", .bitDepth = 24, .sampleRateHz = 96000, .channels = 2};
    player.setQualityPolicy(strict24);
    nt::SignalSpy skipped(player.trackStartSkipped);
    player.resetQueue({makeExtTrack(id, "track-cd-on-hires-album", "CD Only")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return skipped.count() >= 1; }, 5000));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &ev : fx.outboxEvents(id)) {
            if (nj::getString(ev, "reason") == "resolve_failed"
                && nj::getString(ev, "error") == "rendition_unavailable")
                return true;
        }
        return false;
    }, 5000));

    // 3. Strict 24/96 succeeds on genuinely entitled hi-res track.
    player.resetQueue({makeExtTrack(id, "track-hires", "True HiRes")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 24);
    NT_COMPARE(player.activeSource().actualRendition.sampleRateHz, 96000);

    // 4. Negative control: dishonest helper returns 16-bit under Strict 24-bit -> host refuses!
    player.stop();
    auto dishonestResult = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    Track dishonestTrack = makeExtTrack(dishonestId, "track-cd-on-hires-album");
    dishonestTrack.queueOccurrenceId = TypeId::mint("occurrence").format();
    fx.host->resolver().resolve(dishonestTrack, ResolvePurpose::Play, strict24,
        [dishonestResult](Async::Result<PlayableSource> r) { *dishonestResult = std::move(r); });
    NT_VERIFY(nt::waitFor([dishonestResult] { return dishonestResult->has_value(); }, 5000));
    NT_VERIFY(!(*dishonestResult)->ok());
    NT_COMPARE((*dishonestResult)->error.code, std::string("rendition_unavailable"));

    // 5. Loopback-gateway delivery accepted; bad non-loopback HTTP, short TTL, and URL-in-context rejected.
    auto resolveDirect = [&](const std::string &ext, const std::string &item) -> std::optional<Async::Result<PlayableSource>> {
        auto out = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track t = makeExtTrack(ext, item);
        t.queueOccurrenceId = TypeId::mint("occurrence").format();
        fx.host->resolver().resolve(t, ResolvePurpose::Play, QualityPolicy{},
            [out](Async::Result<PlayableSource> r) { *out = std::move(r); });
        if (!nt::waitFor([out] { return out->has_value(); }, 5000)) return std::nullopt;
        return *out;
    };
    const auto gw = resolveDirect(id, "track-gateway");
    NT_VERIFY(gw.has_value() && gw->ok());
    NT_COMPARE(gw->value->deliveryKind, "loopback-gateway");
    if (gw->value->lease.valid()) fx.host->resolver().releaseLease(gw->value->lease);

    const auto badUrlRes = resolveDirect(badUrlId, "any");
    NT_VERIFY(badUrlRes.has_value() && !badUrlRes->ok());
    const auto shortTtlRes = resolveDirect(shortTtlId, "any");
    NT_VERIFY(shortTtlRes.has_value() && !shortTtlRes->ok());
    const auto badCtxRes = resolveDirect(badCtxId, "any");
    NT_VERIFY(badCtxRes.has_value() && !badCtxRes->ok());
}

void ExtensionLeasesReportingTest::renditionVerification_data()
{
    const nj::Json empty = nj::Json::object();
    const nj::Json opus{{"codec", "opus"}, {"bitrate_kbps", 256}};
    const std::optional<nj::Json> absent = std::nullopt;
    const std::string invalid = "invalid_media_handle";
    const std::string unavailable = "rendition_unavailable";
    nt::addRow("best-unverified", std::optional<nj::Json>{nj::Json(false)}, empty, empty, false, std::string{});
    nt::addRow("best-unverified-partial", std::optional<nj::Json>{nj::Json(false)}, empty, nj::Json{{"codec", "opus"}}, false, std::string{});
    nt::addRow("best-verified", std::optional<nj::Json>{nj::Json(true)}, opus, opus, false, std::string{});
    nt::addRow("best-absent", absent, opus, opus, false, std::string{});
    nt::addRow("strict-empty", std::optional<nj::Json>{nj::Json(false)}, empty, empty, true, unavailable);
    nt::addRow("strict-matching", std::optional<nj::Json>{nj::Json(false)}, opus, opus, true, unavailable);
    nt::addRow("strict-verified", std::optional<nj::Json>{nj::Json(true)}, opus, opus, true, std::string{});
    nt::addRow("strict-absent", absent, empty, opus, true, std::string{});
    for (const auto &[name, value] : {std::pair<const char *, nj::Json>{"null", nj::Json(nullptr)},
                                      std::pair<const char *, nj::Json>{"number", nj::Json(1)},
                                      std::pair<const char *, nj::Json>{"string", nj::Json("false")}}) {
        nt::addRow(name, std::optional<nj::Json>{value}, empty, empty, false, invalid);
    }
    for (const auto &[name, value] : {std::pair<const char *, nj::Json>{"zero", nj::Json(0)},
                                      std::pair<const char *, nj::Json>{"null", nj::Json(nullptr)}}) {
        const nj::Json bad{{"bitrate_kbps", value}};
        nt::addRow(std::string("actual-bitrate-") + name, std::optional<nj::Json>{nj::Json(false)}, bad, empty, false, invalid);
        nt::addRow(std::string("format-bitrate-") + name, std::optional<nj::Json>{nj::Json(false)}, opus, bad, false, invalid);
    }
}

void ExtensionLeasesReportingTest::renditionVerification()
{
    const auto [verified, actual, format, strict, errorCode] =
        nt::fetch<std::optional<nj::Json>, nj::Json, nj::Json, bool, std::string>();
    Track track = makeExtTrack("example.quality", "fixture-song");
    track.queueOccurrenceId = "fixture-occurrence";
    const QualityPolicy policy{strict ? QualityPolicy::Mode::Strict : QualityPolicy::Mode::BestAvailable,
                               {.codec = "opus", .bitrateKbps = 256}};
    nj::Json rendition{{"requested", policy.requested.toJson()}, {"actual", actual}};
    if (verified.has_value()) rendition["verified"] = *verified;
    const nj::Json handle{{"url", "http://127.0.0.1/stream"}, {"ttl_ms", 600000},
                             {"report_context", nj::Json::object()}, {"format", format}};
    const nj::Json reply{{"rendition", rendition}, {"handle", handle},
                            {"occurrence", track.queueOccurrenceId}, {"lease", "fixture-lease"}};
    std::vector<MediaLease> registered, released;
    ExtensionMediaHooks hooks;
    hooks.hasLeaseGrant = [](const std::string &) { return true; };
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        done({1, 0, Async::Status::Ok, reply, {}});
        return 1;
    };
    hooks.registerLease = [&](const MediaLease &lease) { registered.push_back(lease); return true; };
    hooks.releaseLease = [&](const MediaLease &lease) { released.push_back(lease); };
    ExtensionMediaResolver resolver(std::move(hooks));
    Async::Result<PlayableSource> result;
    resolver.resolve(track, ResolvePurpose::Play, policy, [&](auto r) { result = std::move(r); });
    NT_COMPARE(result.error.code, errorCode);
    if (!errorCode.empty()) {
        NT_VERIFY(!result.ok());
        NT_VERIFY(registered.empty());
        NT_COMPARE(released.size(), std::size_t{1});
        NT_COMPARE(released.front().leaseId, std::string("fixture-lease"));
        NT_COMPARE(released.front().occurrenceId, track.queueOccurrenceId);
        if (errorCode == "rendition_unavailable")
            NT_VERIFY2(containsCaseInsensitive(result.error.message, "unverified"),
                       result.error.message.c_str());
        return;
    }
    NT_VERIFY(result.ok());
    NT_COMPARE(registered.size(), std::size_t{1});
    NT_COMPARE(registered.front(), result.value->lease);
    NT_COMPARE(result.value->actualRendition.toJson(), actual.empty() ? format : actual);
    NT_COMPARE(result.value->renditionVerified, verified ? nj::getBool(*verified) : std::nullopt);
    NT_VERIFY(released.empty());
}

void ExtensionLeasesReportingTest::streamModeContract()
{
    Track track = makeExtTrack("example.stream", "fixture-song");
    track.queueOccurrenceId = "stream-occurrence";
    const auto expiry = currentEpochMs() + 600000;
    nj::Json handle{{"url", "http://127.0.0.1/stream"},
                       {"expires_at_ms", expiry}, {"report_context", nj::Json::object()}};
    nj::Json sent;
    ExtensionMediaHooks hooks;
    hooks.request = [&](std::string, std::string, muzaiten::native::Json params, auto done, std::uint64_t) {
        sent = (params);
        done({1, 0, Async::Status::Ok, (nj::Json{{"handle", handle}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const auto resolve = [&](ResolvePurpose purpose) {
        Async::Result<PlayableSource> result;
        resolver.resolve(track, purpose, QualityPolicy{}, [&](auto value) { result = std::move(value); });
        return result;
    };

    auto result = resolve(ResolvePurpose::Play);
    NT_VERIFY(result.ok());
    NT_COMPARE(result.value->representation.mode, StreamRepresentation::Mode::Sequential);
    NT_VERIFY(!result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v1\"", {}));

    handle["stream_mode"] = "ranged";
    handle["content_length"] = 8;
    result = resolve(ResolvePurpose::Play);
    NT_COMPARE(result.error.code, std::string("invalid_media_handle"));
    handle["etag"] = "\"v1\"";
    result = resolve(ResolvePurpose::Play);
    NT_VERIFY(result.ok());
    const auto &representation = result.value->representation;
    NT_COMPARE(representation.mode, StreamRepresentation::Mode::Ranged);
    NT_VERIFY(representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v1\"", {}));
    NT_VERIFY(!representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v2\"", {}));
    NT_VERIFY(!representation.acceptsContinuation(4, 206, "bytes 4-7/9", "\"v1\"", {}));
    NT_VERIFY(!representation.acceptsContinuation(4, 200, "bytes 4-7/8", "\"v1\"", {}));

    handle["etag"] = "W/\"weak\"";
    result = resolve(ResolvePurpose::Play);
    NT_COMPARE(result.error.code, "invalid_media_handle");

    handle.erase("etag");
    handle["representation_id"] = "fixture-identity";
    result = resolve(ResolvePurpose::Play);
    NT_VERIFY(result.ok());
    NT_VERIFY(result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", {}, "fixture-identity"));
    NT_VERIFY(!result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", {}, "other"));

    handle.erase("representation_id");
    handle.erase("content_length");
    handle["stream_mode"] = "sequential";
    result = resolve(ResolvePurpose::Prefetch);
    NT_VERIFY(result.ok());
    NT_COMPARE(nj::getString(sent, "purpose"), "prefetch");
    NT_COMPARE(nj::getInt(sent, "prefetch_depth"), 0);
}

void ExtensionLeasesReportingTest::speculativeCapacityAndPushback()
{
    const nj::Json cap{{"peak_live_leases", 1}, {"concurrent_reads", 2},
                          {"min_speculative_resolve_interval_ms", 0}, {"max_prefetch_depth", 1}};
    std::int64_t now = 100000;
    HostFixture fx;
    fx.timing.monotonicClock = [&] { return now; };
    NT_VERIFY(fx.dir.isValid());
    const std::string ordinary = "example.speculative";
    const std::string multi = "example.multistream";
    auto multiCapacity = cap;
    multiCapacity["peak_live_leases"] = 2;
    NT_VERIFY(fx.addE1b(multi, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-3", multiCapacity));
    const std::string pushback = "example.pushback";
    NT_VERIFY(fx.addE1b(ordinary, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-1", cap));
    NT_VERIFY(fx.addE1b(pushback, "prefetch-pushback",
                      {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-2", cap));
    const std::string onDemand = "example.on-demand";
    NT_VERIFY(fx.addE1b(onDemand, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-3", cap, false));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(onDemand, {"lease", "connections"}));
    NT_VERIFY(fx.enableAndConnect(ordinary, {"connections", "lease"}));
    NT_VERIFY(fx.enableAndConnect(pushback, {"connections", "lease"}));
    NT_VERIFY(fx.enableAndConnect(multi, {"connections", "lease"}));
    const auto status = fx.status(ordinary);
    NT_VERIFY(status.has_value());
    NT_COMPARE(status->streamingCapacity.peakLiveLeases, 1);
    NT_COMPARE(nj::getInt(nj::getObjectOrEmpty(extensionStatusJson(*status), "streaming_capacity"), "max_prefetch_depth"), 1);

    const auto resolve = [&](const std::string &id, ResolvePurpose purpose, std::string occurrence) {
        auto result = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track track = makeExtTrack(id, "speculative-song");
        track.queueOccurrenceId = occurrence;
        fx.host->resolver().resolve(track, purpose, QualityPolicy{},
            [result](auto reply) { *result = std::move(reply); });
        if (!nt::waitFor([result] { return result->has_value(); }, 5000)) {
            NT_RECORD_FAILURE("Speculative resolve did not finish");
            return std::optional<Async::Result<PlayableSource>>{};
        }
        return *result;
    };
    auto skipped = resolve(onDemand, ResolvePurpose::Prefetch, "occ-off");
    NT_VERIFY(skipped.has_value());
    NT_COMPARE(skipped->error.code, "prefetch_declined");
    const auto wire = (fs::path(fx.stateDir(onDemand)) / ("resolves.jsonl")).string();
    NT_VERIFY(readJsonl(wire).empty());
    auto played = resolve(onDemand, ResolvePurpose::Play, "occ-play");
    NT_VERIFY(played.has_value() && played->ok());
    NT_COMPARE(readJsonl(wire).size(), 1);

    auto first = resolve(ordinary, ResolvePurpose::Prefetch, "occ-one");
    NT_VERIFY(first.has_value());
    NT_VERIFY(first->ok());
    auto excess = resolve(ordinary, ResolvePurpose::Prefetch, "occ-two");
    NT_VERIFY(excess.has_value());
    NT_COMPARE(excess->error.code, "capacity_exhausted");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(ordinary)) / ("resolves.jsonl")).string()).size(), 1);
    auto play = resolve(ordinary, ResolvePurpose::Play, "occ-three");
    NT_VERIFY(play.has_value());
    NT_VERIFY(play->ok());
    NT_TRY_COMPARE(readJsonl((fs::path(fx.stateDir(ordinary)) / ("lease_releases.jsonl")).string()).size(), 1);
    fx.host->resolver().releaseLease(play->value->lease);

    auto prepared = resolve(multi, ResolvePurpose::PrepareNext, "promoted");
    NT_VERIFY(prepared && prepared->ok());
    auto &resolver = fx.host->resolver();
    const auto adoptedRead = resolver.beginRead(*prepared->value, true);
    NT_VERIFY(adoptedRead);
    NT_VERIFY(resolver.promoteSource(*prepared->value));
    NT_VERIFY(!prepared->value->lease.speculative);
    auto read = resolver.beginRead(*prepared->value, true);
    NT_VERIFY(read);
    resolver.endRead(multi, *adoptedRead);
    auto nextPlay = resolve(multi, ResolvePurpose::Play, "other-occurrence");
    NT_VERIFY(nextPlay && nextPlay->ok());
    NT_VERIFY(resolver.sourceIsCurrent(*prepared->value));
    const auto playingRead = resolver.beginRead(*nextPlay->value, false);
    NT_VERIFY(playingRead);
    NT_VERIFY(!resolver.beginRead(*prepared->value, true));
    resolver.endRead(multi, *playingRead);
    NT_VERIFY(!resolver.beginRead(*prepared->value, true));
    resolver.endRead(multi, *read);
    const auto reopened = resolver.beginRead(*prepared->value, true);
    NT_VERIFY(reopened);
    resolver.endRead(multi, *reopened);
    resolver.releaseLease(prepared->value->lease);
    resolver.releaseLease(nextPlay->value->lease);

    // The foreground resolve owns a prospective lease before its wire reply.
    auto foreground = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    Track prospective = makeExtTrack(ordinary, "speculative-song");
    prospective.queueOccurrenceId = "prospective";
    resolver.resolve(prospective, ResolvePurpose::Play, QualityPolicy{},
                     [foreground](auto result) { *foreground = std::move(result); });
    const auto denied = resolve(ordinary, ResolvePurpose::PrepareNext, "while-resolving");
    NT_VERIFY(denied);
    NT_COMPARE(denied->error.code, "capacity_exhausted");
    NT_TRY_VERIFY(foreground->has_value());
    NT_VERIFY((*foreground)->ok());
    resolver.releaseLease((*foreground)->value->lease);

    auto declined = resolve(pushback, ResolvePurpose::Prefetch, "occ-four");
    NT_VERIFY(declined.has_value());
    NT_COMPARE(declined->error.code, "capacity_exhausted");
    auto suppressed = resolve(pushback, ResolvePurpose::Prefetch, "occ-five");
    NT_VERIFY(suppressed.has_value());
    NT_COMPARE(suppressed->error.code, "prefetch_declined");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 1);
    now += 60001;
    auto withoutHint = resolve(pushback, ResolvePurpose::Prefetch, "no-hint");
    NT_VERIFY(withoutHint);
    NT_COMPARE(withoutHint->error.code, "prefetch_declined");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 2);
    now += 60001;
    auto stillDeclined = resolve(pushback, ResolvePurpose::Prefetch, "still-declined");
    NT_VERIFY(stillDeclined);
    NT_COMPARE(stillDeclined->error.code, "prefetch_declined");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 2);
    auto recovered = resolve(pushback, ResolvePurpose::Play, "occ-six");
    NT_VERIFY(recovered.has_value());
    NT_VERIFY(recovered->ok());
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 3);
    fx.host->resolver().releaseLease(recovered->value->lease);

    // Fill the ordinary wire slots, then leave the speculative cancel unacknowledged.
    Track held = makeExtTrack(ordinary, "held-prepare");
    held.queueOccurrenceId = "held";
    auto canceled = std::make_shared<bool>(false);
    resolver.resolve(held, ResolvePurpose::PrepareNext, QualityPolicy{},
                     [canceled](auto result) { *canceled = result.status == Async::Status::Canceled; });
    const fs::path state(fx.stateDir(ordinary));
    NT_TRY_COMPARE(nj::getString(readJsonl((state / "resolves.jsonl").string()).back(), "item"), "held-prepare");
    for (int i = 0; i < 14; ++i)
        fx.host->invokeAction(ordinary, "lib-read", muzaiten::native::Json{{"hold_transport", true}}, [](auto) {});
    NT_TRY_COMPARE(readJsonl((state / "held-actions.jsonl").string()).size(), 14);
    NT_COMPARE(nj::getString(fx.callAction(ordinary, "lib-read", {{"hold_transport", true}}), "action_error"),
             "extension_busy");
    const auto priorityPlay = resolve(ordinary, ResolvePurpose::Play, "foreground-at-capacity");
    NT_VERIFY(*canceled);
    NT_VERIFY(priorityPlay && priorityPlay->ok());
    NT_COMPARE(nj::getString(readJsonl((state / "resolves.jsonl").string()).back(), "occurrence"),
             "foreground-at-capacity");

    auto pendingRelease = resolve(multi, ResolvePurpose::PrepareNext, "cleanup-at-capacity");
    NT_VERIFY(pendingRelease && pendingRelease->ok());
    const fs::path multiState(fx.stateDir(multi));
    for (int i = 0; i < 14; ++i)
        fx.host->invokeAction(multi, "lib-read", muzaiten::native::Json{{"hold_transport", true}}, [](auto) {});
    NT_TRY_COMPARE(readJsonl((multiState / "held-actions.jsonl").string()).size(), 14);
    auto afterCleanup = resolve(multi, ResolvePurpose::Play, "play-during-release");
    NT_VERIFY(afterCleanup && afterCleanup->ok());
    NT_COMPARE(nj::getString(readJsonl((multiState / "lease_releases.jsonl").string()).back(), "lease"),
             pendingRelease->value->lease.leaseId);
}

void ExtensionLeasesReportingTest::rejectedTimelyMediaResponseReleasesAllocatedLease()
{
    const std::string missingOccId = "example.missingocc";
    const std::string mismatchedOccId = "example.mismatchedocc";
    const std::string missingConnId = "example.missingconn";
    const std::string collideId = "example.collide";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(missingOccId, "missing-occurrence"));
    NT_VERIFY(fx.addE1b(mismatchedOccId, "mismatched-occurrence"));
    NT_VERIFY(fx.addE1b(missingConnId, "missing-connection"));
    NT_VERIFY(fx.addE1b(collideId));
    NT_VERIFY(fx.start());

    const std::vector<std::string> grants{"connections", "lease"};
    NT_VERIFY(fx.enableAndConnect(missingOccId, grants));
    NT_VERIFY(fx.enableAndConnect(mismatchedOccId, grants));
    NT_VERIFY(fx.enableAndConnect(missingConnId, grants));
    NT_VERIFY(fx.enableAndConnect(collideId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    const auto verifyRejectedAndReleased = [&](const std::string &extId, const std::string &expectedError) {
        const auto conn = fx.activeConnection(extId);
        NT_VERIFY(conn.has_value());

        // 1. Direct resolver call: rejected AND allocated lease released with
        //    the original request's occurrence and connection scope.
        auto directResult = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track directTrack = makeExtTrack(extId, "item-direct");
        directTrack.queueOccurrenceId = TypeId::mint("occurrence").format();
        fx.host->resolver().resolve(directTrack, ResolvePurpose::Play, QualityPolicy{},
            [directResult](Async::Result<PlayableSource> r) { *directResult = std::move(r); });
        NT_VERIFY(nt::waitFor([directResult] { return directResult->has_value(); }, 5000));
        NT_VERIFY(!(*directResult)->ok());
        NT_COMPARE((*directResult)->error.code, expectedError);

        const std::string releasesPath = (fs::path(fx.stateDir(extId)) / ("lease_releases.jsonl")).string();
        NT_VERIFY(nt::waitFor([&] { return readJsonl(releasesPath).size() >= 1; }, 5000));
        const auto directRelease = readJsonl(releasesPath).front();
        NT_COMPARE(nj::getString(directRelease, "lease"), "lease-1");
        NT_COMPARE(nj::getString(directRelease, "occurrence"), directTrack.queueOccurrenceId);
        NT_COMPARE(ExtensionConnectionRef::read((directRelease)), std::optional{conn->ref});

        // 2. End-to-end PlayerCore playback: playback is rejected and the
        //    allocated lease is still released in the helper.
        nt::SignalSpy skipped(player.trackStartSkipped);
        player.resetQueue({makeExtTrack(extId, "item-play", "Rejected Track")});
        const std::string playOccurrence = player.queue().front().queueOccurrenceId;
        NT_VERIFY(!playOccurrence.empty());
        player.playAt(0);
        NT_VERIFY(nt::waitFor([&] { return skipped.count() >= 1; }, 5000));
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(backend->playUrls.empty());
        NT_VERIFY(!player.activeSource().lease.valid());

        NT_VERIFY(nt::waitFor([&] { return readJsonl(releasesPath).size() >= 2; }, 5000));
        const auto playRelease = readJsonl(releasesPath).at(1);
        NT_COMPARE(nj::getString(playRelease, "lease"), "lease-2");
        NT_COMPARE(nj::getString(playRelease, "occurrence"), playOccurrence);
        NT_COMPARE(ExtensionConnectionRef::read((playRelease)), std::optional{conn->ref});
    };

    verifyRejectedAndReleased(missingOccId, "invalid_media_handle");
    verifyRejectedAndReleased(mismatchedOccId, "invalid_media_handle");
    verifyRejectedAndReleased(missingConnId, "stale_connection");

    // 3. Live-token collision guard: a malformed reply for occurrence B that
    //    repeats a lease token held by live occurrence A (including missing
    //    connection scope, missing occurrence, or mismatched occurrence) must
    //    never release A's allocation in the helper or host lease table, and a
    //    wrong-connection-generation releaseLease call must also leave A live.
    Track trackA = makeExtTrack(collideId, "item-live-a");
    trackA.queueOccurrenceId = TypeId::mint("occurrence").format();
    auto resA = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    fx.host->resolver().resolve(trackA, ResolvePurpose::Play, QualityPolicy{},
        [resA](Async::Result<PlayableSource> r) { *resA = std::move(r); });
    NT_VERIFY(nt::waitFor([resA] { return resA->has_value(); }, 5000));
    NT_VERIFY((*resA)->ok());
    const PlayableSource sourceA = *(*resA)->value;
    NT_COMPARE(sourceA.lease.leaseId, std::string("lease-1"));
    NT_VERIFY(fx.host->resolver().sourceIsCurrent(sourceA));

    const auto expectRejectedCollision = [&](const std::string &item, const std::string &expectedCode) {
        Track trackB = makeExtTrack(collideId, item);
        trackB.queueOccurrenceId = TypeId::mint("occurrence").format();
        auto resB = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        fx.host->resolver().resolve(trackB, ResolvePurpose::Play, QualityPolicy{},
            [resB](Async::Result<PlayableSource> r) { *resB = std::move(r); });
        NT_VERIFY(nt::waitFor([resB] { return resB->has_value(); }, 5000));
        NT_VERIFY(!(*resB)->ok());
        NT_COMPARE((*resB)->error.code, expectedCode);
    };
    expectRejectedCollision("collide-missing-connection", "stale_connection");
    expectRejectedCollision("collide-missing-occurrence", "invalid_media_handle");
    expectRejectedCollision("collide-mismatched-occurrence", "invalid_media_handle");

    // Wrong connection generation on releaseLease must NOT erase A's live lease.
    MediaLease wrongGenLease = sourceA.lease;
    wrongGenLease.connectionGeneration += 1;
    fx.host->resolver().releaseLease(wrongGenLease);
    NT_WAIT(100);

    const std::string collideReleasesPath = (fs::path(fx.stateDir(collideId)) / ("lease_releases.jsonl")).string();
    NT_VERIFY(readJsonl(collideReleasesPath).empty());
    NT_VERIFY(fx.host->resolver().sourceIsCurrent(sourceA));

    // Verify helper still treats occurrence A's lease-1 as live via lease.check.
    auto checkRes = std::make_shared<std::optional<Async::Result<LeaseCheckResult>>>();
    fx.host->resolver().checkLease(sourceA.lease,
        [checkRes](Async::Result<LeaseCheckResult> r) { *checkRes = std::move(r); });
    NT_VERIFY(nt::waitFor([checkRes] { return checkRes->has_value(); }, 5000));
    NT_VERIFY((*checkRes)->ok());

    // Finally release occurrence A's genuine lease and verify clean release.
    fx.host->resolver().releaseLease(sourceA.lease);
    NT_VERIFY(nt::waitFor([&] { return readJsonl(collideReleasesPath).size() >= 1; }, 5000));
    NT_COMPARE(nj::getString(readJsonl(collideReleasesPath).front(), "lease"), "lease-1");
    NT_COMPARE(nj::getString(readJsonl(collideReleasesPath).front(), "occurrence"), trackA.queueOccurrenceId);
}

void ExtensionLeasesReportingTest::leaseLifecycleReleaseInvalidateRevalidateAndLiveness()
{
    const std::string id = "example.leases";
    const std::string expiringId = "example.expiring";

    HostFixture fx;
    fx.timing.maintenanceMs = 50;
    fx.timing.idleMs = 200;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.addE1b(expiringId, "expire-check"));
    NT_VERIFY(fx.start());
    const std::vector<std::string> grants{"connections", "lease"};
    NT_VERIFY(fx.enableAndConnect(id, grants));
    NT_VERIFY(fx.enableAndConnect(expiringId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    std::int64_t fakeClock = currentEpochMs();
    player.setClock([&] { return fakeClock; });
    player.setLongPauseThresholdMs(5000);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // 1. Play track 1 with track 2 queued: active + prepared leases held; active lease prevents idle stop.
    player.resetQueue({
        makeExtTrack(id, "item-1", "One"),
        makeExtTrack(id, "item-2", "Two"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl((fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string()).size() >= 2;
    }, 5000));
    const std::string firstLease = player.activeSource().lease.leaseId;
    const std::string firstOcc = player.currentOccurrenceId();

    // Wait longer than idleMs (200ms) -> active lease MUST keep helper Ready (liveness).
    NT_WAIT(350);
    NT_COMPARE(fx.stateOf(id), std::optional{ExtensionStatus::State::Ready});

    // 2. Unrelated queue edit (append row 3, remove row 3) preserves current play & active lease.
    player.appendTracks({makeExtTrack(id, "item-3", "Three")});
    player.removeRows({2});
    NT_COMPARE(player.currentOccurrenceId(), firstOcc);
    NT_VERIFY(player.activeSource().lease.valid());
    NT_COMPARE(player.activeSource().lease.leaseId, firstLease);
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);

    // 3. Long pause revalidation: pause, advance fake clock past threshold, resume -> lease.check runs!
    backend->advancePosition(15000);
    player.togglePlayPause();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    fakeClock += 10000;
    const std::size_t checksBefore = readJsonl((fs::path(fx.stateDir(id)) / ("lease_checks.jsonl")).string()).size();
    player.play();
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl((fs::path(fx.stateDir(id)) / ("lease_checks.jsonl")).string()).size() > checksBefore;
    }, 5000));

    // 4. Skip releases previous lease; stop releases active + prepared leases.
    player.next();
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &rel : readJsonl((fs::path(fx.stateDir(id)) / ("lease_releases.jsonl")).string()))
            if (nj::getString(rel, "lease") == firstLease) return true;
        return false;
    }, 5000));

    // 5. Extension-originated lease.invalidated triggers revalidation on active lease.
    NT_VERIFY(nt::waitFor([&] { return player.activeSource().lease.valid(); }, 5000));
    const std::string secondLease = player.activeSource().lease.leaseId;
    const auto invRes = fx.callAction(id, "invalidate-lease", {{"lease", secondLease}, {"reason", "revoked"}});
    (void)(invRes);
    NT_VERIFY(nt::waitFor([&] {
        return player.activeSource().lease.valid() && player.activeSource().lease.leaseId != secondLease;
    }, 5000));

    // 5b. Quality policy change invalidates active & prepared leases and resolves under new policy.
    {
        const std::string beforeQualityLease = player.activeSource().lease.leaseId;
        QualityPolicy changedPolicy;
        changedPolicy.mode = QualityPolicy::Mode::BestAvailable;
        changedPolicy.requested = {.codec = "flac", .bitDepth = 16, .sampleRateHz = 44100, .channels = 2};
        player.setQualityPolicy(changedPolicy);
        NT_VERIFY(nt::waitFor([&] {
            return player.activeSource().lease.valid() && player.activeSource().lease.leaseId != beforeQualityLease;
        }, 5000));
        NT_VERIFY(nt::waitFor([&] {
            for (const auto &rel : readJsonl((fs::path(fx.stateDir(id)) / ("lease_releases.jsonl")).string()))
                if (nj::getString(rel, "lease") == beforeQualityLease) return true;
            return false;
        }, 5000));
    }

    // 5c. Stale resolve cannot start or prepare the wrong occurrence and releases its orphaned lease.
    {
        class StaleGuardResolver final : public MediaResolver {
        public:
            Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
            {
                return resolve(track, purpose, QualityPolicy{}, std::move(done));
            }
            Async::RequestId resolve(const Track &track, ResolvePurpose purpose, const QualityPolicy &, Done done, std::uint64_t = 0) override
            {
                const Async::RequestId id = ++nextId;
                if (purpose == ResolvePurpose::Play && track.path.ends_with("/slow-a")) {
                    staleDone = std::move(done);
                    staleOcc = track.queueOccurrenceId;
                    return id;
                }
                PlayableSource src;
                src.url = "file:///tmp/fast-b.wav";
                src.expiresAtMs = currentEpochMs() + 3600000;
                src.lease = {"example.guard", "lease-fast-" + std::to_string(id), track.queueOccurrenceId, "c1", 1, 1, src.expiresAtMs};
                done({id, 0, Async::Status::Ok, std::move(src), {}});
                return id;
            }
            void cancel(Async::RequestId) override {}
            void releaseLease(const MediaLease &lease) override { released.push_back(lease.leaseId); }
            Async::RequestId nextId = 0;
            Done staleDone;
            std::string staleOcc;
            std::vector<std::string> released;
        };
        auto *guardBackend = new FakeBackend();
        PlayerCore guardPlayer(guardBackend);
        StaleGuardResolver guardResolver;
        guardPlayer.setMediaResolver(&guardResolver);
        guardPlayer.resetQueue({
            makeExtTrack("example.guard", "slow-a", "Slow A"),
            makeExtTrack("example.guard", "fast-b", "Fast B"),
        });
        guardPlayer.playAt(0);
        NT_VERIFY(static_cast<bool>(guardResolver.staleDone));
        guardPlayer.playAt(1);
        NT_COMPARE(guardPlayer.queueIndex(), 1);
        NT_COMPARE(guardBackend->m_current, "file:///tmp/fast-b.wav");
        // Now deliver the stale resolve for occurrence A: MUST NOT hijack occurrence B and MUST release its lease!
        PlayableSource staleSrc;
        staleSrc.url = "file:///tmp/stale-a.wav";
        staleSrc.expiresAtMs = currentEpochMs() + 3600000;
        staleSrc.lease = {"example.guard", "lease-stale-a", guardResolver.staleOcc, "c1", 1, 1, staleSrc.expiresAtMs};
        guardResolver.staleDone({1, 0, Async::Status::Ok, std::move(staleSrc), {}});
        NT_COMPARE(guardPlayer.queueIndex(), 1);
        NT_COMPARE(guardBackend->m_current, "file:///tmp/fast-b.wav");
        NT_VERIFY(vecContains(guardResolver.released, "lease-stale-a"));
        guardPlayer.setMediaResolver(nullptr);
    }

    const auto retired = fx.activeConnection(id)->ref;
    fx.callAction(id, "switch-account", {{"account", "acct-replacement"}});
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    NT_TRY_VERIFY(!fx.outboxEvents(id, true).empty());
    for (const auto &event : fx.outboxEvents(id, true))
        NT_COMPARE(nj::getString(event, "connection"), retired.id);

    // 7. Prepared lease expiry at gapless boundary: lease.check fails -> re-resolves with purpose="revalidate"!
    player.resetQueue({
        makeExtTrack(expiringId, "item-a", "A"),
        makeExtTrack(expiringId, "item-b", "B"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && player.preparedSource().lease.valid()
            && readJsonl((fs::path(fx.stateDir(expiringId)) / ("resolves.jsonl")).string()).size() >= 2;
    }, 5000));
    NT_VERIFY(backend->m_prepared.empty());
    backend->triggerAboutToNeedNext();
    NT_VERIFY(nt::waitFor([&] {
        return !readJsonl((fs::path(fx.stateDir(expiringId)) / ("lease_checks.jsonl")).string()).empty();
    }, 2000));
    backend->triggerNaturalEnd();
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &r : readJsonl((fs::path(fx.stateDir(expiringId)) / ("resolves.jsonl")).string()))
            if (nj::getString(r, "purpose") == "revalidate" && nj::getString(r, "item") == "item-b")
                return true;
        return false;
    }, 5000));

    // A helper with released leases and acknowledged reports can idle out.
    player.stop();
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fx.status(expiringId);
        return st && st->outboxBacklog == 0 && st->state == ExtensionStatus::State::Stopped;
    }, 5000));
}

void ExtensionLeasesReportingTest::acknowledgementsAndPlaybackFollowTheRecordedAccount()
{
    const std::string id = "example.accounts";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "ack-second-account"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const auto first = fx.activeConnection(id)->ref;
    const auto eventsPath = (fs::path(fx.stateDir(id)) / ("events.jsonl")).string();
    const auto resolvePath = (fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string();
    const auto record = [&](const ExtensionConnectionRef &account, const std::string &item) {
        PlaybackSessionEvent event;
        event.sessionId = nt::randomUuid();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Stopped;
        event.trackPath = makeExtTrack(id, item).path;
        event.connectionId = account.id;
        event.connectionGeneration = account.generation;
        event.atMs = currentEpochMs();
        fx.host->recordSessionEvent(event);
    };
    record(first, "for-first");
    NT_TRY_COMPARE(readJsonl(eventsPath).size(), 1);
    NT_COMPARE(fx.outboxEvents(id, true).size(), 1);
    fx.callAction(id, "switch-account", {{"account", "second"}});
    NT_TRY_VERIFY(fx.activeConnection(id) && fx.activeConnection(id)->ref.id != first.id);
    const auto second = fx.activeConnection(id)->ref;
    record(first, "still-for-first");
    record(second, "for-second");
    NT_TRY_COMPARE(readJsonl(eventsPath).size(), 2);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(readJsonl(eventsPath).back(), "data"), "item"), "for-second");
    NT_TRY_COMPARE(fx.outboxEvents(id, true).size(), 2);
    for (const auto &event : fx.outboxEvents(id, true))
        NT_COMPARE(nj::getString(event, "connection"), first.id);

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    auto track = makeExtTrack(id, "retained-first");
    track.extensionConnectionId = first.id;
    nt::SignalSpy blocked(player.trackStartBlocked);
    nt::SignalSpy skipped(player.trackStartSkipped);
    nt::SignalSpy attempts(player.playbackSessionEvent);
    player.resetQueue({track}, 0, 1);
    player.playAt(0);
    NT_COMPARE(blocked.size(), 1);
    NT_VERIFY(skipped.empty());
    NT_VERIFY(attempts.empty());
    NT_COMPARE(player.queueIndex(), 0);
    NT_COMPARE(player.playNextInsertIndex(), 1);
    NT_VERIFY(backend->playUrls.empty());
    NT_VERIFY(readJsonl(resolvePath).empty());
    NT_COMPARE(fx.outboxEvents(id).size(), 3);

    track.extensionConnectionId = second.id;
    player.resetQueue({track});
    player.playAt(0);
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(nj::getString(readJsonl(resolvePath).back(), "connection"), second.id);
    NT_COMPARE(player.activeSource().connectionId, second.id);

    const std::string lazyId = "example.lazy-account";
    HostFixture lazy;
    lazy.timing.maintenanceMs = 50;
    lazy.timing.idleMs = 300;
    NT_VERIFY(lazy.addE1b(lazyId, {}, {"actions", "media.resolve"}));
    NT_VERIFY(lazy.start());
    NT_VERIFY(lazy.enableAndConnect(lazyId, {"connections", "lease"}));
    const auto stored = lazy.activeConnection(lazyId)->ref;
    NT_TRY_COMPARE(lazy.stateOf(lazyId), std::optional{ExtensionStatus::State::Stopped});
    auto *lazyBackend = new FakeBackend;
    PlayerCore lazyPlayer(lazyBackend);
    lazyPlayer.setMediaResolver(&lazy.host->resolver());
    nt::SignalSpy lazySkipped(lazyPlayer.trackStartSkipped);
    nt::SignalSpy lazyBlocked(lazyPlayer.trackStartBlocked);
    auto retained = makeExtTrack(lazyId, "lazy-occurrence");
    retained.extensionConnectionId = stored.id;
    lazyPlayer.resetQueue({retained});
    lazyPlayer.playAt(0);
    NT_TRY_COMPARE(lazyBackend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(lazyPlayer.activeSource().connectionId, stored.id);
    NT_VERIFY(lazyPlayer.activeSource().connectionGeneration > stored.generation);

    NT_VERIFY(nj::getBool(
        lazy.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", lazyId}}), "ok"));
    lazy.callAction(lazyId, "switch-account", {{"account", "replacement"}});
    NT_TRY_VERIFY(lazy.activeConnection(lazyId) && lazy.activeConnection(lazyId)->ref.id != stored.id);
    const auto replacement = lazy.activeConnection(lazyId)->ref;
    NT_TRY_COMPARE(lazy.stateOf(lazyId), std::optional{ExtensionStatus::State::Stopped});
    retained.extensionConnectionId = replacement.id;
    lazyPlayer.resetQueue({retained});
    lazyPlayer.playAt(0);
    NT_TRY_COMPARE(lazyBlocked.size(), 1);
    NT_VERIFY(lazySkipped.empty());
    NT_COMPARE(lazyBackend->playUrls.size(), 1);
    NT_COMPARE(readJsonl((fs::path(lazy.stateDir(lazyId)) / ("resolves.jsonl")).string()).size(), 1);

}

void ExtensionLeasesReportingTest::qualityChangeCancelsWireResolveAndFencesPausedSource()
{
    const std::string id = "example.policy";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "hold-first-resolve"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const fs::path fixture(fx.stateDir(id));
    const auto resolves = (fixture / "resolves.jsonl").string();
    const auto releases = (fixture / "lease_releases.jsonl").string();
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.resetQueue({makeExtTrack(id, "track-hires")});

    player.playAt(0);
    NT_TRY_COMPARE(readJsonl(resolves).size(), 1);
    QualityPolicy cd{QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 16}};
    player.setQualityPolicy(cd);
    NT_VERIFY(touchFile((fixture / "complete-resolve").string()));
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(backend->playUrls.size(), 1);
    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 16);
    NT_TRY_VERIFY(std::ranges::any_of(readJsonl(releases), [](const auto &row) {
        return nj::getString(row, "lease") == "lease-1";
    }));

    player.togglePlayPause();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    const std::string session = player.currentPlaybackSessionId();
    player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 24}});
    player.play();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(backend->playUrls.size(), 2);
    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 24);
    NT_COMPARE(player.currentPlaybackSessionId(), session);
}

void ExtensionLeasesReportingTest::nativeDelayedServiceSource_data()
{
    nt::addRow("revoke-held", false, false, false, false, true);
    nt::addRow("supersede-held", false, true, false, false, true);
    nt::addRow("supersede-preroll", true, true, false, false, true);
    nt::addRow("revoke-after-endpoint-loss", true, false, true, false, true);
    nt::addRow("expired-direct-return", false, false, false, true, true);
    nt::addRow("expired-shared-return-without-lease", true, false, true, true, false);
}

void ExtensionLeasesReportingTest::nativeDelayedServiceSource()
{
    const auto [outputAvailableVal, changeQuality, sharedEndpointLoss, expiresWhileHeld, grantLease] =
        nt::fetch<bool, bool, bool, bool, bool>();
    bool outputAvailable = outputAvailableVal;
    const std::string id = "example.delayed";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    std::vector<std::string> grants{"connections"};
    if (grantLease) grants.push_back("lease");
    NT_VERIFY(fx.enableAndConnect(id, grants));
    nt::TestTcpServer origin;
    NT_VERIFY(origin.listen());
    const auto wav = readRawFile((fs::path(fx.paths.dataRoot) / (id + "/fixture.wav")).string());
    NT_VERIFY(!wav.empty());
    NT_VERIFY(touchFile((fs::path(fx.stateDir(id)) / ("fixture-http")).string(), std::to_string(origin.serverPort())));
    std::vector<std::string> opened;
    std::vector<std::unique_ptr<nt::TestSocket>> sockets;
    nt::TestSocket *audioRequest = nullptr;
    origin.onNewConnection([&] {
        auto owned = origin.nextPendingConnection();
        if (!owned) return;
        nt::TestSocket *socket = owned.get();
        sockets.push_back(std::move(owned));
        socket->onDisconnected([&audioRequest, socket] {
            if (audioRequest == socket) audioRequest = nullptr;
        });
        socket->onReadyRead([&, socket] {
            if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
            const std::string req = socket->readAll();
            const std::size_t sp1 = req.find(' ');
            const std::size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req.find(' ', sp1 + 1);
            const std::string path = (sp1 != std::string::npos && sp2 != std::string::npos)
                ? req.substr(sp1 + 1, sp2 - sp1 - 1) : std::string();
            opened.push_back(path);
            if (path.find("/native-delayed/2/") != std::string::npos) audioRequest = socket;
        });
    });

    const bool startsInPreroll = outputAvailable;
    auto *backend = new GStreamerPlaybackBackend;
    PlaybackProfile profile;
    profile.mode = "bit-perfect";
    backend->setProfile(profile);
    backend->setDirectDeviceCheck([&](const auto &, const auto &) {
        return PlaybackBackend::DirectDevice{outputAvailable, "hw:0", "Fixture"};
    });
    std::int64_t clock = currentEpochMs();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.setClock([&] { return clock; });
    const int initialDepth = grantLease ? 16 : 24;
    player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = initialDepth}});
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy finished(backend->finished);
    player.resetQueue({makeExtTrack(id, "native-delayed")});
    player.playAt(0);
    NT_TRY_VERIFY(backend->hasSource());
    if (startsInPreroll) {
        NT_TRY_COMPARE(opened.size(), 1);
        NT_VERIFY(opened.front().find("/native-delayed/1/" + std::to_string(initialDepth)) != std::string::npos);
    } else {
        NT_COMPARE(backend->state(), PlaybackBackend::State::Buffering);
        NT_VERIFY(opened.empty());
    }
    const std::string endpoint = "fixture-shared-endpoint";
    if (sharedEndpointLoss) {
        // Send the endpoint transition through the production callbacks while
        // the real playbin uses the silent test sink.
        backend->m_sinkFactory = "pipewiresink";
        backend->m_profile.mode = "shared";
        backend->m_profile.sharedEndpoint = endpoint;
        backend->m_profile.sharedEndpointFallback = false;
        backend->handleEndpointRemoved(endpoint);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Buffering);
    }
    const std::string session = player.currentPlaybackSessionId();
    NT_VERIFY(!session.empty());
    const auto storedStart = nj::parseJsonObject(outboxQuery(fx.paths.outboxPath,
        "SELECT payload FROM events WHERE extension_id=? AND session=? AND event_seq=1", {id, session}).toBytes()).value_or(nj::Json::object());
    NT_COMPARE(nj::getString(storedStart, "kind"), "started");
    if (expiresWhileHeld) {
        NT_COMPARE(player.activeSource().lease.valid(), grantLease);
        clock = player.activeSource().expiresAtMs + 1;
        // The producer of the next handle uses wall time. Only the old
        // handle's expiry needs the advanced clock at the reopen boundary.
        backend->serviceSourceOpenBlocked.connect([&](std::int64_t, bool) {
            clock = currentEpochMs();
        });
    } else if (changeQuality) {
        player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 24}});
    } else {
        fx.callAction(id, "invalidate-lease", {{"lease", "lease-1"}});
        NT_TRY_VERIFY(!player.activeSource().lease.valid());
    }
    outputAvailable = true;
    if (sharedEndpointLoss) backend->handleEndpointAdded(endpoint);
    else backend->retryDirectDevice();
    if (!expiresWhileHeld) {
        NT_WAIT(100);
        NT_COMPARE(opened.size(), startsInPreroll ? 1 : 0);
        NT_VERIFY(!audioRequest);
        NT_VERIFY(!backend->hasSource());
        NT_COMPARE(finished.size(), 0);
        player.play();
    }
    NT_TRY_VERIFY(audioRequest);
    NT_COMPARE(opened.size(), startsInPreroll ? 2 : 1);
    const auto rendition = std::to_string(changeQuality ? 24 : initialDepth);
    NT_VERIFY(opened.back().find("/native-delayed/2/" + rendition) != std::string::npos);
    NT_COMPARE(player.activeSource().lease.leaseId, grantLease ? std::string("lease-2") : std::string());
    NT_COMPARE(player.currentPlaybackSessionId(), session);
    audioRequest->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: audio/wav\r\nContent-Length: "
                       + std::to_string(wav.size()) + "\r\n\r\n" + wav);
    audioRequest->disconnectFromHost();
    NT_TRY_COMPARE(finished.size(), 1);
    NT_TRY_COMPARE(outboxQuery(fx.paths.outboxPath,
        "SELECT ended FROM sessions WHERE extension_id=? AND session=?", {id, session}).toInt(), 1);
    NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT count(*) FROM sessions WHERE extension_id=?", {id}).toInt(), 1);
    const auto terminal = nj::parseJsonObject(outboxQuery(fx.paths.outboxPath,
        "SELECT payload FROM sessions WHERE extension_id=? AND session=?", {id, session}).toBytes()).value_or(nj::Json::object());
    NT_COMPARE(nj::getString(terminal, "kind"), "ended");
    NT_COMPARE(nj::getString(terminal, "reason"), "natural");
}

void ExtensionLeasesReportingTest::lateResolveReservesReleaseAtProcessLimit()
{
    const std::string id = "example.late-resolve";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "duplicate-late-success"));
    auto manifest = ExtensionManifestReader::read(
        (fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string(), {});
    NT_VERIFY(manifest.valid);
    manifest.status.granted = manifest.status.capabilities;
    manifest.status.granted.push_back("lease");
    manifest.status.granted.push_back("connections");
    ExtensionProcess process(manifest, fx.filePath("data"),
                             fx.filePath("state"),
                             fx.filePath("cache"));
    const ExtensionConnectionRef scope{std::string(32, '1'), 7};
    process.requested = [&](const auto &method, const auto &, const auto &, auto reply) {
        if (method == "connections.open") reply(scope.toJson(), {});
        else reply({}, "unknown_method");
    };
    NT_VERIFY(process.start());
    NT_TRY_VERIFY(process.ready());
    NT_TRY_COMPARE(readJsonl(fx.filePath("state/connections.jsonl")).size(), 1);
    auto params = scope.toJson();
    params["item"] = "held";
    params["occurrence"] = "synthetic-occurrence";
    int terminal = 0;
    std::string timedOut, reentrant;
    process.request(1, "media.resolve", params, 100, [&](auto result) {
        ++terminal;
        timedOut = result.error.code;
        process.request(17, "media.resolve", params, 2000, [&](auto again) { reentrant = again.error.code; });
    });
    for (int i = 2; i <= 16; ++i)
        process.request(i, "fixture.fill", {}, 2000, [](auto) {});
    // Drive the actual process wire read past the deadline before the Qt timeout
    // event runs, so the late success itself retires the caller.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    NT_VERIFY(touchFile(fx.filePath("state/complete-resolve")));
    NT_VERIFY(process.waitForReadyRead(1000));
    NT_COMPARE(terminal, 1);
    NT_COMPARE(timedOut, "timeout");
    const auto releases = fx.filePath("state/lease_releases.jsonl");
    NT_TRY_COMPARE(readJsonl(releases).size(), 1);
    NT_COMPARE(reentrant, "extension_busy");
    const auto release = readJsonl(releases).front();
    NT_COMPARE(nj::getString(release, "lease"), "lease-1");
    NT_COMPARE(nj::getString(release, "occurrence"), "synthetic-occurrence");
    NT_COMPARE(ExtensionConnectionRef::read((release)), std::optional{scope});
    NT_TRY_VERIFY(process.idle());
    std::string laterLease;
    process.request(18, "media.resolve", params, 2000, [&](auto result) {
        if (result.ok()) laterLease = nj::getString(*result.value, "lease");
    });
    NT_TRY_COMPARE(laterLease, "lease-2");
    NT_COMPARE(terminal, 1);
    NT_COMPARE(readJsonl(releases).size(), 1);
}

void ExtensionLeasesReportingTest::nativeAdvanceRequiresDurableStart()
{
    const std::string id = "example.native-advance";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "expire-check"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy skipped(player.trackStartSkipped);
    nt::SignalSpy preparedStarted(backend->preparedTrackStarted);
    const auto resolves = (fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string();
    const auto run = [&] {
        player.resetQueue({makeExtTrack(id, "native-first"), makeExtTrack(id, "native-second")});
        player.playAt(0);
    };
    run();
    NT_TRY_VERIFY(player.currentTrack().path.ends_with("/native-second"));
    NT_COMPARE(preparedStarted.size(), 0);
    NT_VERIFY(std::ranges::any_of(readJsonl(resolves), [](const auto &row) {
        return nj::getString(row, "item") == "native-second"
            && nj::getString(row, "purpose") == "revalidate";
    }));
    player.stop();

    // A write-only fault installed after the worker initialized permits the
    // first stream and the successor resolve. The successor cannot open.
    NT_VERIFY(outboxQuery(fx.paths.outboxPath, R"(CREATE TRIGGER reject_second_start BEFORE INSERT ON events
        WHEN json_extract(NEW.payload,'$.kind')='started'
         AND json_extract(NEW.payload,'$.item')='native-second'
        BEGIN SELECT RAISE(ABORT,'fixture write fault'); END)").isValid());
    run();
    NT_TRY_COMPARE(skipped.size(), 1);
    NT_COMPARE(preparedStarted.size(), 0);
    NT_VERIFY(player.currentTrack().path.ends_with("/native-first"));
    NT_VERIFY(!backend->hasSource());
    NT_VERIFY(!fx.host->isStorageHealthy());
}

// Claim: a start that could not be saved refuses service playback only while the
// store refuses writes. Rejects needing a restart once writes succeed again.
void ExtensionLeasesReportingTest::refusedReportStoreIsUsedAgainOnceItAcceptsWrites()
{
    const std::string id = "example.store-recovers";
    HostFixture fx;
    fx.timing.maintenanceMs = 50;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    {
        auto writer = nj::SqliteDb::open(fs::path(fx.paths.outboxPath));
        NT_VERIFY(writer.has_value());
        NT_VERIFY(writer->exec("BEGIN IMMEDIATE").has_value());
        player.resetQueue({makeExtTrack(id, "while-refused")});
        player.playAt(0);
        NT_VERIFY(nt::waitFor([&] { return !fx.host->isStorageHealthy(); }, 8000));
        NT_VERIFY(!fx.host->canAdmitReportablePlayback(id));
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(writer->exec("ROLLBACK").has_value());
    }

    NT_VERIFY(nt::waitFor([&] { return fx.host->isStorageHealthy(); }, 8000));
    NT_VERIFY(nj::getString(fx.host->handleIpc("extensions-status", nj::Json::object()), "storage_error").empty());
    player.resetQueue({makeExtTrack(id, "after-recovery")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    NT_VERIFY(player.currentTrack().path.ends_with("/after-recovery"));
}

void ExtensionLeasesReportingTest::nativeLoopbackDeliveryRefusesRedirects()
{
    const std::string id = "example.loopback";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "timing"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const auto wav = readRawFile((fs::path(fx.paths.dataRoot) / (id + "/fixture.wav")).string());
    NT_VERIFY(!wav.empty());

    nt::TestTcpServer origin, redirected;
    NT_VERIFY(origin.listen());
    NT_VERIFY(redirected.listen());
    int requests = 0;
    int redirects = 0;
    std::vector<std::unique_ptr<nt::TestSocket>> originSockets;
    origin.onNewConnection([&] {
        auto owned = origin.nextPendingConnection();
        if (!owned) return;
        nt::TestSocket *socket = owned.get();
        originSockets.push_back(std::move(owned));
        socket->onReadyRead([&, socket] {
            if (socket->bytesAvailable() < 4 || socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
            const auto request = socket->readAll();
            ++requests;
            if (request.find("/native-redirect") != std::string::npos) {
                ++redirects;
                socket->write("HTTP/1.1 302 Found\r\nConnection: close\r\nContent-Length: 0\r\nLocation: http://127.0.0.1:"
                              + std::to_string(redirected.serverPort()) + "/track.wav\r\n\r\n");
            } else {
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\n\r\n" + wav);
            }
            socket->disconnectFromHost();
        });
    });
    NT_VERIFY(touchFile((fs::path(fx.stateDir(id)) / ("fixture-http")).string(), std::to_string(origin.serverPort())));
    const nt::ScopedEnv proxyEnv("http_proxy", "http://127.0.0.1:" + std::to_string(redirected.serverPort()));
    int prohibited = 0;
    redirected.onNewConnection([&] { ++prohibited; });
    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy errors(backend->errorOccurred);
    nt::SignalSpy finished(backend->finished);
    player.resetQueue({makeExtTrack(id, "native-http")});
    player.playAt(0);
    NT_TRY_COMPARE(finished.size(), 1);
    NT_COMPARE(errors.size(), 0);
    NT_VERIFY(requests >= 1);
    player.resetQueue({makeExtTrack(id, "native-redirect")});
    player.playAt(0);
    NT_TRY_VERIFY(!errors.empty());
    NT_VERIFY(redirects >= 1);
    NT_COMPARE(prohibited, 0);
}

void ExtensionLeasesReportingTest::activeLoopbackLeaseSurvivesIdleTimeout()
{
    const std::string id = "example.loopback-idle";
    HostFixture fx;
    fx.timing.maintenanceMs = 25;
    fx.timing.idleMs = 180;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    auto *backend = new FakeBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    player.resetQueue({makeExtTrack(id, "track-gateway")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    NT_COMPARE(player.activeSource().deliveryKind, "loopback-gateway");
    NT_VERIFY(player.activeSource().lease.valid());

    // Pause and wait beyond idleMs: active lease must keep the loopback gateway process alive.
    player.togglePlayPause();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    NT_WAIT(420);
    NT_COMPARE(fx.stateOf(id), std::optional{ExtensionStatus::State::Ready});

    // Stopping releases the lease and allows the idle timer to reclaim the extension cleanly.
    player.stop();
    NT_VERIFY(nt::waitFor([&] { return fx.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
}

void ExtensionLeasesReportingTest::loopbackGatewayRangeSeeking()
{
    const std::string id = "example.loopback-range";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const auto wav = readRawFile((fs::path(fx.paths.dataRoot) / (id + "/fixture.wav")).string());
    NT_VERIFY(wav.size() > 64);

    nt::TestTcpServer origin, decoy;
    NT_VERIFY(origin.listen());
    NT_VERIFY(decoy.listen());
    int requests = 0;
    int rangeRequests = 0;
    std::vector<std::unique_ptr<nt::TestSocket>> originSockets;
    origin.onNewConnection([&] {
        auto owned = origin.nextPendingConnection();
        if (!owned) return;
        nt::TestSocket *socket = owned.get();
        originSockets.push_back(std::move(owned));
        socket->onReadyRead([&, socket] {
            if (socket->bytesAvailable() < 4 || socket->peek(8192).find("\r\n\r\n") == std::string::npos) return;
            const auto request = socket->readAll();
            ++requests;
            const std::size_t total = wav.size();
            std::size_t start = 0;
            std::size_t end = total - 1;
            bool partial = false;
            std::size_t pos = 0;
            while (pos < request.size()) {
                const std::size_t nl = request.find('\n', pos);
                const std::string line = trimAscii(nl == std::string::npos
                    ? std::string_view(request).substr(pos)
                    : std::string_view(request).substr(pos, nl - pos));
                pos = (nl == std::string::npos) ? request.size() : nl + 1;
                const std::string low = toLowerAscii(line);
                if (low.starts_with("range: bytes=")) {
                    const std::string spec = line.substr(13);
                    const std::size_t dash = spec.find('-');
                    if (dash != std::string::npos) {
                        const std::string startStr = spec.substr(0, dash);
                        char *endp = nullptr;
                        const long long parsedStart = std::strtoll(startStr.c_str(), &endp, 10);
                        if (endp != startStr.c_str() && *endp == '\0' && parsedStart >= 0
                            && static_cast<std::size_t>(parsedStart) < total) {
                            start = static_cast<std::size_t>(parsedStart);
                            const std::string endStr = spec.substr(dash + 1);
                            if (!endStr.empty()) {
                                char *endp2 = nullptr;
                                const long long parsedEnd = std::strtoll(endStr.c_str(), &endp2, 10);
                                if (endp2 != endStr.c_str() && *endp2 == '\0'
                                    && parsedEnd >= parsedStart
                                    && static_cast<std::size_t>(parsedEnd) < total) {
                                    end = static_cast<std::size_t>(parsedEnd);
                                }
                            }
                            partial = true;
                            ++rangeRequests;
                        }
                    }
                }
            }
            const std::string slice = wav.substr(start, end - start + 1);
            if (partial) {
                socket->write("HTTP/1.1 206 Partial Content\r\nConnection: close\r\nAccept-Ranges: bytes\r\n"
                              "Content-Type: audio/wav\r\nContent-Range: bytes "
                              + std::to_string(start) + "-" + std::to_string(end) + "/"
                              + std::to_string(total) + "\r\nContent-Length: "
                              + std::to_string(slice.size()) + "\r\n\r\n" + slice);
            } else {
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nAccept-Ranges: bytes\r\n"
                              "Content-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(slice.size()) + "\r\n\r\n" + slice);
            }
            socket->disconnectFromHost();
        });
    });

    NT_VERIFY(touchFile((fs::path(fx.stateDir(id)) / ("fixture-http")).string(), std::to_string(origin.serverPort())));
    const nt::ScopedEnv proxyEnv("http_proxy", "http://127.0.0.1:" + std::to_string(decoy.serverPort()));
    int prohibited = 0;
    decoy.onNewConnection([&] { ++prohibited; });

    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy errors(backend->errorOccurred);
    nt::SignalSpy finished(backend->finished);
    bool sawPlaying = false;
    auto playingConn = backend->stateChanged.connectScoped([&](PlaybackBackend::State st) {
        if (st == PlaybackBackend::State::Playing) sawPlaying = true;
    });

    player.resetQueue({makeExtTrack(id, "native-http")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return sawPlaying && backend->state() == PlaybackBackend::State::Playing; }, 5000));
    player.seekTo(50);
    NT_TRY_COMPARE(finished.size(), std::size_t{1});
    NT_COMPARE(errors.size(), std::size_t{0});
    NT_VERIFY(requests >= 1);
    NT_COMPARE(prohibited, 0);
}

void ExtensionLeasesReportingTest::nativeShutdownCorrelatesAcceptedHistory()
{
    const std::string id = "example.shutdown-history";
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }
    NT_VERIFY(fx.addE1b(id));
    auto *backend = new FakeBackend;
    AppCore app(std::move(stores), backend, nullptr);
    auto *host = app.extensionHost();
    NT_TRY_VERIFY(host->isStorageHealthy());
    NT_VERIFY(host->setEnabled(id, true, false, {"lease"}));
    app.player()->resetQueue({makeExtTrack(id, "correlated")});
    app.player()->playAt(0);
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    const auto session = app.player()->currentPlaybackSessionId();
    NT_VERIFY(!session.empty());

    auto release = std::make_shared<std::counting_semaphore<>>(0);
    app.historyWriter()->write([release](auto &) -> std::int64_t { return release->try_acquire_for(std::chrono::milliseconds(2500)) ? 0 : -1; });
    app.listenTracker()->listenReached(app.player()->currentTrack(), currentEpochSecs());
    std::optional<bool> clean;
    app.beginShutdown([&](bool ok) { clean = ok; }, std::chrono::milliseconds(3000));
    NT_VERIFY(!clean.has_value());
    (void)nj::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(75), [release] { release->release(); });
    NT_TRY_VERIFY(clean.has_value());
    NT_VERIFY(*clean);
    NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT session FROM session_listens").toString(), session);
    NT_VERIFY(outboxQuery(fx.paths.outboxPath, "SELECT listen_id FROM session_listens").toString().starts_with("legacy:"));
}

void ExtensionLeasesReportingTest::selectedHistoryRecoversCommittedSessionCorrelation()
{
    const std::string id = "example.selected-history";
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }
    NT_VERIFY(fx.addE1b(id));
    const auto generation = GenerationId::mint();
    const auto path = HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(path);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        NT_TRY_VERIFY(ready.has_value());
        NT_VERIFY(*ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        NT_TRY_VERIFY(closed);
    }

    const auto historyFile = selectedDatabase(stores.profile(), generation, "history.sqlite");
    const auto acceptedHistory = historyFile + ".accepted";
    std::string priorWitness;
    NT_VERIFY(!readRawFile(acceptedHistory).empty());
    const std::string stageCount = "SELECT count(*) FROM scrobble_meta WHERE key LIKE 'session-listen/%'";
    const std::string pendingCount = "SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'";
    const std::string mappingCount = "SELECT count(*) FROM session_listens";
    std::string playbackSession, connection, occurrence, listen, deliveryFile;
    ScrobbleDeliveryPath deliveryPath;
    WitnessFault witness(historyFile);
    const auto backend = [] { return new FakeBackend; };
    {
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        nt::SignalSpy environment(runtime.environmentReady);
        nt::SignalSpy stopped(runtime.stopped);
        runtime.start(stores, generation);
        NT_TRY_VERIFY(runtime.isReady());
        deliveryPath = environment.arg<0>(0).scrobbleDelivery;
        deliveryFile = deliveryPath.file.path();
        auto *app = runtime.inlineRuntime();
        NT_VERIFY(app);
        auto *host = app->extensionHost();
        NT_TRY_VERIFY(host->isStorageHealthy());
        NT_VERIFY(host->setEnabled(id, true, false, {"connections", "lease"}));
        NT_VERIFY(nj::getBool(
            host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id}}), "ok"));
        NT_TRY_VERIFY(std::ranges::any_of(host->extensions(), [&](const auto &extension) {
            return extension.id == id && std::ranges::any_of(extension.connections, [](const auto &account) {
                return account.connected;
            });
        }));
        app->player()->resetQueue({makeExtTrack(id, "selected")});
        app->player()->playAt(0);
        NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
        playbackSession = app->player()->currentPlaybackSessionId();
        connection = app->player()->activeSource().connectionId;
        occurrence = app->player()->currentTrack().queueOccurrenceId;
        NT_VERIFY(!playbackSession.empty() && !connection.empty());

        NT_VERIFY(witness.block());
        // Startup and playback can commit before the fault. Compare with the
        // exact accepted witness that the fault displaced, before the listen.
        priorWitness = readRawFile(acceptedHistory + ".saved");
        NT_VERIFY(!priorWitness.empty());
        NT_COMPARE(outboxQuery(historyFile, "SELECT count(*) FROM ops_command WHERE kind='native-listen'").toInt(), 0);
        nt::SignalSpy notices(app->notice);
        app->listenTracker()->listenReached(app->player()->currentTrack(), 1700000100);
        NT_TRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
            return std::get<0>(args).starts_with("Listening history write failed");
        }));
        listen = outboxQuery(historyFile, "SELECT listen_id FROM ops_command WHERE kind='native-listen'").toString();
        NT_VERIFY(listen.starts_with("listen_"));
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 0);
        NT_COMPARE(outboxQuery(deliveryFile, stageCount).toInt(), 0);
        NT_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 1);
        {
            const auto snapshot = HistoryStore::open(*path);
            NT_VERIFY(snapshot);
            const auto row = snapshot->find(listen);
            NT_VERIFY(row && *row);
            const auto &body = (*row)->body;
            const std::string_view portable(reinterpret_cast<const char *>(body.data()), body.size());
            NT_VERIFY(portable.find(playbackSession) == std::string_view::npos);
            NT_VERIFY(portable.find(connection) == std::string_view::npos);
        }
        runtime.shutdown();
        NT_TRY_COMPARE(stopped.size(), 1);
        NT_VERIFY(!stopped.arg<0>(0));
    }
    NT_VERIFY(witness.restore());
    NT_COMPARE(readRawFile(acceptedHistory), priorWitness);

    // A staged association without a native receipt has no delivery effect.
    {
        ScrobbleDeliveryStore delivery(deliveryPath);
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.stageSessionListen({TypeId::mint("listen").format(),
            id, "rejected-session", {}, {}, connection}));
    }
    NT_VERIFY(outboxQuery(fx.paths.outboxPath, R"(CREATE TRIGGER reject_mapping BEFORE INSERT ON session_listens
        BEGIN SELECT RAISE(ABORT,'fixture correlation write fault'); END)").isValid());
    for (int restart = 0; restart < 3; ++restart) {
        const bool outboxFault = restart == 0;
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        nt::SignalSpy stopped(runtime.stopped);
        nt::SignalSpy notices(runtime.notice);
        runtime.start(stores, generation);
        NT_TRY_VERIFY(runtime.isReady());
        NT_VERIFY(readRawFile(acceptedHistory) != priorWitness);
        if (outboxFault) {
            NT_TRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
                return std::get<0>(args).starts_with("Listening history write failed");
            }));
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 0);
            NT_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 1);
        } else {
            NT_TRY_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 1);
            NT_TRY_COMPARE(outboxQuery(deliveryFile, stageCount).toInt(), 0);
            NT_TRY_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 0);
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT session FROM session_listens").toString(), playbackSession);
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT listen_id FROM session_listens").toString(), listen);
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT connection_id FROM session_listens").toString(), connection);
            NT_COMPARE(outboxQuery(historyFile, "SELECT count(*) FROM ops_command WHERE kind='native-listen'").toInt(), 1);
        }
        runtime.shutdown();
        NT_TRY_COMPARE(stopped.size(), 1);
        if (outboxFault) NT_VERIFY(outboxQuery(fx.paths.outboxPath, "DROP TRIGGER reject_mapping").isValid());
        if (restart == 1) {
            // The outbox may have committed before the pending row could be retired.
            // Replay the committed association exactly. The service track
            // can already have a held recording when the listen is written.
            const auto recording = outboxQuery(fx.paths.outboxPath,
                "SELECT recording_id FROM session_listens");
            NT_VERIFY(recording.isValid());
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT occurrence_id FROM session_listens").toString(), occurrence);
            ScrobbleDeliveryStore delivery(deliveryPath);
            NT_VERIFY(delivery.stageSessionListen({listen, id, playbackSession,
                recording.toString(), occurrence, connection}));
        }
    }
}

void ExtensionLeasesReportingTest::selectedHistoryOwnsTheListen_data()
{
    nt::addRow("metadata-fault-without-report-grant", false, false);
    nt::addRow("metadata-fault-after-durable-report-start", true, false);
    nt::addRow("history-refuses-before-commit", true, true);
}

void ExtensionLeasesReportingTest::selectedHistoryOwnsTheListen()
{
    const auto [grantReports, refuseHistory] = nt::fetch<bool, bool>();
    const std::string id = "example.native-listen";
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }
    std::vector<std::string> required{"actions", "media.resolve"};
    if (grantReports) required.push_back("playback.report");
    NT_VERIFY(fx.addE1b(id, {}, required));
    const auto generation = GenerationId::mint();
    const auto path = HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(path);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        NT_TRY_VERIFY(ready && *ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        NT_TRY_VERIFY(closed);
    }

    const auto historyFile = selectedDatabase(stores.profile(), generation, "history.sqlite");
    const std::string count = "SELECT count(*) FROM ops_command WHERE kind='native-listen'";
    const std::string first = "SELECT listen_id FROM ops_command WHERE kind='native-listen'";
    const std::string mappings = "SELECT count(*) FROM session_listens";
    const std::string pending = "SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'";
    const std::string writeFault = "SELECT count(*) FROM sqlite_master WHERE name='refuse_session_stage'";
    const auto backend = [] { return new FakeBackend; };
    std::string delivery, listen, session, connection;
    {
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        nt::SignalSpy environment(runtime.environmentReady);
        nt::SignalSpy stopped(runtime.stopped);
        runtime.start(stores, generation);
        NT_TRY_VERIFY(runtime.isReady());
        delivery = environment.arg<0>(0).scrobbleDelivery.file.path();
        auto *app = runtime.inlineRuntime();
        auto *host = app->extensionHost();
        NT_TRY_VERIFY(host->isStorageHealthy());
        NT_VERIFY(host->setEnabled(id, true, false, {"connections"}));
        NT_VERIFY(nj::getBool(
            host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id}}), "ok"));
        NT_TRY_VERIFY(std::ranges::any_of(host->extensions(), [&](const auto &extension) {
            return extension.id == id && std::ranges::any_of(extension.connections, [](const auto &account) {
                return account.connected;
            });
        }));
        app->player()->resetQueue({makeExtTrack(id, "selected")});
        app->player()->playAt(0);
        NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
        auto *transport = static_cast<FakeBackend *>(app->backend());
        transport->advancePosition(1);
        transport->advancePosition(2);
        session = app->player()->currentPlaybackSessionId();
        connection = app->player()->activeSource().connectionId;
        NT_VERIFY(!session.empty() && !connection.empty());
        NT_VERIFY(!app->player()->activeSource().lease.valid());
        NT_VERIFY(outboxQuery(delivery, R"(CREATE TRIGGER refuse_session_stage BEFORE INSERT ON scrobble_meta
            WHEN NEW.key LIKE 'session-listen/%'
            BEGIN SELECT RAISE(ABORT,'fixture metadata write failure'); END)").isValid());

        sqlite3 *writer = nullptr;
        const auto releaseLock = nt::makeScopeGuard([&] { if (writer) sqlite3_close(writer); });
        if (refuseHistory) {
            NT_COMPARE(sqlite3_open_v2(historyFile.c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            NT_COMPARE(sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        }
        nt::SignalSpy notices(app->notice);
        app->listenTracker()->listenReached(app->player()->currentTrack(), 1700000100);
        if (refuseHistory) {
            NT_TRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
                return std::get<0>(args).starts_with("Listening history write failed");
            }));
        } else {
            NT_TRY_COMPARE(outboxQuery(historyFile, count).toInt(), 1);
            listen = outboxQuery(historyFile, first).toString();
            NT_VERIFY(listen.starts_with("listen_"));
        }
        runtime.shutdown();
        // Each write of the close waits for the lock.
        NT_TRY_COMPARE_WITH_TIMEOUT(stopped.size(), 1, 20000);
        NT_COMPARE(stopped.arg<0>(0), !refuseHistory);
        if (refuseHistory) NT_COMPARE(sqlite3_exec(writer, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
    nt::SignalSpy stopped(runtime.stopped);
    runtime.start(stores, generation);
    NT_TRY_VERIFY(runtime.isReady());
    NT_COMPARE(outboxQuery(delivery, writeFault).toInt(), 1);
    NT_COMPARE(outboxQuery(historyFile, count).toInt(), refuseHistory ? 0 : 1);
    if (!refuseHistory) NT_COMPARE(outboxQuery(historyFile, first).toString(), listen);
    NT_COMPARE(outboxQuery(historyFile, pending).toInt(), 0);
    NT_COMPARE(outboxQuery(fx.paths.outboxPath, mappings).toInt(), grantReports && !refuseHistory ? 1 : 0);
    if (grantReports && !refuseHistory) {
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT listen_id FROM session_listens").toString(), listen);
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT session FROM session_listens").toString(), session);
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT connection_id FROM session_listens").toString(), connection);
    }
    runtime.shutdown();
    NT_TRY_COMPARE(stopped.size(), 1);
    NT_VERIFY(stopped.arg<0>(0));
}


NT_MAIN(ExtensionLeasesReportingTest)
