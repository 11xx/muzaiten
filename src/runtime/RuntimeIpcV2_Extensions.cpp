#include "runtime/RuntimeIpcV2Internal.h"
#include "domain/CoreStore.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "native/Json.h"

namespace muzaiten::runtime_ipc_detail {

void wipeString(std::string &text)
{
    if (!text.empty()) {
        auto *ptr = reinterpret_cast<volatile unsigned char *>(text.data());
        const std::size_t byteCount = text.size();
        for (std::size_t i = 0; i < byteCount; ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    text.clear();
}

std::string vaultBackendRpcName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return "keyring";
    case ExtensionSecretBackend::SessionMemory: return "memory";
    case ExtensionSecretBackend::Passphrase: return "passphrase";
    }
    return "keyring";
}

std::optional<ExtensionSecretBackend> parseVaultBackend(std::string_view name)
{
    const std::string lower = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(name));
    if (lower == "keyring") return ExtensionSecretBackend::Keyring;
    if (lower == "passphrase") return ExtensionSecretBackend::Passphrase;
    if (lower == "memory" || lower == "session-memory"
        || lower == "session_memory") {
        return ExtensionSecretBackend::SessionMemory;
    }
    return std::nullopt;
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

using muzaiten::native::Json;
namespace nj = muzaiten::native;

using muzaiten::runtime_ipc_detail::catalogueResultToJson;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mintUuidString;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseVaultBackend;
using muzaiten::runtime_ipc_detail::subjectKindName;
using muzaiten::runtime_ipc_detail::vaultBackendRpcName;
using muzaiten::runtime_ipc_detail::wipeString;

std::optional<ExtensionCatalogue::SubjectKind> parseSubjectKind(const std::string &name)
{
    using ExtensionCatalogue::SubjectKind;
    const std::string lower = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(name));
    if (lower == "track") return SubjectKind::Track;
    if (lower == "recording") return SubjectKind::Recording;
    if (lower == "release" || lower == "album") return SubjectKind::Release;
    if (lower == "release_group" || lower == "release-group") return SubjectKind::ReleaseGroup;
    if (lower == "artist") return SubjectKind::Artist;
    if (lower == "work") return SubjectKind::Work;
    if (lower == "playlist") return SubjectKind::Playlist;
    if (lower == "genre") return SubjectKind::Genre;
    if (lower == "link") return SubjectKind::Link;
    return std::nullopt;
}

std::string reportedScopeName(ExtensionCatalogue::ReportedScope scope)
{
    switch (scope) {
    case ExtensionCatalogue::ReportedScope::Unspecified: return "unspecified";
    case ExtensionCatalogue::ReportedScope::Account: return "account";
    case ExtensionCatalogue::ReportedScope::Public: return "public";
    }
    return "unspecified";
}

std::string playabilityName(ExtensionCatalogue::Playability p)
{
    switch (p) {
    case ExtensionCatalogue::Playability::Unknown: return "unknown";
    case ExtensionCatalogue::Playability::Playable: return "playable";
    case ExtensionCatalogue::Playability::Unplayable: return "unplayable";
    }
    return "unknown";
}

template <typename T>
const T *factValue(const ExtensionCatalogue::Fact<T> &fact)
{
    return std::get_if<T>(&fact);
}

Json referenceToJson(const ExtensionCatalogue::Reference &ref)
{
    return Json{
        {"service", ref.service},
        {"item", ref.item},
        {"key", ref.key},
    };
}

Json catalogueItemToJson(const ExtensionCatalogue::Item &item)
{
    Json src = referenceToJson(item.source.ref);
    src["scope"] = reportedScopeName(item.source.reportedScope);

    Json obj = {
        {"source", std::move(src)},
        {"kind", subjectKindName(item.kind)},
        {"playable", playabilityName(item.playability())},
        {"deliverable", item.isDeliverable()},
        {"delivering_key", item.deliveringKey()},
    };

    if (!item.occurrenceKey.empty()) obj["occurrence_key"] = item.occurrenceKey;
    if (item.addedAtMs) obj["added_at_ms"] = static_cast<std::int64_t>(*item.addedAtMs);
    if (item.editable) obj["editable"] = *item.editable;
    if (const auto *title = factValue(item.fields.title)) obj["title"] = *title;
    if (const auto *name = factValue(item.fields.name)) obj["name"] = *name;
    if (const auto *rel = factValue(item.fields.released)) obj["released"] = *rel;
    if (const auto *origRel = factValue(item.fields.originalReleased)) obj["original_released"] = *origRel;
    if (const auto *ver = factValue(item.fields.version)) obj["version"] = *ver;
    if (const auto *dur = factValue(item.fields.durationMs)) obj["duration_ms"] = static_cast<std::int64_t>(*dur);
    if (const auto *exp = factValue(item.fields.explicitContent)) obj["explicit"] = *exp;
    if (const auto *sup = factValue(item.supplier)) obj["supplier"] = *sup;

    if (const auto *credits = factValue(item.fields.credits)) {
        Json arr = Json::array();
        std::string joined;
        for (const auto &c : *credits) {
            Json co = {{"name", c.name}};
            if (c.join) co["join"] = *c.join;
            if (c.artist) {
                Json a = referenceToJson(c.artist->ref);
                a["scope"] = reportedScopeName(c.artist->reportedScope);
                co["artist"] = std::move(a);
            }
            arr.push_back(std::move(co));
            joined += c.name;
            if (c.join) joined += *c.join;
        }
        obj["credits"] = std::move(arr);
        if (!joined.empty()) obj["artist"] = joined;
    }
    if (const auto *genres = factValue(item.fields.genres)) {
        obj["genres"] = nj::toJsonStringArray(std::vector<std::string>(genres->cbegin(), genres->cend()));
    }
    if (const auto *labels = factValue(item.fields.labels)) {
        obj["labels"] = nj::toJsonStringArray(std::vector<std::string>(labels->cbegin(), labels->cend()));
    }
    if (item.trackNumber) obj["track_number"] = *item.trackNumber;
    if (item.discNumber) obj["disc_number"] = *item.discNumber;
    if (!item.likeStatus.empty()) obj["like_status"] = item.likeStatus;

    if (item.artwork) {
        Json art = {
            {"ref", item.artwork->ref},
            {"handle", item.artwork->handle},
        };
        if (item.artwork->sha256) art["sha256"] = muzaiten::native::toHex(*item.artwork->sha256);
        if (item.artwork->width) art["width"] = *item.artwork->width;
        if (item.artwork->height) art["height"] = *item.artwork->height;
        if (item.artwork->provisional) art["provisional"] = true;
        obj["artwork"] = std::move(art);
    }
    if (item.release) {
        Json rel = {{"title", item.release->title}};
        if (item.release->ref) rel["ref"] = referenceToJson(*item.release->ref);
        obj["release"] = std::move(rel);
    }
    if (item.listing) {
        Json l = referenceToJson(item.listing->source.ref);
        l["scope"] = reportedScopeName(item.listing->source.reportedScope);
        l["playable"] = playabilityName(item.listing->playable);
        if (const auto *form = factValue(item.listing->form)) l["form"] = *form;
        if (!item.listing->identifiers.empty()) {
            l["identifiers"] = nj::toJsonStringArray(
                std::vector<std::string>(item.listing->identifiers.cbegin(), item.listing->identifiers.cend()));
        }
        if (const auto *qual = factValue(item.listing->quality)) {
            Json qa = Json::array();
            for (const auto &r : *qual) {
                Json ro = Json::object();
                if (r.codec) ro["codec"] = *r.codec;
                if (r.bitDepth) ro["bit_depth"] = static_cast<std::int64_t>(*r.bitDepth);
                if (r.sampleRateHz) ro["sample_rate_hz"] = static_cast<std::int64_t>(*r.sampleRateHz);
                if (r.channels) ro["channels"] = static_cast<std::int64_t>(*r.channels);
                if (r.bitrateKbps) ro["bitrate_kbps"] = static_cast<std::int64_t>(*r.bitrateKbps);
                qa.push_back(std::move(ro));
            }
            l["quality"] = std::move(qa);
        }
        obj["listing"] = std::move(l);
    }
    return obj;
}

Json componentToJson(const ExtensionCatalogue::Component &c)
{
    using K = ExtensionCatalogue::Component::Kind;
    using A = ExtensionCatalogue::Component::Action;
    std::string kindName = "text";
    switch (c.kind) {
    case K::Group: kindName = "group"; break;
    case K::Heading: kindName = "heading"; break;
    case K::Header: kindName = "header"; break;
    case K::Text: kindName = "text"; break;
    case K::List: kindName = "list"; break;
    case K::Grid: kindName = "grid"; break;
    case K::Action: kindName = "action"; break;
    }
    std::string actionName = "unavailable";
    switch (c.action) {
    case A::OpenDestination: actionName = "open_destination"; break;
    case A::Search: actionName = "search"; break;
    case A::Enqueue: actionName = "enqueue"; break;
    case A::PlayNext: actionName = "play_next"; break;
    case A::PlayNow: actionName = "play_now"; break;
    case A::Rate: actionName = "rate"; break;
    case A::Prefer: actionName = "prefer"; break;
    case A::Invoke: actionName = "invoke"; break;
    case A::Unavailable: actionName = "unavailable"; break;
    }

    Json obj = {
        {"kind", kindName},
        {"text", c.text},
    };
    if (!c.subtitle.empty()) obj["subtitle"] = c.subtitle;
    if (!c.target.empty()) obj["target"] = c.target;
    if (c.kind == K::Action) {
        obj["action"] = actionName;
        obj["action_index"] = c.actionIndex;
        if (c.actionRow >= 0) obj["action_row"] = c.actionRow;
        if (c.rating >= 0) obj["rating"] = c.rating;
        if (!c.preference.empty()) obj["preference"] = c.preference;
    }
    if (!c.rows.empty()) {
        Json rowsArr = Json::array();
        for (const int r : c.rows) rowsArr.push_back(r);
        obj["rows"] = std::move(rowsArr);
    }
    if (c.subject) {
        obj["subject"] = Json{
            {"row", c.subject->row},
            {"cover", c.subject->cover},
        };
    }
    if (!c.children.empty()) {
        Json childrenArr = Json::array();
        for (const auto &child : c.children) childrenArr.push_back(componentToJson(child));
        obj["children"] = std::move(childrenArr);
    }
    return obj;
}

} // namespace

namespace muzaiten::runtime_ipc_detail {

Json catalogueResultToJson(const std::string &routeId, std::uint64_t serial, const ExtensionCatalogue::Result &res)
{
    std::string modeName = "flat";
    switch (res.presentation.mode) {
    case ExtensionCatalogue::Presentation::Mode::Flat: modeName = "flat"; break;
    case ExtensionCatalogue::Presentation::Mode::Layout: modeName = "layout"; break;
    case ExtensionCatalogue::Presentation::Mode::Fallback: modeName = "fallback"; break;
    }
    Json comps = Json::array();
    for (const auto &c : res.presentation.components) comps.push_back(componentToJson(c));

    Json out = {
        {"route_id", routeId},
        {"serial", static_cast<std::int64_t>(serial)},
        {"collection_kind", res.collectionKind},
        {"ordering", res.ordering},
        {"session", Json{
            {"extension_id", res.session.extension},
            {"connection_id", res.session.connection.id},
            {"connection_generation", static_cast<std::int64_t>(res.session.connection.generation)},
            {"process_generation", static_cast<std::int64_t>(res.session.processGeneration)},
        }},
        {"presentation", Json{
            {"mode", modeName},
            {"components", std::move(comps)},
        }},
    };

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        out["kind"] = "page";
        Json items = Json::array();
        for (const auto &it : page->items) items.push_back(catalogueItemToJson(it));
        out["items"] = std::move(items);
        out["next_cursor"] = page->next;
        out["has_more"] = !page->next.empty();
        if (page->totalCount) out["total_count"] = *page->totalCount;
        else out["total_count"] = nullptr;
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        out["kind"] = "item";
        out["item"] = catalogueItemToJson(*rootItem);
        Json items = Json::array();
        for (const auto &it : res.detailItems) items.push_back(catalogueItemToJson(it));
        out["items"] = std::move(items);
        out["next_cursor"] = res.detailNext;
        out["has_more"] = !res.detailNext.empty();
        if (res.detailTotalCount) out["total_count"] = *res.detailTotalCount;
        else out["total_count"] = nullptr;
        out["detail_dynamic"] = res.detailDynamic;
    }
    return out;
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

std::string extensionIdFromArgs(const Json &args)
{
    std::string id = muzaiten::native::trimUnicode(nj::getString(args, "id"));
    if (id.empty()) {
        id = muzaiten::native::trimUnicode(nj::getString(args, "extension_id"));
    }
    return id;
}

std::string signInStateName(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return "idle";
    }
    switch (state) {
    case Pending: return "pending";
    case Finished: return "finished";
    case Cancelled: return "cancelled";
    case TimedOut: return "timed_out";
    case Unavailable: return "unavailable";
    case Failed: return "failed";
    case Invalidated: return "invalidated";
    }
    return "unavailable";
}

std::string signInStateMessage(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return {};
    }
    switch (state) {
    case Pending: return "Waiting for the extension's sign-in request.";
    case Finished: return "Sign-in interaction finished. Checking account readiness.";
    case Cancelled: return "Sign-in cancelled.";
    case TimedOut: return "Sign-in timed out.";
    case Unavailable: return "Native sign-in is unavailable for this connection.";
    case Failed: return "The extension could not complete sign-in.";
    case Invalidated: return "Sign-in ended because the extension or connection changed.";
    }
    return {};
}

Json serializeSignInView(const std::string &extensionId, const ExtensionSignIn::View &view, bool hasSession)
{
    using namespace ExtensionSignIn;
    const bool active = view.state == State::Pending;
    const bool done = hasSession && view.state != State::Pending;
    const bool succeeded = view.state == State::Finished;
    const std::string stateStr = signInStateName(view.state, hasSession);
    std::string stage = stateStr;
    std::string statusText = signInStateMessage(view.state, hasSession);
    std::string errorText;
    if (hasSession && (view.state == State::TimedOut || view.state == State::Unavailable
                       || view.state == State::Failed || view.state == State::Invalidated)) {
        errorText = statusText;
    }

    std::string message = statusText;
    std::string ticket;
    bool waiting = false;
    std::string promptKind;
    std::string actionLabel;
    std::string promptLabel;
    bool promptSecret = false;
    std::string inputKind;
    bool canAnswer = false;
    bool canLaunch = false;
    std::string launchUrl;
    std::string verificationUri;
    std::string userCode;
    Json choicesArr = Json::array();
    Json fieldsArr = Json::array();

    if (active && !view.prompt) {
        stage = "waiting";
    } else if (view.prompt) {
        const Prompt &prompt = *view.prompt;
        ticket = prompt.ticket;
        waiting = prompt.waiting;
        if (!prompt.purpose.empty()) {
            message = prompt.purpose;
        }
        if (std::holds_alternative<Confirm>(prompt.form)) {
            stage = "confirm";
            promptKind = "confirm";
            actionLabel = "Confirm";
            promptLabel = "Confirm";
            statusText = message;
            canAnswer = true;
        } else if (const auto *choose = std::get_if<Choose>(&prompt.form)) {
            stage = "choose";
            promptKind = "choose";
            actionLabel = "Continue";
            promptLabel = "Choose an option";
            statusText = message;
            canAnswer = true;
            for (const auto &opt : choose->options) {
                choicesArr.push_back(Json{
                    {"id", opt.id},
                    {"label", opt.label},
                });
            }
            fieldsArr.push_back(Json{
                {"id", "value"},
                {"label", promptLabel},
                {"kind", "choice"},
                {"masked", false},
                {"required", true},
                {"options", choicesArr},
            });
        } else if (const auto *open = std::get_if<OpenUrl>(&prompt.form)) {
            stage = "open_url";
            promptKind = "open_url";
            actionLabel = "Open browser";
            promptLabel = "Browser sign-in";
            launchUrl = open->url;
            verificationUri = launchUrl;
            const auto parsedOpen = muzaiten::native::parseUrl(open->url);
            const std::string openAuthority = parsedOpen ? parsedOpen->authority : open->url;
            statusText = std::format("Open {} in the browser?", openAuthority);
            canLaunch = true;
        } else if (std::holds_alternative<Loopback>(prompt.form)) {
            stage = prompt.waiting ? "loopback_waiting" : "loopback";
            promptKind = "loopback_wait";
            actionLabel = "Wait for callback";
            promptLabel = "Browser callback";
            statusText = prompt.waiting ? "Waiting for the browser callback." : message;
            canAnswer = !prompt.waiting;
        } else if (const auto *device = std::get_if<DeviceCode>(&prompt.form)) {
            stage = "device_code";
            promptKind = "device_code";
            actionLabel = "Open browser";
            promptLabel = "Device code";
            launchUrl = device->url;
            verificationUri = launchUrl;
            userCode = device->code;
            statusText = "Copy or note this code before opening the browser.";
            canLaunch = true;
        } else if (const auto *masked = std::get_if<MaskedInput>(&prompt.form)) {
            stage = "masked_input";
            promptKind = "masked_input";
            actionLabel = "Submit";
            inputKind = masked->credential;
            promptLabel = masked->credential == "password"
                ? "Password"
                : (masked->credential == "token"
                    ? "Access token"
                    : "One-time code");
            promptSecret = true;
            statusText = message;
            canAnswer = true;
            fieldsArr.push_back(Json{
                {"id", "value"},
                {"label", promptLabel},
                {"kind", inputKind},
                {"masked", true},
                {"required", true},
                {"max_bytes", 1024},
            });
        }
    }

    const std::string title = view.extensionName.empty()
        ? "Sign in"
        : std::format("Sign in to {}", view.extensionName);

    return Json{
        {"extension_id", extensionId},
        {"extension_name", view.extensionName},
        {"connection_id", view.connectionId},
        {"active", active},
        {"state", stateStr},
        {"stage", stage},
        {"title", title},
        {"message", message},
        {"status_text", statusText},
        {"error", errorText},
        {"done", done},
        {"succeeded", succeeded},
        {"ticket", ticket},
        {"waiting", waiting},
        {"prompt_kind", promptKind},
        {"action_label", actionLabel},
        {"prompt_label", promptLabel},
        {"prompt_secret", promptSecret},
        {"input_kind", inputKind},
        {"can_answer", canAnswer},
        {"can_launch", canLaunch},
        {"can_cancel", active},
        {"launch_url", launchUrl},
        {"verification_uri", verificationUri},
        {"user_code", userCode},
        {"choices", std::move(choicesArr)},
        {"fields", std::move(fieldsArr)},
    };
}

std::string vaultBackendDisplayName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return "OS keyring";
    case ExtensionSecretBackend::SessionMemory: return "Memory for this session";
    case ExtensionSecretBackend::Passphrase: return "Passphrase vault";
    }
    return "OS keyring";
}

std::string vaultResultName(ExtensionSecrets::Result result)
{
    using R = ExtensionSecrets::Result;
    switch (result) {
    case R::Ok: return "ok";
    case R::Missing: return "missing";
    case R::Locked: return "locked";
    case R::Denied: return "denied";
    case R::Unavailable: return "unavailable";
    case R::Busy: return "busy";
    case R::Cancelled: return "cancelled";
    case R::ReadOnly: return "read_only";
    case R::Damaged: return "damaged";
    case R::Unsupported: return "unsupported";
    case R::AuthenticationFailed: return "authentication_failed";
    case R::InvalidPassphrase: return "invalid_passphrase";
    case R::WrongProfile: return "wrong_profile";
    case R::Conflict: return "conflict";
    case R::VolatileDestination: return "volatile_destination";
    }
    return "unavailable";
}

std::string vaultStorageDescription(ExtensionSecretStatus status)
{
    if (status.backend == ExtensionSecretBackend::SessionMemory) {
        return "Stored in memory for this session only.";
    }
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked:
    case ExtensionSecretHealth::Ready:
        return "Managed automatically by your desktop OS keyring.";
    case ExtensionSecretHealth::Locked:
        return "The OS keyring is locked. Unlock it in your desktop and retry.";
    case ExtensionSecretHealth::Denied:
        return "The OS keyring denied access.";
    default:
        return "OS keyring unavailable. Switch to Passphrase vault or Memory for this session.";
    }
}

std::string vaultStateDescription(ExtensionSecrets::VaultState vault, ExtensionSecretBackend backend, bool vaultExists)
{
    using R = ExtensionSecrets::Result;
    if (vault.opening) {
        return "Checking passphrase vault...";
    }
    if (backend != ExtensionSecretBackend::Passphrase) {
        if (vault.unlocked) {
            return std::format("Passphrase vault unlocked (not active while {} is selected).", vaultBackendDisplayName(backend));
        }
        if (vault.result == R::Ok || vault.result == R::Missing || vault.result == R::Locked) {
            return "Passphrase vault is optional. Use it only if your desktop has no OS keyring or you want to copy credentials.";
        }
    }
    switch (vault.result) {
    case R::Ok:
    case R::Missing:
        if (vault.unlocked) return "Passphrase vault unlocked.";
        return "Create a passphrase vault for this profile.";
    case R::Locked:
        return vaultExists
            ? "The passphrase vault is locked."
            : "Create a passphrase vault for this profile.";
    case R::Denied: return "Check the passphrase vault's file permissions.";
    case R::VolatileDestination:
    case R::Unavailable: return "The passphrase vault is unavailable.";
    case R::ReadOnly: return "The passphrase vault is read-only.";
    case R::Damaged: return "The passphrase vault is damaged.";
    case R::Unsupported: return "This passphrase vault format or KDF is unsupported.";
    case R::WrongProfile: return "The passphrase vault belongs to a different profile.";
    case R::AuthenticationFailed:
        return "The passphrase did not authenticate this vault. Check the passphrase and try again.";
    case R::InvalidPassphrase:
        return "Enter 1 to 1,024 UTF-8 bytes of valid single-line text.";
    case R::Conflict: return "A passphrase vault already exists. Use Unlock vault.";
    case R::Busy: return "Credential storage is busy. Try again.";
    case R::Cancelled: return "The vault operation was cancelled.";
    }
    return "The passphrase vault is unavailable.";
}

bool isFatalCatalogueErrorCode(const std::string &code)
{
    return code == "capability_denied"
        || code == "extension_unavailable"
        || code == "route_invalidated"
        || code == "route-invalidated"
        || code == "stale_connection";
}

constexpr std::int64_t kClosedCatalogueErrorTtlMs = 5LL * 60 * 1000;
constexpr std::ptrdiff_t kMaxClosedCatalogueErrors = 64;

std::int64_t closedCatalogueNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::vector<Track> RuntimeIpcV2::findCachedExtensionTracks(const std::string &uri, const std::string &connectionId) const
{
    std::vector<Track> exactMatches;
    std::vector<Track> publicMatches;
    const std::string uriStd = uri;
    const std::string connStd = connectionId;
    const auto targetRef = MediaRef::fromUri(uriStd);
    if (!targetRef) return exactMatches;
    const auto routing = m_core.serviceRouting();

    const auto matchItem = [&](const ExtensionCatalogue::Session &session,
                               const ExtensionCatalogue::Item &item) {
        if (!connectionId.empty() && session.connection.id != connectionId) return;
        auto projected = ExtensionCatalogue::projectTrackFromItem(
            session.extension, session.connection.id, routing.get(), item, /*requireDeliverable=*/false);
        if (!projected) return;
        const bool isPublicOnRoute = !connStd.empty() && projected->extensionConnectionId.empty();
        if (!connStd.empty() && !isPublicOnRoute && projected->extensionConnectionId != connStd) return;
        bool matched = (projected->path == uriStd);
        if (!matched) {
            if (const auto projRef = MediaRef::fromUri(projected->path)) {
                matched = (projRef->extensionId == targetRef->extensionId && projRef->item == targetRef->item);
            }
        }
        if (!matched) return;
        std::vector<Track> batch{std::move(*projected)};
        m_core.hydrateExtensionTracks(batch);
        if (isPublicOnRoute) {
            publicMatches.push_back(std::move(batch.front()));
        } else {
            exactMatches.push_back(std::move(batch.front()));
        }
    };

    const auto matchResult = [&](const ExtensionCatalogue::Result &res) {
        if (!connectionId.empty() && res.session.connection.id != connectionId) return;
        if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
            for (const auto &it : page->items) {
                matchItem(res.session, it);
            }
        } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
            matchItem(res.session, *rootItem);
            for (const auto &it : res.detailItems) {
                matchItem(res.session, it);
            }
        }
    };

    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        const CatalogueRouteState &route = it->second;
        if (route.lastDetailResult) {
            matchResult(*route.lastDetailResult);
        }
        if (route.lastPageResult) {
            matchResult(*route.lastPageResult);
        }
    }
    return !exactMatches.empty() ? exactMatches : publicMatches;
}

std::optional<Track> RuntimeIpcV2::findCachedExtensionTrack(const std::string &uri, const std::string &connectionId) const
{
    auto matches = findCachedExtensionTracks(uri, connectionId);
    if (matches.empty()) return std::nullopt;
    return std::move(matches.front());
}

Json RuntimeIpcV2::serializeCatalogueResult(const std::string &routeId, std::uint64_t serial,
                                            const ExtensionCatalogue::Result &res) const
{
    Json out = catalogueResultToJson(routeId, serial, res);
    const auto route = m_catalogueRoutes.find(routeId);
    if (route != m_catalogueRoutes.cend() && route->second.lastDetailSerial == serial
        && !route->second.observedRevision.empty()
        && nj::getString(nj::getObjectOrEmpty(out, "item"), "kind") == "playlist")
        out["observed_revision"] = route->second.observedRevision;
    if (!m_core.m_selectedHistory) return out;
    const auto routing = m_core.serviceRouting();
    const std::string &extId = res.session.extension;
    const std::string &connId = res.session.connection.id;

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        std::vector<Track> projected;
        std::vector<int> itemIndices;
        projected.reserve(page->items.size());
        itemIndices.reserve(page->items.size());
        for (int i = 0; i < static_cast<int>(page->items.size()); ++i) {
            if (auto t = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), page->items.at(i), false)) {
                projected.push_back(std::move(*t));
                itemIndices.push_back(i);
            }
        }
        if (!projected.empty()) {
            m_core.hydrateExtensionTracks(projected, /*fresherLive=*/true);
            std::optional<muzaiten::domain::CoreStore> coreReader;
            const auto lookupCoreIds = [&](const Track &t, std::string &recOut, std::string &relOut) {
                if (t.localCatalogue) {
                    recOut = !t.localCatalogue->canonicalRecording.empty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording;
                    relOut = t.localCatalogue->release;
                }
                if (recOut.empty() && !t.extensionListingId.empty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId);
                            rec && *rec && !(*rec)->empty()) {
                            recOut = **rec;
                        }
                    }
                }
            };
            Json items = nj::getArrayOrEmpty(out, "items");
            bool itemsChanged = false;
            for (int k = 0; k < static_cast<int>(projected.size()); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                std::string recId;
                std::string relId;
                lookupCoreIds(projected.at(k), recId, relId);
                const int idx = itemIndices.at(k);
                if ((eff >= 0 || !recId.empty() || !relId.empty()) && idx >= 0
                    && static_cast<std::size_t>(idx) < items.size() && items[idx].is_object()) {
                    Json &obj = items[idx];
                    if (eff >= 0) obj["effective_rating"] = eff;
                    if (!recId.empty()) obj["recording_id"] = recId;
                    if (!relId.empty()) obj["release_id"] = relId;
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out["items"] = std::move(items);
        }
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        std::vector<Track> projected;
        std::vector<int> itemIndices;
        projected.reserve(res.detailItems.size() + 1);
        itemIndices.reserve(res.detailItems.size() + 1);
        if (auto rt = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), *rootItem, false)) {
            projected.push_back(std::move(*rt));
            itemIndices.push_back(-1);
        }
        for (int i = 0; i < static_cast<int>(res.detailItems.size()); ++i) {
            if (auto t = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), res.detailItems.at(i), false)) {
                projected.push_back(std::move(*t));
                itemIndices.push_back(i);
            }
        }
        if (!projected.empty()) {
            m_core.hydrateExtensionTracks(projected, /*fresherLive=*/true);
            std::optional<muzaiten::domain::CoreStore> coreReader;
            const auto lookupCoreIds = [&](const Track &t, std::string &recOut, std::string &relOut) {
                if (t.localCatalogue) {
                    recOut = !t.localCatalogue->canonicalRecording.empty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording;
                    relOut = t.localCatalogue->release;
                }
                if (recOut.empty() && !t.extensionListingId.empty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId);
                            rec && *rec && !(*rec)->empty()) {
                            recOut = **rec;
                        }
                    }
                }
            };
            Json items = nj::getArrayOrEmpty(out, "items");
            bool itemsChanged = false;
            for (int k = 0; k < static_cast<int>(projected.size()); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                std::string recId;
                std::string relId;
                lookupCoreIds(projected.at(k), recId, relId);
                if (eff < 0 && recId.empty() && relId.empty()) continue;
                const int idx = itemIndices.at(k);
                if (idx < 0) {
                    Json obj = nj::getObjectOrEmpty(out, "item");
                    if (eff >= 0) obj["effective_rating"] = eff;
                    if (!recId.empty()) obj["recording_id"] = recId;
                    if (!relId.empty()) obj["release_id"] = relId;
                    out["item"] = std::move(obj);
                } else if (static_cast<std::size_t>(idx) < items.size() && items[idx].is_object()) {
                    Json &obj = items[idx];
                    if (eff >= 0) obj["effective_rating"] = eff;
                    if (!recId.empty()) obj["recording_id"] = recId;
                    if (!relId.empty()) obj["release_id"] = relId;
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out["items"] = std::move(items);
        }
    }
    return out;
}


Json AppCore::catalogueObservation(const ExtensionCatalogue::Result &result)
{
    return catalogueResultToJson({}, 0, result);
}

bool RuntimeIpcV2::shouldAutoObservePlaylist(const ExtensionCatalogue::Result &result,
                                             const Json &payload) const
{
    const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&result.content);
    if (!rootItem || rootItem->kind != ExtensionCatalogue::SubjectKind::Playlist) {
        return false;
    }
    const bool isGenerated = result.detailDynamic
        || result.collectionKind == "generated";
    if (rootItem->editable.value_or(false) && !isGenerated) {
        return true;
    }
    auto observation = payload;
    if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting())) {
        return false;
    }
    const Json rootObj = nj::getObjectOrEmpty(observation, "item");
    const Json src = nj::getObjectOrEmpty(rootObj, "source");
    const std::string service = nj::getString(src, "service");
    const std::string key = nj::getString(src, "key");
    const std::string account = nj::getString(observation, "account_pin");
    const std::string extId = nj::getString(nj::getObjectOrEmpty(observation, "session"), "extension_id");
    if (service.empty() || account.empty() || key.empty() || extId.empty()) {
        return false;
    }
    const auto existing = ObservedPlaylists(m_core.m_stores.profile()).lookup(service, account, key);
    return !existing.empty() && nj::getString(existing, "extension") == extId;
}

Json RuntimeIpcV2::observeCatalogueResult(const Json &result, std::string *errorOut)
{
    if (nj::getString(nj::getObjectOrEmpty(result, "item"), "kind") != "playlist")
        return Json::object();
    std::string error;
    auto route = m_catalogueRoutes.find(muzaiten::runtime_ipc_detail::parseCanonicalUuid(
        nj::getString(result, "route_id")));
    if (route == m_catalogueRoutes.end()) return Json::object();
    const auto previous = route->second.detailQuery.cursor.empty() ? std::string{} : route->second.observedRevision;
    auto observation = result;
    if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting())) {
        route->second.observedRevision.clear();
        if (errorOut) *errorOut = "Open the matching provider account and refresh the playlist.";
        return Json::object();
    }
    const auto services = m_core.serviceRouting()->declaredServices(
        nj::getString(nj::getObjectOrEmpty(observation, "session"), "extension_id"));
    Json items = nj::getArrayOrEmpty(observation, "items");
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!items[i].is_object()) continue;
        Json &row = items[i];
        const Json source = nj::getObjectOrEmpty(row, "source");
        const Json listing = nj::getObjectOrEmpty(row, "listing");
        if (std::ranges::contains(services, nj::getString(source, "service"))
            && (listing.empty() || std::ranges::contains(services, nj::getString(listing, "service")))) continue;
        row["exclude_artwork"] = true;
    }
    observation["items"] = std::move(items);
    const auto record = ObservedPlaylists(m_core.m_stores.profile()).observe(observation, &error, previous);
    route->second.observedRevision = nj::getString(record, "revision");
    if (record.empty()) {
        if (errorOut) *errorOut = error;
        muzaiten::native::logWarnf("Could not save playlist observation: %s", (error).c_str());
        return Json::object();
    }
    notifyPlaylistsChanged();
    return record;
}


void RuntimeIpcV2::closeAllCatalogueRoutes()
{
    std::vector<std::string> routes;
    routes.reserve(m_catalogueRoutes.size());
    for (const auto &[k, _] : m_catalogueRoutes) routes.push_back(k);
    for (const std::string &routeId : routes) {
        failCatalogueArtworkForRoute(routeId);
    }
    m_catalogueRoutes.clear();
    m_closedCatalogueErrors.clear();
    if (m_core.m_extensions != nullptr) {
        for (const std::string &routeId : routes) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}


void RuntimeIpcV2::pruneClosedCatalogueErrors(std::int64_t nowMs)
{
    for (auto it = m_closedCatalogueErrors.begin(); it != m_closedCatalogueErrors.end();) {
        if (nowMs - it->second.closedAtMs >= kClosedCatalogueErrorTtlMs) {
            it = m_closedCatalogueErrors.erase(it);
        } else {
            ++it;
        }
    }
}

Json RuntimeIpcV2::closedCatalogueRouteError(const std::string &routeId)
{
    const std::int64_t nowMs = closedCatalogueNowMs();
    pruneClosedCatalogueErrors(nowMs);
    if (!routeId.empty()) {
        if (const auto errIt = m_closedCatalogueErrors.find(routeId);
            errIt != m_closedCatalogueErrors.cend()) {
            const Async::Error &err = errIt->second.error;
            Json out = makeError(
                err.message.empty() ? "Catalogue route closed" : err.message,
                err.code.empty() ? "route_invalidated" : err.code);
            out["route_closed"] = true;
            return out;
        }
    }
    Json out = makeError("Unknown catalogue route", "not-found");
    out["route_closed"] = true;
    return out;
}

void RuntimeIpcV2::CatalogueRouteState::supersede(bool detailOnly)
{
    for (std::size_t i = pending.size(); i-- > 0;) {
        if (detailOnly && !pending.at(i).detail()) continue;
        auto item = std::move(pending.at(i));
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        item.finish(makeError("Catalogue navigation changed", "stale_navigation"));
    }
    lastDetailResult.reset();
    lastDetailSerial = 0;
    lastDetailRequestId = 0;
    detailArtworkMeta.clear();
    if (!detailOnly) {
        lastPageResult.reset();
        lastPageSerial = 0;
        lastPageRequestId = 0;
        pageArtworkMeta.clear();
        initialConsumed = true;
        cachedInitialUpdate.reset();
    }
}

void RuntimeIpcV2::onCatalogueUpdated(const ExtensionCatalogue::Update &update)
{
    auto it = m_catalogueRoutes.find(update.route);
    if (it == m_catalogueRoutes.end()) return;

    const auto evictRoute = [&](const std::string &message, const std::string &code) {
        const std::string routeExtensionId = it->second.extensionId;
        if (update.route == m_openingCatalogueRoute) {
            Async::Error err;
            err.message = message;
            err.code = code;
            m_openingCatalogueError = std::move(err);
        }
        auto pending = std::exchange(it->second.pending, {});
        m_catalogueRoutes.erase(it);
        failCatalogueArtworkForRoute(update.route);
        if (m_core.m_extensions != nullptr && m_core.m_extensions->hasCatalogueRoute(update.route)) {
            m_core.m_extensions->closeCatalogueRoute(update.route);
        }
        Json errObj = makeError(message, code);
        errObj["route_closed"] = true;
        if (std::ranges::any_of(pending, [](const auto &p) { return !p.replies.empty(); })) {
            for (auto &p : pending) p.finish(errObj);
        }
        if (update.route != m_openingCatalogueRoute) {
            const std::int64_t nowMs = closedCatalogueNowMs();
            pruneClosedCatalogueErrors(nowMs);
            while (m_closedCatalogueErrors.size() >= kMaxClosedCatalogueErrors) {
                auto oldest = m_closedCatalogueErrors.begin();
                for (auto cand = std::next(oldest); cand != m_closedCatalogueErrors.end(); ++cand) {
                    if (cand->second.closedAtMs < oldest->second.closedAtMs) oldest = cand;
                }
                m_closedCatalogueErrors.erase(oldest);
            }
            Async::Error remembered;
            remembered.message = message;
            remembered.code = code;
            m_closedCatalogueErrors.insert_or_assign(
                update.route, ClosedCatalogueRouteError{std::move(remembered), nowMs});
            publishDomainEvent("extensions", {"catalogue_route_closed"},
                               Json{{"route_id", update.route},
                                    {"extension_id", routeExtensionId},
                                    {"code", code},
                                    {"message", message}});
        }
    };

    if (update.serial == 0) {
        evictRoute("Catalogue route invalidated", "route_invalidated");
        return;
    }

    auto &route = it->second;
    const bool opening = route.opening && update.serial == route.initialSerial;
    auto match = std::ranges::find(route.pending, update.serial, &CatalogueRouteState::PendingQuery::serial);
    if (match == route.pending.end() && !opening) return;

    if (!update.reply.ok()) {
        const std::string msg = update.reply.error.message.empty()
            ? "Catalogue query failed"
            : update.reply.error.message;
        const std::string code = update.reply.error.code;
        const bool hostDropped = (m_core.m_extensions == nullptr)
            || !m_core.m_extensions->hasCatalogueRoute(update.route);
        if (hostDropped || isFatalCatalogueErrorCode(code)) {
            evictRoute(msg, code);
            return;
        }
    }

    if (opening) route.opening = false;
    if (match != route.pending.end()) {
        auto request = std::move(*match);
        route.pending.erase(match);
        if (update.reply.ok()) {
            const auto &result = update.accumulated ? *update.accumulated : *update.reply.value;
            route.lastSession = result.session;
            if (request.detail()) {
                route.lastDetailSerial = update.serial;
                route.lastDetailRequestId = update.reply.request;
                route.lastDetailResult = result;
                route.rebuildArtworkMeta(/*detail=*/true);
                route.detailQuery = std::get<ExtensionCatalogue::Detail>(request.query);
                if (std::get<ExtensionCatalogue::Item>(result.content).kind == ExtensionCatalogue::SubjectKind::Playlist) {
                    const Json payload = catalogueResultToJson(update.route, update.serial, result);
                    if (shouldAutoObservePlaylist(result, payload)) {
                        observeCatalogueResult(payload);
                    } else {
                        route.observedRevision.clear();
                    }
                }
            } else {
                route.lastPageSerial = update.serial;
                route.lastPageRequestId = update.reply.request;
                route.lastPageResult = result;
                route.rebuildArtworkMeta(/*detail=*/false);
                route.pageQuery = request.query;
            }
        }
        if (opening && !route.initialConsumed) route.cachedInitialUpdate = update;
        if (!request.replies.empty()) {
            request.finish(update.reply.ok()
                ? serializeCatalogueResult(update.route, update.serial, *update.reply.value)
                : makeError(update.reply.error.message.empty() ? "Catalogue query failed"
                                                               : update.reply.error.message,
                            update.reply.error.code));
        }
    }

    // A nonfatal first-page error still leaves an admitted host session.
    // Rediscover the route after each dispatch, which can fail synchronously.
    if (!opening) return;
    while ((it = m_catalogueRoutes.find(update.route)) != m_catalogueRoutes.end()) {
        auto &pending = it->second.pending;
        auto next = std::ranges::find(pending, true, &CatalogueRouteState::PendingQuery::queued);
        if (next == pending.end()) break;
        next->queued = false;
        const auto query = next->query;
        const auto pin = next->accountPin;
        m_core.m_extensions->queryCatalogueRoute(update.route, next->serial, query, pin);
    }
}

Json RuntimeIpcV2::handleExtensionCatalogueOpen(const Json &args)
{
    constexpr std::ptrdiff_t kMaxCatalogueRoutesPerClient = 64;
    constexpr std::ptrdiff_t kMaxTotalCatalogueRoutes = 256;
    if (m_core.m_extensions == nullptr) return makeError("Extensions host is unavailable");
    const std::string extensionId = muzaiten::native::trimUnicode(nj::getString(args, "extension_id"));
    const std::string destination = muzaiten::native::trimUnicode(nj::getString(args, "destination"));
    if (extensionId.empty() || destination.empty()) {
        return makeError("extension-catalogue-open requires \"extension_id\" and \"destination\"",
                         "invalid-request");
    }
    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    std::ptrdiff_t clientRoutes = 0;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it->second.clientId == clientId) ++clientRoutes;
    }
    if (clientRoutes >= kMaxCatalogueRoutesPerClient || static_cast<std::ptrdiff_t>(m_catalogueRoutes.size()) >= kMaxTotalCatalogueRoutes) {
        return makeError("Too many open catalogue routes", "limit-exceeded");
    }
    const std::string routeId = mintUuidString();
    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = clientId;
    state.extensionId = extensionId;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialSerial = 1;
    state.pending.push_back({1, ExtensionCatalogue::Browse{destination, {}}, {}, {}});
    m_catalogueRoutes.insert_or_assign(routeId, std::move(state));

    m_openingCatalogueRoute = routeId;
    m_openingCatalogueError.reset();
    const auto resetOpening = muzaiten::native::makeScopeGuard([this] {
        m_openingCatalogueRoute = {};
        m_openingCatalogueError.reset();
    });
    m_core.m_extensions->openCatalogueRoute(routeId, 1, extensionId, destination);
    if (!m_core.m_extensions->hasCatalogueRoute(routeId) || !m_catalogueRoutes.contains(routeId)) {
        m_catalogueRoutes.erase(routeId);
        m_closedCatalogueErrors.erase(routeId);
        const std::string msg = (m_openingCatalogueError && !m_openingCatalogueError->message.empty())
            ? m_openingCatalogueError->message
            : "Catalogue route could not be opened";
        const std::string code = (m_openingCatalogueError && !m_openingCatalogueError->code.empty())
            ? m_openingCatalogueError->code
            : "extension_unavailable";
        return makeError(msg, code);
    }
    Json opened = {
        {"route_id", routeId},
        {"serial", 1},
        {"extension_id", extensionId},
        {"destination", destination},
    };
    const auto active = m_core.m_extensions->activeConnectionId(extensionId);
    if (!active.empty()) {
        for (const auto &extension : m_core.m_extensions->extensions()) {
            if (extension.id != extensionId) continue;
            for (const auto &account : extension.connections) {
                if (account.retired || account.ref.id != active) continue;
                opened["connection_id"] = active;
                opened["connection_generation"] = static_cast<std::int64_t>(account.ref.generation);
                break;
            }
        }
    }
    return opened;
}

Json RuntimeIpcV2::handleExtensionCatalogueBrowse(const Json &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Browse{
        muzaiten::native::trimUnicode(nj::getString(args, "destination")), {}});
}

Json RuntimeIpcV2::handleExtensionCatalogueSearch(const Json &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Search{nj::getString(args, "query"), {}});
}

Json RuntimeIpcV2::requestCataloguePage(const Json &args, ExtensionCatalogue::Query query)
{
    using namespace ExtensionCatalogue;
    if (!m_core.m_extensions) return makeError("Extensions host is unavailable");
    const auto routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(nj::getString(args, "route_id"));
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.empty() || it == m_catalogueRoutes.end()) return closedCatalogueRouteError(routeId);
    auto &route = it->second;
    if (!m_core.m_ipc || route.clientId != m_core.m_ipc->currentIpcClientId())
        return makeError("Unknown catalogue route", "not-found");
    const Json *supplied = nj::findField(args, "cursor");
    const auto cursor = muzaiten::runtime_ipc_detail::parseCanonicalUuid(supplied ? nj::getStringOr(*supplied) : std::string{});
    const auto stale = [] { return makeError("Catalogue continuation is stale", "stale_cursor"); };
    if (supplied && !supplied->is_null()
        && (!supplied->is_string() || (!nj::getStringOr(*supplied).empty() && cursor.empty()))) return stale();
    auto *browse = std::get_if<Browse>(&query);
    auto *detail = std::get_if<Detail>(&query);
    if (browse && !nj::hasField(args, "destination")) browse->destination = route.destination;
    const auto pin = muzaiten::native::trimUnicode(nj::getString(args, "account_pin"));
    if (!pin.empty()) {
        const auto connection = m_core.serviceRouting()->connectionForAccountPin(route.extensionId, pin);
        if (!connection || (route.lastSession && *connection != route.lastSession->connection.id))
            return makeError("Catalogue account is unavailable", "needs_sign_in");
    }
    if (!cursor.empty()) {
        if (detail) {
            if (!route.lastDetailResult || cursor != route.lastDetailResult->detailNext || detail->refresh)
                return stale();
            if (!nj::hasField(args, "limit")) detail->limit = route.detailQuery.limit;
            if (detail->ref != route.detailQuery.ref || detail->kind != route.detailQuery.kind
                || detail->limit != route.detailQuery.limit) return stale();
        } else {
            if (!route.lastPageResult || cursor != std::get<Page>(route.lastPageResult->content).next) return stale();
            auto original = route.pageQuery;
            std::visit([](auto &input) { input.cursor = {}; }, original);
            if (query != original) return stale();
        }
        std::visit([&](auto &input) { input.cursor = cursor; }, query);
    }
    const bool initial = browse && cursor.empty() && browse->destination == route.destination && !route.initialConsumed;
    if (initial && route.cachedInitialUpdate) {
        route.initialConsumed = true;
        const auto update = std::exchange(route.cachedInitialUpdate, std::nullopt);
        return update->reply.ok() ? serializeCatalogueResult(routeId, update->serial, *update->reply.value)
            : makeError(update->reply.error.message.empty() ? "Catalogue browse failed" : update->reply.error.message,
                        update->reply.error.code);
    }
    auto reply = m_core.m_ipc->deferReply();
    if (!reply) {
        if (m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    if (initial) route.initialConsumed = true;
    for (auto &pending : route.pending) {
        if (pending.query == query && (initial || pending.accountPin == pin)) {
            if (initial) pending.accountPin = pin;
            pending.replies.push_back(std::move(reply));
            return Json::object();
        }
    }
    const bool reopen = browse && browse->destination != route.destination;
    if (cursor.empty()) route.supersede(detail != nullptr);
    const std::uint64_t serial = ++route.nextSerial;
    route.pending.push_back({serial, query, pin, {std::move(reply)}, route.opening && !reopen});
    if (reopen) {
        route.opening = true;
        route.initialSerial = serial;
        route.destination = browse->destination;
        route.lastSession.reset();
        m_core.m_extensions->openCatalogueRoute(routeId, serial, route.extensionId, route.destination);
    } else if (!route.opening) {
        m_core.m_extensions->queryCatalogueRoute(routeId, serial, std::move(query), pin);
    }
    return Json::object();
}

const Track *RuntimeIpcV2::navigationTrack(const Json &args) const
{
    const std::string occurrence = nj::getString(args, "occurrence_id");
    if (!m_core.m_player || occurrence.empty()) return nullptr;
    const int index = m_core.m_player->indexOfOccurrence(occurrence);
    if (index < 0) return nullptr;
    return &m_core.m_player->queue().at(static_cast<std::size_t>(index));
}

Json RuntimeIpcV2::handleTrackEntityDetail(const Json &args)
{
    const auto *track = navigationTrack(args);
    const std::string field = nj::getString(args, "field");
    const Json target = nj::getObjectOrEmpty(args, "target");
    if (!track || target.empty() || (field != "artist" && field != "album"))
        return makeError("Track entity link is no longer available", "stale_navigation");

    // The visible row's authorization must still match the exact occurrence and live session.
    Json navigation = Json::object();
    addTrackNavigation(navigation, *track);
    const Json links = nj::getObjectOrEmpty(navigation, "entity_links");
    bool authorized = nj::getObjectOrEmpty(links, field) == target;
    if (!authorized && field == "artist") {
        auto withoutName = [](Json obj) {
            if (obj.is_object()) obj.erase("name");
            return obj;
        };
        const bool targetHasName = nj::hasField(target, "name");
        const Json targetBase = targetHasName ? Json::object() : withoutName(target);
        const Json artists = nj::getArrayOrEmpty(links, "artists");
        for (const auto &entry : artists) {
            const Json candidate = entry.is_object() ? entry : Json::object();
            if (candidate == target || (!targetHasName && withoutName(candidate) == targetBase)) {
                authorized = true;
                break;
            }
        }
    }
    if (!authorized)
        return makeError("Track entity link is no longer available", "stale_navigation");
    const auto session = m_core.m_extensions->readyTrackSession(*track, ExtensionCatalogue::capability);
    const auto kind = parseSubjectKind(nj::getString(target, "kind"));
    if (!session || !kind)
        return makeError("Track entity link is no longer available", "stale_navigation");

    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    std::ptrdiff_t clientRoutes = 0;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it->second.clientId == clientId) ++clientRoutes;
    }
    if (clientRoutes >= 64 || m_catalogueRoutes.size() >= 256) {
        return makeError("Too many open catalogue routes", "limit-exceeded");
    }

    const std::string routeId = mintUuidString();
    const std::string destination = nj::getString(target, "destination");
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = m_core.m_ipc->currentIpcClientId();
    state.extensionId = session->extension;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialConsumed = true;
    const ExtensionCatalogue::Detail query{{
        nj::getString(target, "service"),
        nj::getString(target, "item"),
        nj::getString(target, "key")}, *kind};
    state.pending.push_back({1, query, {}, {[this, routeId, destination, extension = session->extension,
                                             reply = std::move(reply)](Json result) {
        if (nj::hasField(result, "error")) {
            m_catalogueRoutes.erase(routeId);
            m_core.m_extensions->closeCatalogueRoute(routeId);
        } else {
            result["extension_id"] = extension;
            result["destination"] = destination;
        }
        reply(std::move(result));
    }}});
    m_catalogueRoutes.insert_or_assign(routeId, std::move(state));
    m_core.m_extensions->openCatalogueDetailRoute(routeId, 1, *session, destination, query);
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionCatalogueDetail(const Json &args)
{
    if (nj::hasField(args, "target")) return handleTrackEntityDetail(args);
    const std::string service = nj::getString(args, "service");
    const std::string item = nj::getString(args, "item");
    const std::string key = nj::getString(args, "key");
    const auto kind = parseSubjectKind(nj::getString(args, "kind"));
    if (key.empty() || !kind) {
        return makeError("extension-catalogue-detail requires \"key\" and valid \"kind\"",
                         "invalid-request");
    }
    const int limit = parseClampedInt(args, "limit", 50, 1, 200);
    return requestCataloguePage(args, ExtensionCatalogue::Detail{
        {service, item, key}, *kind, {}, limit, nj::getBool(args, "refresh")});
}

Json RuntimeIpcV2::handleExtensionCatalogueClose(const Json &args)
{
    if (m_core.m_extensions == nullptr) return makeError("Extensions host is unavailable");
    const std::string routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(nj::getString(args, "route_id"));
    if (routeId.empty()) {
        return makeError("extension-catalogue-close requires \"route_id\"", "invalid-request");
    }
    const bool detailOnly = nj::getBool(args, "detail_only", false);
    auto it = m_catalogueRoutes.find(routeId);
    if (it == m_catalogueRoutes.end() || !m_core.m_ipc || it->second.clientId != m_core.m_ipc->currentIpcClientId()) {
        return makeError("Unknown catalogue route", "not-found");
    }
    it->second.supersede(detailOnly);
    if (detailOnly) {
        m_core.m_extensions->closeCatalogueDetail(routeId);
    } else {
        failCatalogueArtworkForRoute(routeId);
        m_catalogueRoutes.erase(routeId);
        m_closedCatalogueErrors.erase(routeId);
        m_core.m_extensions->closeCatalogueRoute(routeId);
    }
    return Json{
        {"closed", true},
        {"route_id", routeId},
        {"detail_only", detailOnly},
    };
}

Json RuntimeIpcV2::handleExtensionCatalogueAction(const Json &args)
{
    const std::string routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(nj::getString(args, "route_id"));
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.empty() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->second.clientId != m_core.m_ipc->currentIpcClientId())
        return makeError("Unknown catalogue route", "not-found");
    if (!it->second.lastSession) {
        return makeError("Catalogue route has no active session", "not-found");
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (const Json *placementVal = nj::findField(args, "placement")) {
        if (!placementVal->is_string()) {
            return makeError("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
        }
        const auto parsed = AppCore::parsePlayIntent(nj::getStringOr(*placementVal));
        if (!parsed) {
            return makeError("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
        }
        playIntent = *parsed;
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    const bool detail = nj::getBool(args, "detail", false);
    ExtensionCatalogue::ActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = nj::hasField(args, "serial")
        ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "serial", 0)))
        : (detail ? it->second.lastDetailSerial : it->second.lastPageSerial);
    sel.session = *it->second.lastSession;
    sel.index = nj::getInt(args, "index", 0);
    sel.subject = {
        nj::getString(args, "service"),
        nj::getString(args, "item"),
        nj::getString(args, "key"),
    };
    sel.revision = nj::hasField(args, "revision")
        ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "revision", 0)))
        : m_core.m_player->queueRevision();
    const Json input = nj::getObjectOrEmpty(args, "input");

    m_core.submitCatalogueAction(std::move(sel), input, std::move(reply), playIntent);
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionCatalogueDirectAction(const Json &args)
{
    const std::string routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(nj::getString(args, "route_id"));
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.empty() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->second.clientId != m_core.m_ipc->currentIpcClientId())
        return makeError("Unknown catalogue route", "not-found");
    if (!it->second.lastSession) {
        return makeError("Catalogue route has no active session", "not-found");
    }
    const std::string action = muzaiten::native::trimUnicode(nj::getString(args, "action"));
    if (action.empty()) {
        return makeError("extension-catalogue-direct-action requires \"action\"",
                         "invalid-request");
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (const Json *placementVal = nj::findField(args, "placement")) {
        if (!placementVal->is_string()) {
            return makeError("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
        }
        const auto parsed = AppCore::parsePlayIntent(nj::getStringOr(*placementVal));
        if (!parsed) {
            return makeError("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
        }
        playIntent = *parsed;
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const bool detail = nj::getBool(args, "detail", false);
    ExtensionCatalogue::DirectActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = nj::hasField(args, "serial")
        ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "serial", 0)))
        : (detail ? it->second.lastDetailSerial : it->second.lastPageSerial);
    sel.session = *it->second.lastSession;
    sel.action = action;
    sel.startIndex = nj::getInt(args, "start_index", 0);
    sel.revision = nj::hasField(args, "revision")
        ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "revision", 0)))
        : m_core.m_player->queueRevision();

    const auto &cachedResult = detail ? it->second.lastDetailResult : it->second.lastPageResult;
    const Json *rowsVal = nj::findField(args, "rows");
    const Json *itemsVal = nj::findField(args, "items");
    if (nj::getBool(args, "detail_root", false) && detail && cachedResult) {
        if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&cachedResult->content)) {
            sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(*rootItem, std::nullopt));
        }
    } else if (rowsVal && rowsVal->is_array() && cachedResult) {
        const std::vector<ExtensionCatalogue::Item> *sourceItems = nullptr;
        if (detail) {
            sourceItems = &cachedResult->detailItems;
        } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&cachedResult->content)) {
            sourceItems = &page->items;
        }
        if (sourceItems != nullptr) {
            for (const auto &v : *rowsVal) {
                const int row = nj::getIntOr(v, -1);
                if (row < 0 || static_cast<std::size_t>(row) >= sourceItems->size()) {
                    reply(makeError("Invalid catalogue row", "invalid-request"));
                    return Json::object();
                }
                sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(sourceItems->at(static_cast<std::size_t>(row)), row));
            }
        }
    } else if (itemsVal && itemsVal->is_array()) {
        for (const auto &v : *itemsVal) {
            const Json obj = v.is_object() ? v : Json::object();
            ExtensionCatalogue::DirectActionItem item;
            item.subject = {
                nj::getString(obj, "service"),
                nj::getString(obj, "item"),
                nj::getString(obj, "key"),
            };
            if (nj::hasField(obj, "row")) item.row = nj::getInt(obj, "row", -1);
            sel.items.push_back(std::move(item));
        }
    }

    if (cachedResult) {
        sel.collectionKind = cachedResult->collectionKind;
        sel.ordering = cachedResult->ordering;
        sel.continuationDynamic = sel.collectionKind == "generated";
        const bool follow = sel.action == "play_now"
            && nj::getBool(args, "with_continuation", true);
        if (detail) {
            sel.continuationDetailRef = it->second.detailQuery.ref;
            sel.continuationDetailKind = it->second.detailQuery.kind;
            sel.continuationLimit = it->second.detailQuery.limit;
            if (follow) sel.continuationNext = cachedResult->detailNext;
        } else {
            if (const auto *search = std::get_if<ExtensionCatalogue::Search>(&it->second.pageQuery))
                sel.continuationSearch = search->query;
            else
                sel.continuationDestination = it->second.destination;
            if (follow) sel.continuationNext = std::get<ExtensionCatalogue::Page>(cachedResult->content).next;
        }
    }

    const auto observation = detail && sel.serial == it->second.lastDetailSerial ? it->second.observedRevision : std::string{};
    m_core.submitDirectCatalogueAction(std::move(sel), std::move(reply), observation, playIntent);
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionAccountsList(const Json &args)
{
    if (m_core.m_extensions == nullptr) return makeError("Extensions host is unavailable");
    const std::string extensionId = muzaiten::native::trimUnicode(nj::getString(args, "extension_id"));
    if (extensionId.empty()) {
        return makeError("extension-accounts-list requires \"extension_id\"",
                         "invalid-request");
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    const auto alive = m_alive.token();
    m_core.m_extensions->listAccounts(
        extensionId,
        [this, alive, extensionId, reply = std::move(reply)](Async::Result<std::vector<ExtensionAccountEntry>> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? "Failed to list extension accounts"
                                                          : res.error.message,
                                res.error.code));
                return;
            }
            Json arr = Json::array();
            for (const auto &acc : *res.value) {
                Json obj = {
                    {"id", acc.id},
                    {"label", acc.label},
                    {"handle", acc.handle},
                    {"active", acc.active},
                    {"is_brand", acc.isBrand},
                };
                if (acc.avatar) {
                    obj["avatar"] = acc.avatar->toJson();
                }
                arr.push_back(std::move(obj));
            }
            Json payload = {
                {"extension_id", extensionId},
                {"accounts", std::move(arr)},
            };
            if (alive.alive() && m_core.m_extensions != nullptr) {
                if (const auto activeAvatar = m_core.m_extensions->activeAccountAvatar(extensionId)) {
                    payload["active_avatar"] = activeAvatar->toJson();
                }
            }
            reply(std::move(payload));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionAccountSwitch(const Json &args)
{
    if (m_core.m_extensions == nullptr) return makeError("Extensions host is unavailable");
    const std::string extensionId = muzaiten::native::trimUnicode(nj::getString(args, "extension_id"));
    const std::string accountId = muzaiten::native::trimUnicode(nj::getString(args, "account_id"));
    if (extensionId.empty() || accountId.empty()) {
        return makeError("extension-account-switch requires \"extension_id\" and \"account_id\"",
                         "invalid-request");
    }
    const std::string label = nj::getString(args, "label");
    const std::string handle = nj::getString(args, "handle");
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    const auto alive = m_alive.token();
    m_core.m_extensions->switchAccount(
        extensionId, accountId, label, handle,
        [this, alive, extensionId, accountId, reply = std::move(reply)](Async::Result<Json> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? "Failed to switch extension account"
                                                          : res.error.message,
                                res.error.code));
                return;
            }
            Json payload = {
                {"extension_id", extensionId},
                {"account_id", accountId},
                {"result", *res.value},
            };
            if (alive.alive() && m_core.m_extensions != nullptr) {
                if (const auto activeAvatar = m_core.m_extensions->activeAccountAvatar(extensionId)) {
                    payload["account_avatar"] = activeAvatar->toJson();
                }
            }
            reply(std::move(payload));
        });
    return Json::object();
}

// ============================================================================
// 9b. Extension Sign-In & Secret Vault
// ============================================================================

void RuntimeIpcV2::cancelClientSignIns(std::uint64_t clientId)
{
    if (clientId == 0) return;
    std::vector<std::pair<std::uint64_t, std::string>> keys;
    for (auto it = m_clientSignInOwners.cbegin(); it != m_clientSignInOwners.cend(); ++it) {
        if (it->first.first == clientId) {
            keys.push_back(it->first);
        }
    }
    for (const auto &key : keys) {
        const std::string owner = muzaiten::runtime_ipc_detail::mapTake(m_clientSignInOwners, key);
        if (m_core.m_extensions != nullptr && !owner.empty()) {
            m_core.m_extensions->cancelSignIn(key.second, owner);
        }
    }
}

void RuntimeIpcV2::cancelAllSignIns()
{
    const auto owners = std::exchange(m_clientSignInOwners, {});
    if (m_core.m_extensions == nullptr) return;
    for (auto it = owners.cbegin(); it != owners.cend(); ++it) {
        if (!it->second.empty()) {
            m_core.m_extensions->cancelSignIn(it->first.second, it->second);
        }
    }
}

Json RuntimeIpcV2::handleExtensionManagementOptions(const Json &args)
{
    const auto id = extensionIdFromArgs(args);
    if (!m_core.m_extensions) return makeError("Extensions are unavailable");
    const auto extensions = m_core.m_extensions->extensions();
    const auto found = std::ranges::find(extensions, id, &ExtensionStatus::id);
    if (found == extensions.end()) return makeError("Extension not found", "not-found");
    const bool enabled = extensionCanInvokeActions(found->state);
    std::vector<std::string> optional;
    for (const auto &capability : found->availableOptional) {
        if (enabled && !(std::ranges::find(found->granted, capability) != found->granted.end())) optional.push_back(capability);
    }
    const auto status = extensionStatusJson(*found);
    return Json{
        {"id", id},
        {"name", found->name},
        {"ungranted", nj::toJsonStringArray(optional)},
        {"actions", enabled ? nj::getValue(status, "actions") : Json::array()},
        {"connections", nj::getValue(status, "connections")},
        {"backend", vaultBackendRpcName(m_core.m_extensions->secretStatus().backend)},
    };
}

Json RuntimeIpcV2::handleExtensionCapabilityGrant(const Json &args)
{
    const auto id = extensionIdFromArgs(args);
    const auto capability = nj::getString(args, "capability");
    auto *host = m_core.m_extensions;
    if (!host) return makeError("Extensions are unavailable");
    const auto statuses = host->extensions();
    const auto found = std::ranges::find(statuses, id, &ExtensionStatus::id);
    if (found == statuses.end() || !extensionCanInvokeActions(found->state) || !(std::ranges::find(found->availableOptional, capability) != found->availableOptional.end())) {
        return makeError("This capability cannot be granted to the selected extension",
                         "invalid-request");
    }
    if (!host->setEnabled(id, true, false, {capability})) {
        return makeError(host->lastError(), "extension-grant-error");
    }
    return handleExtensionManagementOptions(args);
}

Json RuntimeIpcV2::handleExtensionSettingsGet(const Json &args)
{
    auto *host = m_core.m_extensions;
    if (!host) {
        return makeError("Extensions are unavailable", "unavailable");
    }
    const Json *idVal = nj::findField(args, "extension_id");
    if (!idVal || !idVal->is_string() || !ExtensionSettings::isValidExtensionId(nj::getStringOr(*idVal))) {
        return makeError("extension-settings-get requires a valid string \"extension_id\"",
                         "invalid-request");
    }
    const auto res = host->extensionSettings(nj::getStringOr(*idVal));
    if (!res.ok) {
        return makeError(res.errorMessage, res.errorCode);
    }
    return Json{
        {"extension_id", res.snapshot.extensionId},
        {"settings", ExtensionSettings::schemaToJson(res.snapshot.settings)},
        {"values", res.snapshot.values},
        {"restart_required", res.snapshot.restartRequired},
    };
}

Json RuntimeIpcV2::handleExtensionSettingsSet(const Json &args)
{
    auto *host = m_core.m_extensions;
    if (!host) {
        return makeError("Extensions are unavailable", "unavailable");
    }
    const Json *idVal = nj::findField(args, "extension_id");
    if (!idVal || !idVal->is_string() || !ExtensionSettings::isValidExtensionId(nj::getStringOr(*idVal))) {
        return makeError("extension-settings-set requires a valid string \"extension_id\"",
                         "invalid-request");
    }
    const Json *resetVal = nj::findField(args, "reset");
    const Json *valuesVal = nj::findField(args, "values");
    if (resetVal && !resetVal->is_boolean()) {
        return makeError("extension-settings-set \"reset\" must be a boolean",
                         "invalid-request");
    }
    const bool reset = resetVal ? resetVal->get<bool>() : false;
    ExtensionHost::ExtensionSettingsResult res;
    if (reset) {
        if (valuesVal) {
            return makeError("Specify either \"values\" or \"reset\": true, not both",
                             "invalid-request");
        }
        res = host->resetExtensionSettings(nj::getStringOr(*idVal));
    } else {
        if (!valuesVal || !valuesVal->is_object()) {
            return makeError("extension-settings-set requires a \"values\" object or \"reset\": true",
                             "invalid-request");
        }
        res = host->setExtensionSettings(nj::getStringOr(*idVal), *valuesVal);
    }
    if (!res.ok) {
        return makeError(res.errorMessage, res.errorCode);
    }
    return Json{
        {"extension_id", res.snapshot.extensionId},
        {"settings", ExtensionSettings::schemaToJson(res.snapshot.settings)},
        {"values", res.snapshot.values},
        {"restart_required", res.snapshot.restartRequired},
    };
}

Json RuntimeIpcV2::handleExtensionCredentialsCopy(const Json &args)
{
    auto *host = m_core.m_extensions;
    if (!host) return makeError("Extensions are unavailable");
    const auto id = extensionIdFromArgs(args);
    const auto connection = ExtensionConnectionRef::read(args);
    const auto source = parseVaultBackend(nj::getString(args, "source"));
    const auto destination = parseVaultBackend(nj::getString(args, "destination"));
    if (id.empty() || !connection || !source || !destination || *source == *destination
        || *destination == ExtensionSecretBackend::SessionMemory
        || !nj::getBool(args, "confirmed")) {
        return makeError("Confirm the connection and credential storage locations", "invalid-request");
    }
    if ((*source == ExtensionSecretBackend::Passphrase || *destination == ExtensionSecretBackend::Passphrase)
        && !host->secretVaultState().unlocked) {
        return makeError("Unlock the passphrase vault before copying credentials", "vault-locked");
    }
    auto permit = std::make_shared<std::atomic_bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    host->transferSecrets(id, *connection, *source, *destination, false, permit,
        [send = std::make_shared<IpcServer::Reply>(std::move(reply))](ExtensionSecrets::TransferReport report) {
            if (!*send) return;
            if (report.result != ExtensionSecrets::Result::Ok) {
                return (*send)(makeError("Credential copy could not complete", vaultResultName(report.result)));
            }
            Json copiedSlots = Json::array();
            for (const auto &row : report.entries) {
                copiedSlots.push_back(Json{
                    {"slot", row.slot},
                    {"result", vaultResultName(row.result)},
                });
            }
            (*send)(Json{{"slots", std::move(copiedSlots)}});
        });
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionSignInBegin(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const std::string id = extensionIdFromArgs(args);
    if (id.empty()) {
        return makeError("extension-signin-begin requires \"id\"", "invalid-request");
    }

    const auto statuses = m_core.m_extensions->extensions();
    const auto extIt = std::ranges::find_if(statuses, [&](const ExtensionStatus &s) { return s.id == id; });
    if (extIt == statuses.end()) {
        return makeError("Unknown extension", "not-found");
    }

    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const std::pair<std::uint64_t, std::string> key{clientId, id};
    if (const auto existingOwner = muzaiten::runtime_ipc_detail::mapValue(m_clientSignInOwners, key); !existingOwner.empty()) {
        const auto existingView = m_core.m_extensions->signInView(id, existingOwner);
        if (existingView.state == ExtensionSignIn::State::Pending) {
            return Json{
                {"started", false},
                {"view", serializeSignInView(id, existingView, /*hasSession=*/true)},
            };
        }
    }

    std::string requestedConnId = muzaiten::native::trimUnicode(nj::getString(args, "connection_id"));
    if (requestedConnId.empty()) {
        requestedConnId = muzaiten::native::trimUnicode(nj::getString(args, "connection"));
    }
    std::int64_t requestedGen = nj::getInt64(args, "generation", 0);
    if (requestedGen <= 0) {
        requestedGen = nj::getInt64(args, "connection_generation", 0);
    }

    std::optional<ExtensionConnectionRef> connRef;
    if (!requestedConnId.empty()) {
        for (const auto &row : extIt->connections) {
            if (row.ref.id == requestedConnId
                && (requestedGen <= 0 || row.ref.generation == requestedGen)
                && row.connected && !row.retired) {
                connRef = row.ref;
                break;
            }
        }
        if (!connRef) {
            for (const auto &row : extIt->connections) {
                if (row.ref.id == requestedConnId && (requestedGen <= 0 || row.ref.generation == requestedGen)) {
                    connRef = row.ref;
                    break;
                }
            }
        }
        if (!connRef && requestedGen > 0) {
            connRef = ExtensionConnectionRef{requestedConnId, requestedGen};
        }
    } else {
        for (const auto &row : extIt->connections) {
            if (row.connected && !row.retired) {
                connRef = row.ref;
                break;
            }
        }
    }

    if (!connRef) {
        ExtensionSignIn::View unavailable;
        unavailable.state = ExtensionSignIn::State::Unavailable;
        unavailable.extensionName = extIt->name;
        return Json{
            {"started", false},
            {"view", serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    const std::string owner = std::format("ipc:{}:{}", clientId, muzaiten::native::randomHex(16));
    const bool started = m_core.m_extensions->beginSignIn(id, *connRef, owner);
    if (!started) {
        ExtensionSignIn::View unavailable;
        unavailable.state = ExtensionSignIn::State::Unavailable;
        unavailable.extensionName = extIt->name;
        unavailable.connectionId = connRef->id;
        return Json{
            {"started", false},
            {"view", serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    m_clientSignInOwners.insert_or_assign(key, owner);
    return Json{
        {"started", true},
        {"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

Json RuntimeIpcV2::handleExtensionSignInView(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const std::string id = extensionIdFromArgs(args);
    if (id.empty()) {
        return makeError("extension-signin-view requires \"id\"", "invalid-request");
    }
    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const std::string owner = muzaiten::runtime_ipc_detail::mapValue(m_clientSignInOwners, std::make_pair(clientId, id));
    if (owner.empty()) {
        return Json{{"view", serializeSignInView(id, {}, /*hasSession=*/false)}};
    }
    return Json{{"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

Json RuntimeIpcV2::handleExtensionSignInAnswer(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const std::string id = extensionIdFromArgs(args);
    const std::string ticket = muzaiten::native::trimUnicode(nj::getString(args, "ticket"));
    if (id.empty() || ticket.empty()) {
        return makeError("extension-signin-answer requires \"id\" and \"ticket\"",
                         "invalid-request");
    }

    std::string value;
    const auto wipeValue = muzaiten::native::makeScopeGuard([&value] { wipeString(value); });
    if (const Json *valField = nj::findField(args, "value")) {
        if (!valField->is_string()) {
            return makeError("extension-signin-answer \"value\" must be a string",
                             "invalid-request");
        }
        value = nj::getStringOr(*valField);
    } else if (const Json *fieldsVal = nj::findField(args, "fields"); fieldsVal && fieldsVal->is_object()) {
        if (nj::hasField(*fieldsVal, "value")) {
            value = nj::getString(*fieldsVal, "value");
        } else if (fieldsVal->size() == 1) {
            value = nj::getStringOr(fieldsVal->begin().value());
        }
    }

    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const std::string owner = muzaiten::runtime_ipc_detail::mapValue(m_clientSignInOwners, std::make_pair(clientId, id));
    if (owner.empty()) {
        return makeError("No active sign-in for this extension", "not-found");
    }

    const auto currentView = m_core.m_extensions->signInView(id, owner);
    if (currentView.state != ExtensionSignIn::State::Pending || !currentView.prompt
        || currentView.prompt->ticket != ticket) {
        return makeError("Sign-in ticket is stale or inactive", "invalid-request");
    }

    if (std::holds_alternative<ExtensionSignIn::MaskedInput>(currentView.prompt->form)
        && !ExtensionSignIn::validMaskedValue(value)) {
        return makeError("Enter valid text of at most 1,024 UTF-8 bytes.",
                         "invalid-request");
    }
    if (const auto *choose = std::get_if<ExtensionSignIn::Choose>(&currentView.prompt->form)) {
        const bool match = std::ranges::any_of(choose->options, [&value](const auto &opt) { return opt.id == value; });
        if (!match) {
            return makeError("Invalid sign-in choice", "invalid-request");
        }
    }

    m_core.m_extensions->answerSignIn(id, owner, ticket, value);
    wipeString(value);
    return Json{{"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

Json RuntimeIpcV2::handleExtensionSignInLaunch(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const std::string id = extensionIdFromArgs(args);
    const std::string ticket = muzaiten::native::trimUnicode(nj::getString(args, "ticket"));
    if (id.empty() || ticket.empty()) {
        return makeError("extension-signin-launch requires \"id\" and \"ticket\"",
                         "invalid-request");
    }
    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const std::string owner = muzaiten::runtime_ipc_detail::mapValue(m_clientSignInOwners, std::make_pair(clientId, id));
    if (owner.empty()) {
        return makeError("No active sign-in for this extension", "not-found");
    }
    const auto permit = m_core.m_extensions->prepareSignInLaunch(id, owner, ticket);
    if (!permit) {
        return makeError("Sign-in launch URL is unavailable for this ticket",
                         "unavailable");
    }
    const std::string url = permit->claim();
    if (url.empty()) {
        return makeError("Sign-in launch permit expired or was already claimed",
                         "unavailable");
    }
    const bool opened = nj::hasField(args, "opened")
        ? nj::getBool(args, "opened", true)
        : true;
    m_core.m_extensions->signInLaunched(id, owner, ticket, opened);
    return Json{
        {"url", url},
        {"opened", opened},
        {"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

Json RuntimeIpcV2::handleExtensionSignInCancel(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const std::string id = extensionIdFromArgs(args);
    if (id.empty()) {
        return makeError("extension-signin-cancel requires \"id\"", "invalid-request");
    }
    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const std::string owner = muzaiten::runtime_ipc_detail::mapValue(m_clientSignInOwners, std::make_pair(clientId, id));
    if (owner.empty()) {
        return Json{
            {"cancelled", false},
            {"view", serializeSignInView(id, {}, /*hasSession=*/false)},
        };
    }
    m_core.m_extensions->cancelSignIn(id, owner);
    return Json{
        {"cancelled", true},
        {"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

Json RuntimeIpcV2::extensionVaultStatusJson() const
{
    const ExtensionSecretStatus status = m_core.m_extensions->secretStatus();
    const ExtensionSecrets::VaultState vault = m_core.m_extensions->secretVaultState();
    const bool vaultExists = m_core.m_extensions->secretVaultExists();
    bool keyringAvailable = true;
    if (status.backend == ExtensionSecretBackend::Keyring) {
        keyringAvailable = status.health == ExtensionSecretHealth::Unchecked
            || status.health == ExtensionSecretHealth::Ready
            || status.health == ExtensionSecretHealth::Locked;
    }
    const std::string vaultDesc = vaultStateDescription(vault, status.backend, vaultExists);
    const std::string description = status.backend == ExtensionSecretBackend::Passphrase
        ? vaultDesc
        : vaultStorageDescription(status);
    return Json{
        {"backend", vaultBackendRpcName(status.backend)},
        {"backend_id", extensionSecretBackendName(status.backend)},
        {"secret_storage", status.toJson()},
        {"keyring_available", keyringAvailable},
        {"vault_exists", vaultExists},
        {"vault_unlocked", vault.unlocked},
        {"vault_opening", vault.opening},
        {"vault_result", vaultResultName(vault.result)},
        {"description", description},
        {"vault_description", vaultDesc},
    };
}

Json RuntimeIpcV2::handleExtensionVaultStatus()
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    return extensionVaultStatusJson();
}

Json RuntimeIpcV2::handleExtensionVaultSelectBackend(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const auto backend = parseVaultBackend(nj::getString(args, "backend"));
    if (!backend) {
        return makeError("extension-vault-select-backend requires \"backend\" of keyring, passphrase, or memory",
                         "invalid-request");
    }
    if (!m_core.m_extensions->selectSecretBackend(*backend)) {
        return makeError("Could not save the credential storage choice.",
                         "unavailable");
    }
    publishDomainEvent("extensions", {"vault"});
    return extensionVaultStatusJson();
}

Json RuntimeIpcV2::handleExtensionVaultOpen(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    const bool create = nj::getBool(args, "create", false);
    std::string rawPassphrase = nj::getString(args, "passphrase");
    const auto wipeRaw = muzaiten::native::makeScopeGuard([&rawPassphrase] { wipeString(rawPassphrase); });
    std::string rawPassStd = rawPassphrase;
    const auto wipeStd = muzaiten::native::makeScopeGuard([&rawPassStd] { ExtensionSecrets::wipe(rawPassStd); });
    wipeString(rawPassphrase);
    auto pass = ExtensionSecrets::passphrase(std::move(rawPassStd));
    if (!pass) {
        return makeError("Enter 1 to 1,024 UTF-8 bytes of valid single-line text.",
                         "invalid-passphrase");
    }
    m_core.m_extensions->openSecretVault(create, std::move(pass));
    return extensionVaultStatusJson();
}

Json RuntimeIpcV2::handleExtensionVaultLock()
{
    if (m_core.m_extensions == nullptr) {
        return makeError("Extensions host is unavailable", "unavailable");
    }
    m_core.m_extensions->lockSecretVault();
    return extensionVaultStatusJson();
}

// ============================================================================
// 10. Radio
// ============================================================================

