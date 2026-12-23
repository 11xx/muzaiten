#include "runtime/RuntimeIpcV2Internal.h"

namespace muzaiten::runtime_ipc_detail {

void wipeQString(QString &text)
{
    if (!text.isEmpty()) {
        auto *ptr = reinterpret_cast<volatile unsigned char *>(text.data());
        const qsizetype byteCount = text.size() * static_cast<qsizetype>(sizeof(QChar));
        for (qsizetype i = 0; i < byteCount; ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    text.clear();
}

QString vaultBackendRpcName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("memory");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("passphrase");
    }
    return QStringLiteral("keyring");
}

std::optional<ExtensionSecretBackend> parseVaultBackend(const QString &name)
{
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("keyring")) return ExtensionSecretBackend::Keyring;
    if (lower == QLatin1String("passphrase")) return ExtensionSecretBackend::Passphrase;
    if (lower == QLatin1String("memory") || lower == QLatin1String("session-memory")
        || lower == QLatin1String("session_memory")) {
        return ExtensionSecretBackend::SessionMemory;
    }
    return std::nullopt;
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

using muzaiten::runtime_ipc_detail::catalogueResultToJson;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mintUuidString;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseVaultBackend;
using muzaiten::runtime_ipc_detail::subjectKindName;
using muzaiten::runtime_ipc_detail::vaultBackendRpcName;
using muzaiten::runtime_ipc_detail::wipeQString;

std::optional<ExtensionCatalogue::SubjectKind> parseSubjectKind(const QString &name)
{
    using ExtensionCatalogue::SubjectKind;
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("track")) return SubjectKind::Track;
    if (lower == QLatin1String("recording")) return SubjectKind::Recording;
    if (lower == QLatin1String("release") || lower == QLatin1String("album")) return SubjectKind::Release;
    if (lower == QLatin1String("release_group") || lower == QLatin1String("release-group")) return SubjectKind::ReleaseGroup;
    if (lower == QLatin1String("artist")) return SubjectKind::Artist;
    if (lower == QLatin1String("work")) return SubjectKind::Work;
    if (lower == QLatin1String("playlist")) return SubjectKind::Playlist;
    if (lower == QLatin1String("genre")) return SubjectKind::Genre;
    if (lower == QLatin1String("link")) return SubjectKind::Link;
    return std::nullopt;
}

QString reportedScopeName(ExtensionCatalogue::ReportedScope scope)
{
    switch (scope) {
    case ExtensionCatalogue::ReportedScope::Unspecified: return QStringLiteral("unspecified");
    case ExtensionCatalogue::ReportedScope::Account: return QStringLiteral("account");
    case ExtensionCatalogue::ReportedScope::Public: return QStringLiteral("public");
    }
    return QStringLiteral("unspecified");
}

QString playabilityName(ExtensionCatalogue::Playability p)
{
    switch (p) {
    case ExtensionCatalogue::Playability::Unknown: return QStringLiteral("unknown");
    case ExtensionCatalogue::Playability::Playable: return QStringLiteral("playable");
    case ExtensionCatalogue::Playability::Unplayable: return QStringLiteral("unplayable");
    }
    return QStringLiteral("unknown");
}

template <typename T>
const T *factValue(const ExtensionCatalogue::Fact<T> &fact)
{
    return std::get_if<T>(&fact);
}

Json referenceToJson(const ExtensionCatalogue::Reference &ref)
{
    return Json{
        {"service", jsonqt::jstr(ref.service)},
        {"item", jsonqt::jstr(ref.item)},
        {"key", jsonqt::jstr(ref.key)},
    };
}

Json catalogueItemToJson(const ExtensionCatalogue::Item &item)
{
    Json src = referenceToJson(item.source.ref);
    src["scope"] = jsonqt::jstr(reportedScopeName(item.source.reportedScope));

    Json obj = {
        {"source", std::move(src)},
        {"kind", jsonqt::jstr(subjectKindName(item.kind))},
        {"playable", jsonqt::jstr(playabilityName(item.playability()))},
        {"deliverable", item.isDeliverable()},
        {"delivering_key", jsonqt::jstr(item.deliveringKey())},
    };

    if (!item.occurrenceKey.isEmpty()) obj["occurrence_key"] = jsonqt::jstr(item.occurrenceKey);
    if (item.addedAtMs) obj["added_at_ms"] = static_cast<std::int64_t>(*item.addedAtMs);
    if (item.editable) obj["editable"] = *item.editable;
    if (const auto *title = factValue(item.fields.title)) obj["title"] = jsonqt::jstr(*title);
    if (const auto *name = factValue(item.fields.name)) obj["name"] = jsonqt::jstr(*name);
    if (const auto *rel = factValue(item.fields.released)) obj["released"] = jsonqt::jstr(*rel);
    if (const auto *origRel = factValue(item.fields.originalReleased)) obj["original_released"] = jsonqt::jstr(*origRel);
    if (const auto *ver = factValue(item.fields.version)) obj["version"] = jsonqt::jstr(*ver);
    if (const auto *dur = factValue(item.fields.durationMs)) obj["duration_ms"] = static_cast<std::int64_t>(*dur);
    if (const auto *exp = factValue(item.fields.explicitContent)) obj["explicit"] = *exp;
    if (const auto *sup = factValue(item.supplier)) obj["supplier"] = jsonqt::jstr(*sup);

    if (const auto *credits = factValue(item.fields.credits)) {
        Json arr = Json::array();
        QString joined;
        for (const auto &c : *credits) {
            Json co = {{"name", jsonqt::jstr(c.name)}};
            if (c.join) co["join"] = jsonqt::jstr(*c.join);
            if (c.artist) {
                Json a = referenceToJson(c.artist->ref);
                a["scope"] = jsonqt::jstr(reportedScopeName(c.artist->reportedScope));
                co["artist"] = std::move(a);
            }
            arr.push_back(std::move(co));
            joined += c.name;
            if (c.join) joined += *c.join;
        }
        obj["credits"] = std::move(arr);
        if (!joined.isEmpty()) obj["artist"] = jsonqt::jstr(joined);
    }
    if (const auto *genres = factValue(item.fields.genres)) {
        obj["genres"] = jsonqt::toJsonStringArray(QStringList(genres->cbegin(), genres->cend()));
    }
    if (const auto *labels = factValue(item.fields.labels)) {
        obj["labels"] = jsonqt::toJsonStringArray(QStringList(labels->cbegin(), labels->cend()));
    }
    if (item.trackNumber) obj["track_number"] = *item.trackNumber;
    if (item.discNumber) obj["disc_number"] = *item.discNumber;
    if (!item.likeStatus.isEmpty()) obj["like_status"] = jsonqt::jstr(item.likeStatus);

    if (item.artwork) {
        Json art = {
            {"ref", jsonqt::jstr(item.artwork->ref)},
            {"handle", jsonqt::jstr(item.artwork->handle)},
        };
        if (item.artwork->sha256) art["sha256"] = item.artwork->sha256->toHex().toStdString();
        if (item.artwork->width) art["width"] = *item.artwork->width;
        if (item.artwork->height) art["height"] = *item.artwork->height;
        if (item.artwork->provisional) art["provisional"] = true;
        obj["artwork"] = std::move(art);
    }
    if (item.release) {
        Json rel = {{"title", jsonqt::jstr(item.release->title)}};
        if (item.release->ref) rel["ref"] = referenceToJson(*item.release->ref);
        obj["release"] = std::move(rel);
    }
    if (item.listing) {
        Json l = referenceToJson(item.listing->source.ref);
        l["scope"] = jsonqt::jstr(reportedScopeName(item.listing->source.reportedScope));
        l["playable"] = jsonqt::jstr(playabilityName(item.listing->playable));
        if (const auto *form = factValue(item.listing->form)) l["form"] = jsonqt::jstr(*form);
        if (!item.listing->identifiers.isEmpty()) {
            l["identifiers"] = jsonqt::toJsonStringArray(
                QStringList(item.listing->identifiers.cbegin(), item.listing->identifiers.cend()));
        }
        if (const auto *qual = factValue(item.listing->quality)) {
            Json qa = Json::array();
            for (const auto &r : *qual) {
                Json ro = Json::object();
                if (r.codec) ro["codec"] = jsonqt::jstr(*r.codec);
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
    QString kindName = QStringLiteral("text");
    switch (c.kind) {
    case K::Group: kindName = QStringLiteral("group"); break;
    case K::Heading: kindName = QStringLiteral("heading"); break;
    case K::Header: kindName = QStringLiteral("header"); break;
    case K::Text: kindName = QStringLiteral("text"); break;
    case K::List: kindName = QStringLiteral("list"); break;
    case K::Grid: kindName = QStringLiteral("grid"); break;
    case K::Action: kindName = QStringLiteral("action"); break;
    }
    QString actionName = QStringLiteral("unavailable");
    switch (c.action) {
    case A::OpenDestination: actionName = QStringLiteral("open_destination"); break;
    case A::Search: actionName = QStringLiteral("search"); break;
    case A::Enqueue: actionName = QStringLiteral("enqueue"); break;
    case A::PlayNext: actionName = QStringLiteral("play_next"); break;
    case A::PlayNow: actionName = QStringLiteral("play_now"); break;
    case A::Rate: actionName = QStringLiteral("rate"); break;
    case A::Prefer: actionName = QStringLiteral("prefer"); break;
    case A::Invoke: actionName = QStringLiteral("invoke"); break;
    case A::Unavailable: actionName = QStringLiteral("unavailable"); break;
    }

    Json obj = {
        {"kind", jsonqt::jstr(kindName)},
        {"text", jsonqt::jstr(c.text)},
    };
    if (!c.subtitle.isEmpty()) obj["subtitle"] = jsonqt::jstr(c.subtitle);
    if (!c.target.isEmpty()) obj["target"] = jsonqt::jstr(c.target);
    if (c.kind == K::Action) {
        obj["action"] = jsonqt::jstr(actionName);
        obj["action_index"] = c.actionIndex;
        if (c.actionRow >= 0) obj["action_row"] = c.actionRow;
        if (c.rating >= 0) obj["rating"] = c.rating;
        if (!c.preference.isEmpty()) obj["preference"] = jsonqt::jstr(c.preference);
    }
    if (!c.rows.isEmpty()) {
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
    if (!c.children.isEmpty()) {
        Json childrenArr = Json::array();
        for (const auto &child : c.children) childrenArr.push_back(componentToJson(child));
        obj["children"] = std::move(childrenArr);
    }
    return obj;
}

} // namespace

namespace muzaiten::runtime_ipc_detail {

Json catalogueResultToJson(const QString &routeId, quint64 serial, const ExtensionCatalogue::Result &res)
{
    QString modeName = QStringLiteral("flat");
    switch (res.presentation.mode) {
    case ExtensionCatalogue::Presentation::Mode::Flat: modeName = QStringLiteral("flat"); break;
    case ExtensionCatalogue::Presentation::Mode::Layout: modeName = QStringLiteral("layout"); break;
    case ExtensionCatalogue::Presentation::Mode::Fallback: modeName = QStringLiteral("fallback"); break;
    }
    Json comps = Json::array();
    for (const auto &c : res.presentation.components) comps.push_back(componentToJson(c));

    Json out = {
        {"route_id", jsonqt::jstr(routeId)},
        {"serial", static_cast<std::int64_t>(serial)},
        {"collection_kind", jsonqt::jstr(res.collectionKind)},
        {"ordering", jsonqt::jstr(res.ordering)},
        {"session", Json{
            {"extension_id", jsonqt::jstr(res.session.extension)},
            {"connection_id", jsonqt::jstr(res.session.connection.id)},
            {"connection_generation", static_cast<std::int64_t>(res.session.connection.generation)},
            {"process_generation", static_cast<std::int64_t>(res.session.processGeneration)},
        }},
        {"presentation", Json{
            {"mode", jsonqt::jstr(modeName)},
            {"components", std::move(comps)},
        }},
    };

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        out["kind"] = "page";
        Json items = Json::array();
        for (const auto &it : page->items) items.push_back(catalogueItemToJson(it));
        out["items"] = std::move(items);
        out["next_cursor"] = jsonqt::jstr(page->next);
        out["has_more"] = !page->next.isEmpty();
        if (page->totalCount) out["total_count"] = *page->totalCount;
        else out["total_count"] = nullptr;
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        out["kind"] = "item";
        out["item"] = catalogueItemToJson(*rootItem);
        Json items = Json::array();
        for (const auto &it : res.detailItems) items.push_back(catalogueItemToJson(it));
        out["items"] = std::move(items);
        out["next_cursor"] = jsonqt::jstr(res.detailNext);
        out["has_more"] = !res.detailNext.isEmpty();
        if (res.detailTotalCount) out["total_count"] = *res.detailTotalCount;
        else out["total_count"] = nullptr;
        out["detail_dynamic"] = res.detailDynamic;
    }
    return out;
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

QString extensionIdFromArgs(const Json &args)
{
    QString id = jsonqt::qstr(args, "id").trimmed();
    if (id.isEmpty()) {
        id = jsonqt::qstr(args, "extension_id").trimmed();
    }
    return id;
}

QString signInStateName(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return QStringLiteral("idle");
    }
    switch (state) {
    case Pending: return QStringLiteral("pending");
    case Finished: return QStringLiteral("finished");
    case Cancelled: return QStringLiteral("cancelled");
    case TimedOut: return QStringLiteral("timed_out");
    case Unavailable: return QStringLiteral("unavailable");
    case Failed: return QStringLiteral("failed");
    case Invalidated: return QStringLiteral("invalidated");
    }
    return QStringLiteral("unavailable");
}

QString signInStateMessage(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return {};
    }
    switch (state) {
    case Pending: return QStringLiteral("Waiting for the extension's sign-in request.");
    case Finished: return QStringLiteral("Sign-in interaction finished. Checking account readiness.");
    case Cancelled: return QStringLiteral("Sign-in cancelled.");
    case TimedOut: return QStringLiteral("Sign-in timed out.");
    case Unavailable: return QStringLiteral("Native sign-in is unavailable for this connection.");
    case Failed: return QStringLiteral("The extension could not complete sign-in.");
    case Invalidated: return QStringLiteral("Sign-in ended because the extension or connection changed.");
    }
    return {};
}

Json serializeSignInView(const QString &extensionId, const ExtensionSignIn::View &view, bool hasSession)
{
    using namespace ExtensionSignIn;
    const bool active = view.state == State::Pending;
    const bool done = hasSession && view.state != State::Pending;
    const bool succeeded = view.state == State::Finished;
    const QString stateStr = signInStateName(view.state, hasSession);
    QString stage = stateStr;
    QString statusText = signInStateMessage(view.state, hasSession);
    QString errorText;
    if (hasSession && (view.state == State::TimedOut || view.state == State::Unavailable
                       || view.state == State::Failed || view.state == State::Invalidated)) {
        errorText = statusText;
    }

    QString message = statusText;
    QString ticket;
    bool waiting = false;
    QString promptKind;
    QString actionLabel;
    QString promptLabel;
    bool promptSecret = false;
    QString inputKind;
    bool canAnswer = false;
    bool canLaunch = false;
    QString launchUrl;
    QString verificationUri;
    QString userCode;
    Json choicesArr = Json::array();
    Json fieldsArr = Json::array();

    if (active && !view.prompt) {
        stage = QStringLiteral("waiting");
    } else if (view.prompt) {
        const Prompt &prompt = *view.prompt;
        ticket = prompt.ticket;
        waiting = prompt.waiting;
        if (!prompt.purpose.isEmpty()) {
            message = prompt.purpose;
        }
        if (std::holds_alternative<Confirm>(prompt.form)) {
            stage = QStringLiteral("confirm");
            promptKind = QStringLiteral("confirm");
            actionLabel = QStringLiteral("Confirm");
            promptLabel = QStringLiteral("Confirm");
            statusText = message;
            canAnswer = true;
        } else if (const auto *choose = std::get_if<Choose>(&prompt.form)) {
            stage = QStringLiteral("choose");
            promptKind = QStringLiteral("choose");
            actionLabel = QStringLiteral("Continue");
            promptLabel = QStringLiteral("Choose an option");
            statusText = message;
            canAnswer = true;
            for (const auto &opt : choose->options) {
                choicesArr.push_back(Json{
                    {"id", jsonqt::jstr(opt.id)},
                    {"label", jsonqt::jstr(opt.label)},
                });
            }
            fieldsArr.push_back(Json{
                {"id", "value"},
                {"label", jsonqt::jstr(promptLabel)},
                {"kind", "choice"},
                {"masked", false},
                {"required", true},
                {"options", choicesArr},
            });
        } else if (const auto *open = std::get_if<OpenUrl>(&prompt.form)) {
            stage = QStringLiteral("open_url");
            promptKind = QStringLiteral("open_url");
            actionLabel = QStringLiteral("Open browser");
            promptLabel = QStringLiteral("Browser sign-in");
            launchUrl = open->url;
            verificationUri = launchUrl;
            const auto parsedOpen = muzaiten::native::parseUrl(open->url.toStdString());
            const QString openAuthority = parsedOpen ? QString::fromStdString(parsedOpen->authority) : open->url;
            statusText = QStringLiteral("Open %1 in the browser?").arg(openAuthority);
            canLaunch = true;
        } else if (std::holds_alternative<Loopback>(prompt.form)) {
            stage = prompt.waiting ? QStringLiteral("loopback_waiting") : QStringLiteral("loopback");
            promptKind = QStringLiteral("loopback_wait");
            actionLabel = QStringLiteral("Wait for callback");
            promptLabel = QStringLiteral("Browser callback");
            statusText = prompt.waiting ? QStringLiteral("Waiting for the browser callback.") : message;
            canAnswer = !prompt.waiting;
        } else if (const auto *device = std::get_if<DeviceCode>(&prompt.form)) {
            stage = QStringLiteral("device_code");
            promptKind = QStringLiteral("device_code");
            actionLabel = QStringLiteral("Open browser");
            promptLabel = QStringLiteral("Device code");
            launchUrl = device->url;
            verificationUri = launchUrl;
            userCode = device->code;
            statusText = QStringLiteral("Copy or note this code before opening the browser.");
            canLaunch = true;
        } else if (const auto *masked = std::get_if<MaskedInput>(&prompt.form)) {
            stage = QStringLiteral("masked_input");
            promptKind = QStringLiteral("masked_input");
            actionLabel = QStringLiteral("Submit");
            inputKind = masked->credential;
            promptLabel = masked->credential == QLatin1String("password")
                ? QStringLiteral("Password")
                : (masked->credential == QLatin1String("token")
                    ? QStringLiteral("Access token")
                    : QStringLiteral("One-time code"));
            promptSecret = true;
            statusText = message;
            canAnswer = true;
            fieldsArr.push_back(Json{
                {"id", "value"},
                {"label", jsonqt::jstr(promptLabel)},
                {"kind", jsonqt::jstr(inputKind)},
                {"masked", true},
                {"required", true},
                {"max_bytes", 1024},
            });
        }
    }

    const QString title = view.extensionName.isEmpty()
        ? QStringLiteral("Sign in")
        : QStringLiteral("Sign in to %1").arg(view.extensionName);

    return Json{
        {"extension_id", jsonqt::jstr(extensionId)},
        {"extension_name", jsonqt::jstr(view.extensionName)},
        {"connection_id", jsonqt::jstr(view.connectionId)},
        {"active", active},
        {"state", jsonqt::jstr(stateStr)},
        {"stage", jsonqt::jstr(stage)},
        {"title", jsonqt::jstr(title)},
        {"message", jsonqt::jstr(message)},
        {"status_text", jsonqt::jstr(statusText)},
        {"error", jsonqt::jstr(errorText)},
        {"done", done},
        {"succeeded", succeeded},
        {"ticket", jsonqt::jstr(ticket)},
        {"waiting", waiting},
        {"prompt_kind", jsonqt::jstr(promptKind)},
        {"action_label", jsonqt::jstr(actionLabel)},
        {"prompt_label", jsonqt::jstr(promptLabel)},
        {"prompt_secret", promptSecret},
        {"input_kind", jsonqt::jstr(inputKind)},
        {"can_answer", canAnswer},
        {"can_launch", canLaunch},
        {"can_cancel", active},
        {"launch_url", jsonqt::jstr(launchUrl)},
        {"verification_uri", jsonqt::jstr(verificationUri)},
        {"user_code", jsonqt::jstr(userCode)},
        {"choices", std::move(choicesArr)},
        {"fields", std::move(fieldsArr)},
    };
}

QString vaultBackendDisplayName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("OS keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("Memory for this session");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("Passphrase vault");
    }
    return QStringLiteral("OS keyring");
}

QString vaultResultName(ExtensionSecrets::Result result)
{
    using R = ExtensionSecrets::Result;
    switch (result) {
    case R::Ok: return QStringLiteral("ok");
    case R::Missing: return QStringLiteral("missing");
    case R::Locked: return QStringLiteral("locked");
    case R::Denied: return QStringLiteral("denied");
    case R::Unavailable: return QStringLiteral("unavailable");
    case R::Busy: return QStringLiteral("busy");
    case R::Cancelled: return QStringLiteral("cancelled");
    case R::ReadOnly: return QStringLiteral("read_only");
    case R::Damaged: return QStringLiteral("damaged");
    case R::Unsupported: return QStringLiteral("unsupported");
    case R::AuthenticationFailed: return QStringLiteral("authentication_failed");
    case R::InvalidPassphrase: return QStringLiteral("invalid_passphrase");
    case R::WrongProfile: return QStringLiteral("wrong_profile");
    case R::Conflict: return QStringLiteral("conflict");
    case R::VolatileDestination: return QStringLiteral("volatile_destination");
    }
    return QStringLiteral("unavailable");
}

QString vaultStorageDescription(ExtensionSecretStatus status)
{
    if (status.backend == ExtensionSecretBackend::SessionMemory) {
        return QStringLiteral("Stored in memory for this session only.");
    }
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked:
    case ExtensionSecretHealth::Ready:
        return QStringLiteral("Managed automatically by your desktop OS keyring.");
    case ExtensionSecretHealth::Locked:
        return QStringLiteral("The OS keyring is locked. Unlock it in your desktop and retry.");
    case ExtensionSecretHealth::Denied:
        return QStringLiteral("The OS keyring denied access.");
    default:
        return QStringLiteral("OS keyring unavailable. Switch to Passphrase vault or Memory for this session.");
    }
}

QString vaultStateDescription(ExtensionSecrets::VaultState vault, ExtensionSecretBackend backend, bool vaultExists)
{
    using R = ExtensionSecrets::Result;
    if (vault.opening) {
        return QStringLiteral("Checking passphrase vault...");
    }
    if (backend != ExtensionSecretBackend::Passphrase) {
        if (vault.unlocked) {
            return QStringLiteral("Passphrase vault unlocked (not active while %1 is selected).")
                .arg(vaultBackendDisplayName(backend));
        }
        if (vault.result == R::Ok || vault.result == R::Missing || vault.result == R::Locked) {
            return QStringLiteral("Passphrase vault is optional. Use it only if your desktop has no OS keyring or you want to copy credentials.");
        }
    }
    switch (vault.result) {
    case R::Ok:
    case R::Missing:
        if (vault.unlocked) return QStringLiteral("Passphrase vault unlocked.");
        return QStringLiteral("Create a passphrase vault for this profile.");
    case R::Locked:
        return vaultExists
            ? QStringLiteral("The passphrase vault is locked.")
            : QStringLiteral("Create a passphrase vault for this profile.");
    case R::Denied: return QStringLiteral("Check the passphrase vault's file permissions.");
    case R::VolatileDestination:
    case R::Unavailable: return QStringLiteral("The passphrase vault is unavailable.");
    case R::ReadOnly: return QStringLiteral("The passphrase vault is read-only.");
    case R::Damaged: return QStringLiteral("The passphrase vault is damaged.");
    case R::Unsupported: return QStringLiteral("This passphrase vault format or KDF is unsupported.");
    case R::WrongProfile: return QStringLiteral("The passphrase vault belongs to a different profile.");
    case R::AuthenticationFailed:
        return QStringLiteral("The passphrase did not authenticate this vault. Check the passphrase and try again.");
    case R::InvalidPassphrase:
        return QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text.");
    case R::Conflict: return QStringLiteral("A passphrase vault already exists. Use Unlock vault.");
    case R::Busy: return QStringLiteral("Credential storage is busy. Try again.");
    case R::Cancelled: return QStringLiteral("The vault operation was cancelled.");
    }
    return QStringLiteral("The passphrase vault is unavailable.");
}

bool isFatalCatalogueErrorCode(const QString &code)
{
    return code == QLatin1String("capability_denied")
        || code == QLatin1String("extension_unavailable")
        || code == QLatin1String("route_invalidated")
        || code == QLatin1String("route-invalidated")
        || code == QLatin1String("stale_connection");
}

constexpr qint64 kClosedCatalogueErrorTtlMs = 5LL * 60 * 1000;
constexpr qsizetype kMaxClosedCatalogueErrors = 64;

qint64 closedCatalogueNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

QVector<Track> RuntimeIpcV2::findCachedExtensionTracks(const QString &uri, const QString &connectionId) const
{
    QVector<Track> exactMatches;
    QVector<Track> publicMatches;
    const std::string uriStd = uri.toStdString();
    const std::string connStd = connectionId.toStdString();
    const auto targetRef = MediaRef::fromUri(uriStd);
    if (!targetRef) return exactMatches;
    const auto routing = m_core.serviceRouting();

    const auto matchItem = [&](const ExtensionCatalogue::Session &session,
                               const ExtensionCatalogue::Item &item) {
        if (!connectionId.isEmpty() && session.connection.id != connectionId) return;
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
        QVector<Track> batch{std::move(*projected)};
        m_core.hydrateExtensionTracks(batch);
        if (isPublicOnRoute) {
            publicMatches.push_back(std::move(batch.front()));
        } else {
            exactMatches.push_back(std::move(batch.front()));
        }
    };

    const auto matchResult = [&](const ExtensionCatalogue::Result &res) {
        if (!connectionId.isEmpty() && res.session.connection.id != connectionId) return;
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
        const CatalogueRouteState &route = it.value();
        if (route.lastDetailResult) {
            matchResult(*route.lastDetailResult);
        }
        if (route.lastPageResult) {
            matchResult(*route.lastPageResult);
        }
    }
    return !exactMatches.isEmpty() ? exactMatches : publicMatches;
}

std::optional<Track> RuntimeIpcV2::findCachedExtensionTrack(const QString &uri, const QString &connectionId) const
{
    auto matches = findCachedExtensionTracks(uri, connectionId);
    if (matches.isEmpty()) return std::nullopt;
    return std::move(matches.front());
}

Json RuntimeIpcV2::serializeCatalogueResult(const QString &routeId, quint64 serial,
                                            const ExtensionCatalogue::Result &res) const
{
    Json out = catalogueResultToJson(routeId, serial, res);
    const auto route = m_catalogueRoutes.constFind(routeId);
    if (route != m_catalogueRoutes.cend() && route->lastDetailSerial == serial
        && !route->observedRevision.isEmpty()
        && jsonqt::qstr(jsonqt::fieldObject(out, "item"), "kind") == QLatin1String("playlist"))
        out["observed_revision"] = jsonqt::jstr(route->observedRevision);
    if (!m_core.m_selectedHistory) return out;
    const auto routing = m_core.serviceRouting();
    const QString &extId = res.session.extension;
    const QString &connId = res.session.connection.id;

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        QVector<Track> projected;
        QVector<int> itemIndices;
        projected.reserve(page->items.size());
        itemIndices.reserve(page->items.size());
        for (int i = 0; i < page->items.size(); ++i) {
            if (auto t = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), page->items.at(i), false)) {
                projected.push_back(std::move(*t));
                itemIndices.push_back(i);
            }
        }
        if (!projected.isEmpty()) {
            m_core.hydrateExtensionTracks(projected, /*fresherLive=*/true);
            std::optional<muzaiten::domain::CoreStore> coreReader;
            const auto lookupCoreIds = [&](const Track &t, QString &recOut, QString &relOut) {
                if (t.localCatalogue) {
                    recOut = QString::fromStdString(!t.localCatalogue->canonicalRecording.empty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording);
                    relOut = QString::fromStdString(t.localCatalogue->release);
                }
                if (recOut.isEmpty() && !t.extensionListingId.empty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId);
                            rec && *rec && !(*rec)->empty()) {
                            recOut = QString::fromStdString(**rec);
                        }
                    }
                }
            };
            Json items = jsonqt::fieldArray(out, "items");
            bool itemsChanged = false;
            for (int k = 0; k < projected.size(); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                QString recId;
                QString relId;
                lookupCoreIds(projected.at(k), recId, relId);
                const int idx = itemIndices.at(k);
                if ((eff >= 0 || !recId.isEmpty() || !relId.isEmpty()) && idx >= 0
                    && static_cast<std::size_t>(idx) < items.size() && items[idx].is_object()) {
                    Json &obj = items[idx];
                    if (eff >= 0) obj["effective_rating"] = eff;
                    if (!recId.isEmpty()) obj["recording_id"] = jsonqt::jstr(recId);
                    if (!relId.isEmpty()) obj["release_id"] = jsonqt::jstr(relId);
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out["items"] = std::move(items);
        }
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        QVector<Track> projected;
        QVector<int> itemIndices;
        projected.reserve(res.detailItems.size() + 1);
        itemIndices.reserve(res.detailItems.size() + 1);
        if (auto rt = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), *rootItem, false)) {
            projected.push_back(std::move(*rt));
            itemIndices.push_back(-1);
        }
        for (int i = 0; i < res.detailItems.size(); ++i) {
            if (auto t = ExtensionCatalogue::projectTrackFromItem(extId, connId, routing.get(), res.detailItems.at(i), false)) {
                projected.push_back(std::move(*t));
                itemIndices.push_back(i);
            }
        }
        if (!projected.isEmpty()) {
            m_core.hydrateExtensionTracks(projected, /*fresherLive=*/true);
            std::optional<muzaiten::domain::CoreStore> coreReader;
            const auto lookupCoreIds = [&](const Track &t, QString &recOut, QString &relOut) {
                if (t.localCatalogue) {
                    recOut = QString::fromStdString(!t.localCatalogue->canonicalRecording.empty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording);
                    relOut = QString::fromStdString(t.localCatalogue->release);
                }
                if (recOut.isEmpty() && !t.extensionListingId.empty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId);
                            rec && *rec && !(*rec)->empty()) {
                            recOut = QString::fromStdString(**rec);
                        }
                    }
                }
            };
            Json items = jsonqt::fieldArray(out, "items");
            bool itemsChanged = false;
            for (int k = 0; k < projected.size(); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                QString recId;
                QString relId;
                lookupCoreIds(projected.at(k), recId, relId);
                if (eff < 0 && recId.isEmpty() && relId.isEmpty()) continue;
                const int idx = itemIndices.at(k);
                if (idx < 0) {
                    Json obj = jsonqt::fieldObject(out, "item");
                    if (eff >= 0) obj["effective_rating"] = eff;
                    if (!recId.isEmpty()) obj["recording_id"] = jsonqt::jstr(recId);
                    if (!relId.isEmpty()) obj["release_id"] = jsonqt::jstr(relId);
                    out["item"] = std::move(obj);
                } else if (static_cast<std::size_t>(idx) < items.size() && items[idx].is_object()) {
                    Json &obj = items[idx];
                    if (eff >= 0) obj["effective_rating"] = eff;
                    if (!recId.isEmpty()) obj["recording_id"] = jsonqt::jstr(recId);
                    if (!relId.isEmpty()) obj["release_id"] = jsonqt::jstr(relId);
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
        || result.collectionKind == QLatin1String("generated");
    if (rootItem->editable.value_or(false) && !isGenerated) {
        return true;
    }
    auto observation = payload;
    if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting())) {
        return false;
    }
    const Json rootObj = jsonqt::fieldObject(observation, "item");
    const Json src = jsonqt::fieldObject(rootObj, "source");
    const QString service = jsonqt::qstr(src, "service");
    const QString key = jsonqt::qstr(src, "key");
    const QString account = jsonqt::qstr(observation, "account_pin");
    const QString extId = jsonqt::qstr(jsonqt::fieldObject(observation, "session"), "extension_id");
    if (service.isEmpty() || account.isEmpty() || key.isEmpty() || extId.isEmpty()) {
        return false;
    }
    const auto existing = ObservedPlaylists(m_core.m_stores.profile()).lookup(service, account, key);
    return !existing.empty() && jsonqt::qstr(existing, "extension") == extId;
}

Json RuntimeIpcV2::observeCatalogueResult(const Json &result, QString *errorOut)
{
    if (jsonqt::qstr(jsonqt::fieldObject(result, "item"), "kind") != QLatin1String("playlist"))
        return Json::object();
    QString error;
    auto route = m_catalogueRoutes.find(muzaiten::runtime_ipc_detail::parseCanonicalUuid(
        jsonqt::qstr(result, "route_id")));
    if (route == m_catalogueRoutes.end()) return Json::object();
    const auto previous = route->detailQuery.cursor.isEmpty() ? QString{} : route->observedRevision;
    auto observation = result;
    if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting())) {
        route->observedRevision.clear();
        if (errorOut) *errorOut = QStringLiteral("Open the matching provider account and refresh the playlist.");
        return Json::object();
    }
    const auto services = m_core.serviceRouting()->declaredServices(
        jsonqt::qstr(jsonqt::fieldObject(observation, "session"), "extension_id").toStdString());
    Json items = jsonqt::fieldArray(observation, "items");
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!items[i].is_object()) continue;
        Json &row = items[i];
        const Json source = jsonqt::fieldObject(row, "source");
        const Json listing = jsonqt::fieldObject(row, "listing");
        if (std::ranges::contains(services, jsonqt::qstr(source, "service").toStdString())
            && (listing.empty() || std::ranges::contains(services, jsonqt::qstr(listing, "service").toStdString()))) continue;
        row["exclude_artwork"] = true;
    }
    observation["items"] = std::move(items);
    const auto record = ObservedPlaylists(m_core.m_stores.profile()).observe(observation, &error, previous);
    route->observedRevision = jsonqt::qstr(record, "revision");
    if (record.empty()) {
        if (errorOut) *errorOut = error;
        muzaiten::native::logWarnf("Could not save playlist observation: %s", qPrintable(error));
        return Json::object();
    }
    notifyPlaylistsChanged();
    return record;
}


void RuntimeIpcV2::closeAllCatalogueRoutes()
{
    const auto routes = m_catalogueRoutes.keys();
    for (const QString &routeId : routes) {
        failCatalogueArtworkForRoute(routeId);
    }
    m_catalogueRoutes.clear();
    m_closedCatalogueErrors.clear();
    if (m_core.m_extensions != nullptr) {
        for (const QString &routeId : routes) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}


void RuntimeIpcV2::pruneClosedCatalogueErrors(qint64 nowMs)
{
    for (auto it = m_closedCatalogueErrors.begin(); it != m_closedCatalogueErrors.end();) {
        if (nowMs - it.value().closedAtMs >= kClosedCatalogueErrorTtlMs) {
            it = m_closedCatalogueErrors.erase(it);
        } else {
            ++it;
        }
    }
}

Json RuntimeIpcV2::closedCatalogueRouteError(const QString &routeId)
{
    const qint64 nowMs = closedCatalogueNowMs();
    pruneClosedCatalogueErrors(nowMs);
    if (!routeId.isEmpty()) {
        if (const auto errIt = m_closedCatalogueErrors.constFind(routeId);
            errIt != m_closedCatalogueErrors.cend()) {
            const Async::Error &err = errIt.value().error;
            Json out = makeError(
                err.message.empty() ? QStringLiteral("Catalogue route closed") : QString::fromStdString(err.message),
                err.code.empty() ? QStringLiteral("route_invalidated") : QString::fromStdString(err.code));
            out["route_closed"] = true;
            return out;
        }
    }
    Json out = makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    out["route_closed"] = true;
    return out;
}

void RuntimeIpcV2::CatalogueRouteState::supersede(bool detailOnly)
{
    for (qsizetype i = pending.size(); i-- > 0;) {
        if (detailOnly && !pending.at(i).detail()) continue;
        pending.takeAt(i).finish(makeError(QStringLiteral("Catalogue navigation changed"), QStringLiteral("stale_navigation")));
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

    const auto evictRoute = [&](const QString &message, const QString &code) {
        const QString routeExtensionId = it.value().extensionId;
        if (update.route == m_openingCatalogueRoute) {
            Async::Error err;
            err.message = message.toStdString();
            err.code = code.toStdString();
            m_openingCatalogueError = std::move(err);
        }
        auto pending = std::exchange(it.value().pending, {});
        m_catalogueRoutes.erase(it);
        failCatalogueArtworkForRoute(update.route);
        if (m_core.m_extensions != nullptr && m_core.m_extensions->hasCatalogueRoute(update.route)) {
            m_core.m_extensions->closeCatalogueRoute(update.route);
        }
        Json errObj = makeError(message, code);
        errObj["route_closed"] = true;
        if (std::ranges::any_of(pending, [](const auto &p) { return !p.replies.isEmpty(); })) {
            for (auto &p : pending) p.finish(errObj);
        }
        if (update.route != m_openingCatalogueRoute) {
            const qint64 nowMs = closedCatalogueNowMs();
            pruneClosedCatalogueErrors(nowMs);
            while (m_closedCatalogueErrors.size() >= kMaxClosedCatalogueErrors) {
                auto oldest = m_closedCatalogueErrors.begin();
                for (auto cand = std::next(oldest); cand != m_closedCatalogueErrors.end(); ++cand) {
                    if (cand.value().closedAtMs < oldest.value().closedAtMs) oldest = cand;
                }
                m_closedCatalogueErrors.erase(oldest);
            }
            Async::Error remembered;
            remembered.message = message.toStdString();
            remembered.code = code.toStdString();
            m_closedCatalogueErrors.insert(update.route, {std::move(remembered), nowMs});
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("catalogue_route_closed")},
                               Json{{"route_id", jsonqt::jstr(update.route)},
                                    {"extension_id", jsonqt::jstr(routeExtensionId)},
                                    {"code", jsonqt::jstr(code)},
                                    {"message", jsonqt::jstr(message)}});
        }
    };

    if (update.serial == 0) {
        evictRoute(QStringLiteral("Catalogue route invalidated"), QStringLiteral("route_invalidated"));
        return;
    }

    auto &route = it.value();
    const bool opening = route.opening && update.serial == route.initialSerial;
    auto match = std::ranges::find(route.pending, update.serial, &CatalogueRouteState::PendingQuery::serial);
    if (match == route.pending.end() && !opening) return;

    if (!update.reply.ok()) {
        const QString msg = update.reply.error.message.empty()
            ? QStringLiteral("Catalogue query failed")
            : QString::fromStdString(update.reply.error.message);
        const QString code = QString::fromStdString(update.reply.error.code);
        const bool hostDropped = (m_core.m_extensions == nullptr)
            || !m_core.m_extensions->hasCatalogueRoute(update.route);
        if (hostDropped || isFatalCatalogueErrorCode(code)) {
            evictRoute(msg, code);
            return;
        }
    }

    if (opening) route.opening = false;
    if (match != route.pending.end()) {
        auto request = route.pending.takeAt(match - route.pending.begin());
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
        if (!request.replies.isEmpty()) {
            request.finish(update.reply.ok()
                ? serializeCatalogueResult(update.route, update.serial, *update.reply.value)
                : makeError(update.reply.error.message.empty() ? QStringLiteral("Catalogue query failed")
                                                               : QString::fromStdString(update.reply.error.message),
                            QString::fromStdString(update.reply.error.code)));
        }
    }

    // A nonfatal first-page error still leaves an admitted host session.
    // Rediscover the route after each dispatch, which can fail synchronously.
    if (!opening) return;
    while ((it = m_catalogueRoutes.find(update.route)) != m_catalogueRoutes.end()) {
        auto &pending = it->pending;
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
    constexpr qsizetype kMaxCatalogueRoutesPerClient = 64;
    constexpr qsizetype kMaxTotalCatalogueRoutes = 256;
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = jsonqt::qstr(args, "extension_id").trimmed();
    const QString destination = jsonqt::qstr(args, "destination").trimmed();
    if (extensionId.isEmpty() || destination.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-open requires \"extension_id\" and \"destination\""),
                         QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    qsizetype clientRoutes = 0;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it->clientId == clientId) ++clientRoutes;
    }
    if (clientRoutes >= kMaxCatalogueRoutesPerClient || m_catalogueRoutes.size() >= kMaxTotalCatalogueRoutes) {
        return makeError(QStringLiteral("Too many open catalogue routes"), QStringLiteral("limit-exceeded"));
    }
    const QString routeId = mintUuidString();
    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = clientId;
    state.extensionId = extensionId;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialSerial = 1;
    state.pending.push_back({1, ExtensionCatalogue::Browse{destination, {}}, {}, {}});
    m_catalogueRoutes.insert(routeId, std::move(state));

    m_openingCatalogueRoute = routeId;
    m_openingCatalogueError.reset();
    const auto resetOpening = muzaiten::native::makeScopeGuard([this] {
        m_openingCatalogueRoute = {};
        m_openingCatalogueError.reset();
    });
    m_core.m_extensions->openCatalogueRoute(routeId, 1, extensionId, destination);
    if (!m_core.m_extensions->hasCatalogueRoute(routeId) || !m_catalogueRoutes.contains(routeId)) {
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        const QString msg = (m_openingCatalogueError && !m_openingCatalogueError->message.empty())
            ? QString::fromStdString(m_openingCatalogueError->message)
            : QStringLiteral("Catalogue route could not be opened");
        const QString code = (m_openingCatalogueError && !m_openingCatalogueError->code.empty())
            ? QString::fromStdString(m_openingCatalogueError->code)
            : QStringLiteral("extension_unavailable");
        return makeError(msg, code);
    }
    Json opened = {
        {"route_id", jsonqt::jstr(routeId)},
        {"serial", 1},
        {"extension_id", jsonqt::jstr(extensionId)},
        {"destination", jsonqt::jstr(destination)},
    };
    const auto active = m_core.m_extensions->activeConnectionId(extensionId);
    if (!active.isEmpty()) {
        for (const auto &extension : m_core.m_extensions->extensions()) {
            if (extension.id != extensionId) continue;
            for (const auto &account : extension.connections) {
                if (account.retired || account.ref.id != active) continue;
                opened["connection_id"] = jsonqt::jstr(active);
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
        jsonqt::qstr(args, "destination").trimmed(), {}});
}

Json RuntimeIpcV2::handleExtensionCatalogueSearch(const Json &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Search{jsonqt::qstr(args, "query"), {}});
}

Json RuntimeIpcV2::requestCataloguePage(const Json &args, ExtensionCatalogue::Query query)
{
    using namespace Qt::StringLiterals;
    using namespace ExtensionCatalogue;
    if (!m_core.m_extensions) return makeError(u"Extensions host is unavailable"_s);
    const auto routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(jsonqt::qstr(args, "route_id"));
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isEmpty() || it == m_catalogueRoutes.end()) return closedCatalogueRouteError(routeId);
    auto &route = it.value();
    if (!m_core.m_ipc || route.clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(u"Unknown catalogue route"_s, u"not-found"_s);
    const Json *supplied = jsonqt::findField(args, "cursor");
    const auto cursor = muzaiten::runtime_ipc_detail::parseCanonicalUuid(supplied ? jsonqt::qstrVal(*supplied) : QString{});
    const auto stale = [] { return makeError(u"Catalogue continuation is stale"_s, u"stale_cursor"_s); };
    if (supplied && !supplied->is_null()
        && (!supplied->is_string() || (!jsonqt::qstrVal(*supplied).isEmpty() && cursor.isEmpty()))) return stale();
    auto *browse = std::get_if<Browse>(&query);
    auto *detail = std::get_if<Detail>(&query);
    if (browse && !jsonqt::hasField(args, "destination")) browse->destination = route.destination;
    const auto pin = jsonqt::qstr(args, "account_pin").trimmed();
    if (!pin.isEmpty()) {
        const auto connection = m_core.serviceRouting()->connectionForAccountPin(route.extensionId.toStdString(), pin.toStdString());
        if (!connection || (route.lastSession && *connection != route.lastSession->connection.id.toStdString()))
            return makeError(u"Catalogue account is unavailable"_s, u"needs_sign_in"_s);
    }
    if (!cursor.isEmpty()) {
        if (detail) {
            if (!route.lastDetailResult || cursor != route.lastDetailResult->detailNext || detail->refresh)
                return stale();
            if (!jsonqt::hasField(args, "limit")) detail->limit = route.detailQuery.limit;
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
    const bool initial = browse && cursor.isEmpty() && browse->destination == route.destination && !route.initialConsumed;
    if (initial && route.cachedInitialUpdate) {
        route.initialConsumed = true;
        const auto update = std::exchange(route.cachedInitialUpdate, std::nullopt);
        return update->reply.ok() ? serializeCatalogueResult(routeId, update->serial, *update->reply.value)
            : makeError(update->reply.error.message.empty() ? u"Catalogue browse failed"_s : QString::fromStdString(update->reply.error.message),
                        QString::fromStdString(update->reply.error.code));
    }
    auto reply = m_core.m_ipc->deferReply();
    if (!reply) {
        if (m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(u"Deferred IPC reply is unavailable"_s);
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
    if (cursor.isEmpty()) route.supersede(detail != nullptr);
    const quint64 serial = ++route.nextSerial;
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
    const QString occurrence = jsonqt::qstr(args, "occurrence_id");
    if (!m_core.m_player || occurrence.isEmpty()) return nullptr;
    const int index = m_core.m_player->indexOfOccurrence(occurrence.toStdString());
    if (index < 0) return nullptr;
    return &m_core.m_player->queue().at(static_cast<std::size_t>(index));
}

Json RuntimeIpcV2::handleTrackEntityDetail(const Json &args)
{
    const auto *track = navigationTrack(args);
    const QString field = jsonqt::qstr(args, "field");
    const Json target = jsonqt::fieldObject(args, "target");
    if (!track || target.empty() || (field != QLatin1String("artist") && field != QLatin1String("album")))
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));

    // The visible row's authorization must still match the exact occurrence and live session.
    Json navigation = Json::object();
    addTrackNavigation(navigation, *track);
    const Json links = jsonqt::fieldObject(navigation, "entity_links");
    bool authorized = jsonqt::fieldObject(links, jsonqt::jstr(field)) == target;
    if (!authorized && field == QLatin1String("artist")) {
        auto withoutName = [](Json obj) {
            if (obj.is_object()) obj.erase("name");
            return obj;
        };
        const bool targetHasName = jsonqt::hasField(target, "name");
        const Json targetBase = targetHasName ? Json::object() : withoutName(target);
        const Json artists = jsonqt::fieldArray(links, "artists");
        for (const auto &entry : artists) {
            const Json candidate = entry.is_object() ? entry : Json::object();
            if (candidate == target || (!targetHasName && withoutName(candidate) == targetBase)) {
                authorized = true;
                break;
            }
        }
    }
    if (!authorized)
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));
    const auto session = m_core.m_extensions->readyTrackSession(*track, ExtensionCatalogue::capability);
    const auto kind = parseSubjectKind(jsonqt::qstr(target, "kind"));
    if (!session || !kind)
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    qsizetype clientRoutes = 0;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it->clientId == clientId) ++clientRoutes;
    }
    if (clientRoutes >= 64 || m_catalogueRoutes.size() >= 256) {
        return makeError(QStringLiteral("Too many open catalogue routes"), QStringLiteral("limit-exceeded"));
    }

    const QString routeId = mintUuidString();
    const QString destination = jsonqt::qstr(target, "destination");
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = m_core.m_ipc->currentIpcClientId();
    state.extensionId = session->extension;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialConsumed = true;
    const ExtensionCatalogue::Detail query{{
        jsonqt::qstr(target, "service").toStdString(),
        jsonqt::qstr(target, "item").toStdString(),
        jsonqt::qstr(target, "key").toStdString()}, *kind};
    state.pending.push_back({1, query, {}, {[this, routeId, destination, extension = session->extension,
                                             reply = std::move(reply)](Json result) {
        if (jsonqt::hasField(result, "error")) {
            m_catalogueRoutes.remove(routeId);
            m_core.m_extensions->closeCatalogueRoute(routeId);
        } else {
            result["extension_id"] = jsonqt::jstr(extension);
            result["destination"] = jsonqt::jstr(destination);
        }
        reply(std::move(result));
    }}});
    m_catalogueRoutes.insert(routeId, std::move(state));
    m_core.m_extensions->openCatalogueDetailRoute(routeId, 1, *session, destination, query);
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionCatalogueDetail(const Json &args)
{
    if (jsonqt::hasField(args, "target")) return handleTrackEntityDetail(args);
    const QString service = jsonqt::qstr(args, "service");
    const QString item = jsonqt::qstr(args, "item");
    const QString key = jsonqt::qstr(args, "key");
    const auto kind = parseSubjectKind(jsonqt::qstr(args, "kind"));
    if (key.isEmpty() || !kind) {
        return makeError(QStringLiteral("extension-catalogue-detail requires \"key\" and valid \"kind\""),
                         QStringLiteral("invalid-request"));
    }
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 50, 1, 200);
    return requestCataloguePage(args, ExtensionCatalogue::Detail{
        {service.toStdString(), item.toStdString(), key.toStdString()}, *kind, {}, limit, jsonqt::boolField(args, "refresh")});
}

Json RuntimeIpcV2::handleExtensionCatalogueClose(const Json &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(jsonqt::qstr(args, "route_id"));
    if (routeId.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-close requires \"route_id\""), QStringLiteral("invalid-request"));
    }
    const bool detailOnly = jsonqt::boolField(args, "detail_only", false);
    auto it = m_catalogueRoutes.find(routeId);
    if (it == m_catalogueRoutes.end() || !m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId()) {
        return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    }
    it->supersede(detailOnly);
    if (detailOnly) {
        m_core.m_extensions->closeCatalogueDetail(routeId);
    } else {
        failCatalogueArtworkForRoute(routeId);
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        m_core.m_extensions->closeCatalogueRoute(routeId);
    }
    return Json{
        {"closed", true},
        {"route_id", jsonqt::jstr(routeId)},
        {"detail_only", detailOnly},
    };
}

Json RuntimeIpcV2::handleExtensionCatalogueAction(const Json &args)
{
    const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(jsonqt::qstr(args, "route_id"));
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isEmpty() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (const Json *placementVal = jsonqt::findField(args, "placement")) {
        if (!placementVal->is_string()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(jsonqt::qstrVal(*placementVal));
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const bool detail = jsonqt::boolField(args, "detail", false);
    ExtensionCatalogue::ActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = jsonqt::hasField(args, "serial")
        ? static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "serial", 0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.index = jsonqt::intField(args, "index", 0);
    sel.subject = {
        jsonqt::qstr(args, "service").toStdString(),
        jsonqt::qstr(args, "item").toStdString(),
        jsonqt::qstr(args, "key").toStdString(),
    };
    sel.revision = jsonqt::hasField(args, "revision")
        ? static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "revision", 0)))
        : m_core.m_player->queueRevision();
    const Json input = jsonqt::fieldObject(args, "input");

    m_core.submitCatalogueAction(std::move(sel), input, std::move(reply), playIntent);
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionCatalogueDirectAction(const Json &args)
{
    const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(jsonqt::qstr(args, "route_id"));
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isEmpty() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    const QString action = jsonqt::qstr(args, "action").trimmed();
    if (action.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-direct-action requires \"action\""),
                         QStringLiteral("invalid-request"));
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (const Json *placementVal = jsonqt::findField(args, "placement")) {
        if (!placementVal->is_string()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(jsonqt::qstrVal(*placementVal));
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool detail = jsonqt::boolField(args, "detail", false);
    ExtensionCatalogue::DirectActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = jsonqt::hasField(args, "serial")
        ? static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "serial", 0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.action = action;
    sel.startIndex = jsonqt::intField(args, "start_index", 0);
    sel.revision = jsonqt::hasField(args, "revision")
        ? static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "revision", 0)))
        : m_core.m_player->queueRevision();

    const auto &cachedResult = detail ? it->lastDetailResult : it->lastPageResult;
    const Json *rowsVal = jsonqt::findField(args, "rows");
    const Json *itemsVal = jsonqt::findField(args, "items");
    if (jsonqt::boolField(args, "detail_root", false) && detail && cachedResult) {
        if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&cachedResult->content)) {
            sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(*rootItem, std::nullopt));
        }
    } else if (rowsVal && rowsVal->is_array() && cachedResult) {
        const QVector<ExtensionCatalogue::Item> *sourceItems = nullptr;
        if (detail) {
            sourceItems = &cachedResult->detailItems;
        } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&cachedResult->content)) {
            sourceItems = &page->items;
        }
        if (sourceItems != nullptr) {
            for (const auto &v : *rowsVal) {
                const int row = jsonqt::intVal(v, -1);
                if (row < 0 || row >= sourceItems->size()) {
                    reply(makeError(QStringLiteral("Invalid catalogue row"), QStringLiteral("invalid-request")));
                    return Json::object();
                }
                sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(sourceItems->at(row), row));
            }
        }
    } else if (itemsVal && itemsVal->is_array()) {
        for (const auto &v : *itemsVal) {
            const Json obj = v.is_object() ? v : Json::object();
            ExtensionCatalogue::DirectActionItem item;
            item.subject = {
                jsonqt::qstr(obj, "service").toStdString(),
                jsonqt::qstr(obj, "item").toStdString(),
                jsonqt::qstr(obj, "key").toStdString(),
            };
            if (jsonqt::hasField(obj, "row")) item.row = jsonqt::intField(obj, "row", -1);
            sel.items.push_back(std::move(item));
        }
    }

    if (cachedResult) {
        sel.collectionKind = cachedResult->collectionKind;
        sel.ordering = cachedResult->ordering;
        sel.continuationDynamic = sel.collectionKind == QLatin1String("generated");
        const bool follow = sel.action == QLatin1String("play_now")
            && jsonqt::boolField(args, "with_continuation", true);
        if (detail) {
            sel.continuationDetailRef = it->detailQuery.ref;
            sel.continuationDetailKind = it->detailQuery.kind;
            sel.continuationLimit = it->detailQuery.limit;
            if (follow) sel.continuationNext = cachedResult->detailNext;
        } else {
            if (const auto *search = std::get_if<ExtensionCatalogue::Search>(&it->pageQuery))
                sel.continuationSearch = search->query.isNull() ? QStringLiteral("") : search->query;
            else
                sel.continuationDestination = it->destination;
            if (follow) sel.continuationNext = std::get<ExtensionCatalogue::Page>(cachedResult->content).next;
        }
    }

    const auto observation = detail && sel.serial == it->lastDetailSerial ? it->observedRevision : QString{};
    m_core.submitDirectCatalogueAction(std::move(sel), std::move(reply), observation, playIntent);
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionAccountsList(const Json &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = jsonqt::qstr(args, "extension_id").trimmed();
    if (extensionId.isEmpty()) {
        return makeError(QStringLiteral("extension-accounts-list requires \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const auto alive = m_alive.token();
    m_core.m_extensions->listAccounts(
        extensionId,
        [this, alive, extensionId, reply = std::move(reply)](Async::Result<QVector<ExtensionAccountEntry>> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? QStringLiteral("Failed to list extension accounts")
                                                          : QString::fromStdString(res.error.message),
                                QString::fromStdString(res.error.code)));
                return;
            }
            Json arr = Json::array();
            for (const auto &acc : *res.value) {
                Json obj = {
                    {"id", jsonqt::jstr(acc.id)},
                    {"label", jsonqt::jstr(acc.label)},
                    {"handle", jsonqt::jstr(acc.handle)},
                    {"active", acc.active},
                    {"is_brand", acc.isBrand},
                };
                if (acc.avatar) {
                    obj["avatar"] = acc.avatar->toJson();
                }
                arr.push_back(std::move(obj));
            }
            Json payload = {
                {"extension_id", jsonqt::jstr(extensionId)},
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
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = jsonqt::qstr(args, "extension_id").trimmed();
    const QString accountId = jsonqt::qstr(args, "account_id").trimmed();
    if (extensionId.isEmpty() || accountId.isEmpty()) {
        return makeError(QStringLiteral("extension-account-switch requires \"extension_id\" and \"account_id\""),
                         QStringLiteral("invalid-request"));
    }
    const QString label = jsonqt::qstr(args, "label");
    const QString handle = jsonqt::qstr(args, "handle");
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const auto alive = m_alive.token();
    m_core.m_extensions->switchAccount(
        extensionId, accountId, label, handle,
        [this, alive, extensionId, accountId, reply = std::move(reply)](Async::Result<Json> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? QStringLiteral("Failed to switch extension account")
                                                          : QString::fromStdString(res.error.message),
                                QString::fromStdString(res.error.code)));
                return;
            }
            Json payload = {
                {"extension_id", jsonqt::jstr(extensionId)},
                {"account_id", jsonqt::jstr(accountId)},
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

void RuntimeIpcV2::cancelClientSignIns(quint64 clientId)
{
    if (clientId == 0) return;
    QVector<QPair<quint64, QString>> keys;
    for (auto it = m_clientSignInOwners.cbegin(); it != m_clientSignInOwners.cend(); ++it) {
        if (it.key().first == clientId) {
            keys.push_back(it.key());
        }
    }
    for (const auto &key : keys) {
        const QString owner = m_clientSignInOwners.take(key);
        if (m_core.m_extensions != nullptr && !owner.isEmpty()) {
            m_core.m_extensions->cancelSignIn(key.second, owner);
        }
    }
}

void RuntimeIpcV2::cancelAllSignIns()
{
    const auto owners = std::exchange(m_clientSignInOwners, {});
    if (m_core.m_extensions == nullptr) return;
    for (auto it = owners.cbegin(); it != owners.cend(); ++it) {
        if (!it.value().isEmpty()) {
            m_core.m_extensions->cancelSignIn(it.key().second, it.value());
        }
    }
}

Json RuntimeIpcV2::handleExtensionManagementOptions(const Json &args)
{
    const auto id = extensionIdFromArgs(args);
    if (!m_core.m_extensions) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto extensions = m_core.m_extensions->extensions();
    const auto found = std::ranges::find(extensions, id, &ExtensionStatus::id);
    if (found == extensions.end()) return makeError(QStringLiteral("Extension not found"), QStringLiteral("not-found"));
    const bool enabled = extensionCanInvokeActions(found->state);
    QStringList optional;
    for (const auto &capability : found->availableOptional) {
        if (enabled && !found->granted.contains(capability)) optional.append(capability);
    }
    const auto status = extensionStatusJson(*found);
    return Json{
        {"id", jsonqt::jstr(id)},
        {"name", jsonqt::jstr(found->name)},
        {"ungranted", jsonqt::toJsonStringArray(optional)},
        {"actions", enabled ? jsonqt::fieldValue(status, "actions") : Json::array()},
        {"connections", jsonqt::fieldValue(status, "connections")},
        {"backend", jsonqt::jstr(vaultBackendRpcName(m_core.m_extensions->secretStatus().backend))},
    };
}

Json RuntimeIpcV2::handleExtensionCapabilityGrant(const Json &args)
{
    const auto id = extensionIdFromArgs(args);
    const auto capability = jsonqt::qstr(args, "capability");
    auto *host = m_core.m_extensions;
    if (!host) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto statuses = host->extensions();
    const auto found = std::ranges::find(statuses, id, &ExtensionStatus::id);
    if (found == statuses.end() || !extensionCanInvokeActions(found->state) || !found->availableOptional.contains(capability)) {
        return makeError(QStringLiteral("This capability cannot be granted to the selected extension"),
                         QStringLiteral("invalid-request"));
    }
    if (!host->setEnabled(id, true, false, {capability})) {
        return makeError(host->lastError(), QStringLiteral("extension-grant-error"));
    }
    return handleExtensionManagementOptions(args);
}

Json RuntimeIpcV2::handleExtensionSettingsGet(const Json &args)
{
    auto *host = m_core.m_extensions;
    if (!host) {
        return makeError(QStringLiteral("Extensions are unavailable"), QStringLiteral("unavailable"));
    }
    const Json *idVal = jsonqt::findField(args, "extension_id");
    if (!idVal || !idVal->is_string() || !ExtensionSettings::isValidExtensionId(jsonqt::qstrVal(*idVal))) {
        return makeError(QStringLiteral("extension-settings-get requires a valid string \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    const auto res = host->extensionSettings(jsonqt::qstrVal(*idVal));
    if (!res.ok) {
        return makeError(res.errorMessage, res.errorCode);
    }
    return Json{
        {"extension_id", jsonqt::jstr(res.snapshot.extensionId)},
        {"settings", ExtensionSettings::schemaToJson(res.snapshot.settings)},
        {"values", res.snapshot.values},
        {"restart_required", res.snapshot.restartRequired},
    };
}

Json RuntimeIpcV2::handleExtensionSettingsSet(const Json &args)
{
    auto *host = m_core.m_extensions;
    if (!host) {
        return makeError(QStringLiteral("Extensions are unavailable"), QStringLiteral("unavailable"));
    }
    const Json *idVal = jsonqt::findField(args, "extension_id");
    if (!idVal || !idVal->is_string() || !ExtensionSettings::isValidExtensionId(jsonqt::qstrVal(*idVal))) {
        return makeError(QStringLiteral("extension-settings-set requires a valid string \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    const Json *resetVal = jsonqt::findField(args, "reset");
    const Json *valuesVal = jsonqt::findField(args, "values");
    if (resetVal && !resetVal->is_boolean()) {
        return makeError(QStringLiteral("extension-settings-set \"reset\" must be a boolean"),
                         QStringLiteral("invalid-request"));
    }
    const bool reset = resetVal ? resetVal->get<bool>() : false;
    ExtensionHost::ExtensionSettingsResult res;
    if (reset) {
        if (valuesVal) {
            return makeError(QStringLiteral("Specify either \"values\" or \"reset\": true, not both"),
                             QStringLiteral("invalid-request"));
        }
        res = host->resetExtensionSettings(jsonqt::qstrVal(*idVal));
    } else {
        if (!valuesVal || !valuesVal->is_object()) {
            return makeError(QStringLiteral("extension-settings-set requires a \"values\" object or \"reset\": true"),
                             QStringLiteral("invalid-request"));
        }
        res = host->setExtensionSettings(jsonqt::qstrVal(*idVal), *valuesVal);
    }
    if (!res.ok) {
        return makeError(res.errorMessage, res.errorCode);
    }
    return Json{
        {"extension_id", jsonqt::jstr(res.snapshot.extensionId)},
        {"settings", ExtensionSettings::schemaToJson(res.snapshot.settings)},
        {"values", res.snapshot.values},
        {"restart_required", res.snapshot.restartRequired},
    };
}

Json RuntimeIpcV2::handleExtensionCredentialsCopy(const Json &args)
{
    auto *host = m_core.m_extensions;
    if (!host) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto id = extensionIdFromArgs(args);
    const auto connection = ExtensionConnectionRef::read(args);
    const auto source = parseVaultBackend(jsonqt::qstr(args, "source"));
    const auto destination = parseVaultBackend(jsonqt::qstr(args, "destination"));
    if (id.isEmpty() || !connection || !source || !destination || *source == *destination
        || *destination == ExtensionSecretBackend::SessionMemory
        || !jsonqt::boolField(args, "confirmed")) {
        return makeError(QStringLiteral("Confirm the connection and credential storage locations"), QStringLiteral("invalid-request"));
    }
    if ((*source == ExtensionSecretBackend::Passphrase || *destination == ExtensionSecretBackend::Passphrase)
        && !host->secretVaultState().unlocked) {
        return makeError(QStringLiteral("Unlock the passphrase vault before copying credentials"), QStringLiteral("vault-locked"));
    }
    auto permit = std::make_shared<std::atomic_bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    host->transferSecrets(id, *connection, *source, *destination, false, permit,
        [send = std::make_shared<IpcServer::Reply>(std::move(reply))](ExtensionSecrets::TransferReport report) {
            if (!*send) return;
            if (report.result != ExtensionSecrets::Result::Ok) {
                return (*send)(makeError(QStringLiteral("Credential copy could not complete"), vaultResultName(report.result)));
            }
            Json copiedSlots = Json::array();
            for (const auto &row : report.entries) {
                copiedSlots.push_back(Json{
                    {"slot", jsonqt::jstr(row.slot)},
                    {"result", jsonqt::jstr(vaultResultName(row.result))},
                });
            }
            (*send)(Json{{"slots", std::move(copiedSlots)}});
        });
    return Json::object();
}

Json RuntimeIpcV2::handleExtensionSignInBegin(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-begin requires \"id\""), QStringLiteral("invalid-request"));
    }

    const auto statuses = m_core.m_extensions->extensions();
    const auto extIt = std::ranges::find_if(statuses, [&](const ExtensionStatus &s) { return s.id == id; });
    if (extIt == statuses.end()) {
        return makeError(QStringLiteral("Unknown extension"), QStringLiteral("not-found"));
    }

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QPair<quint64, QString> key{clientId, id};
    if (const auto existingOwner = m_clientSignInOwners.value(key); !existingOwner.isEmpty()) {
        const auto existingView = m_core.m_extensions->signInView(id, existingOwner);
        if (existingView.state == ExtensionSignIn::State::Pending) {
            return Json{
                {"started", false},
                {"view", serializeSignInView(id, existingView, /*hasSession=*/true)},
            };
        }
    }

    QString requestedConnId = jsonqt::qstr(args, "connection_id").trimmed();
    if (requestedConnId.isEmpty()) {
        requestedConnId = jsonqt::qstr(args, "connection").trimmed();
    }
    qint64 requestedGen = jsonqt::int64Field(args, "generation", 0);
    if (requestedGen <= 0) {
        requestedGen = jsonqt::int64Field(args, "connection_generation", 0);
    }

    std::optional<ExtensionConnectionRef> connRef;
    if (!requestedConnId.isEmpty()) {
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

    const QString owner = QStringLiteral("ipc:%1:%2")
        .arg(clientId)
        .arg(QString::fromStdString(muzaiten::native::randomHex(16)));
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

    m_clientSignInOwners.insert(key, owner);
    return Json{
        {"started", true},
        {"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

Json RuntimeIpcV2::handleExtensionSignInView(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-view requires \"id\""), QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return Json{{"view", serializeSignInView(id, {}, /*hasSession=*/false)}};
    }
    return Json{{"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

Json RuntimeIpcV2::handleExtensionSignInAnswer(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = jsonqt::qstr(args, "ticket").trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-answer requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }

    QString value;
    const auto wipeValue = muzaiten::native::makeScopeGuard([&value] { wipeQString(value); });
    if (const Json *valField = jsonqt::findField(args, "value")) {
        if (!valField->is_string()) {
            return makeError(QStringLiteral("extension-signin-answer \"value\" must be a string"),
                             QStringLiteral("invalid-request"));
        }
        value = jsonqt::qstrVal(*valField);
    } else if (const Json *fieldsVal = jsonqt::findField(args, "fields"); fieldsVal && fieldsVal->is_object()) {
        if (jsonqt::hasField(*fieldsVal, "value")) {
            value = jsonqt::qstr(*fieldsVal, "value");
        } else if (fieldsVal->size() == 1) {
            value = jsonqt::qstrVal(fieldsVal->begin().value());
        }
    }

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return makeError(QStringLiteral("No active sign-in for this extension"), QStringLiteral("not-found"));
    }

    const auto currentView = m_core.m_extensions->signInView(id, owner);
    if (currentView.state != ExtensionSignIn::State::Pending || !currentView.prompt
        || currentView.prompt->ticket != ticket) {
        return makeError(QStringLiteral("Sign-in ticket is stale or inactive"), QStringLiteral("invalid-request"));
    }

    if (std::holds_alternative<ExtensionSignIn::MaskedInput>(currentView.prompt->form)
        && !ExtensionSignIn::validMaskedValue(value)) {
        return makeError(QStringLiteral("Enter valid text of at most 1,024 UTF-8 bytes."),
                         QStringLiteral("invalid-request"));
    }
    if (const auto *choose = std::get_if<ExtensionSignIn::Choose>(&currentView.prompt->form)) {
        const bool match = std::ranges::any_of(choose->options, [&value](const auto &opt) { return opt.id == value; });
        if (!match) {
            return makeError(QStringLiteral("Invalid sign-in choice"), QStringLiteral("invalid-request"));
        }
    }

    m_core.m_extensions->answerSignIn(id, owner, ticket, value);
    wipeQString(value);
    return Json{{"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

Json RuntimeIpcV2::handleExtensionSignInLaunch(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = jsonqt::qstr(args, "ticket").trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-launch requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return makeError(QStringLiteral("No active sign-in for this extension"), QStringLiteral("not-found"));
    }
    const auto permit = m_core.m_extensions->prepareSignInLaunch(id, owner, ticket);
    if (!permit) {
        return makeError(QStringLiteral("Sign-in launch URL is unavailable for this ticket"),
                         QStringLiteral("unavailable"));
    }
    const QString url = permit->claim();
    if (url.isEmpty()) {
        return makeError(QStringLiteral("Sign-in launch permit expired or was already claimed"),
                         QStringLiteral("unavailable"));
    }
    const bool opened = jsonqt::hasField(args, "opened")
        ? jsonqt::boolField(args, "opened", true)
        : true;
    m_core.m_extensions->signInLaunched(id, owner, ticket, opened);
    return Json{
        {"url", jsonqt::jstr(url)},
        {"opened", opened},
        {"view", serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

Json RuntimeIpcV2::handleExtensionSignInCancel(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-cancel requires \"id\""), QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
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
    const QString vaultDesc = vaultStateDescription(vault, status.backend, vaultExists);
    const QString description = status.backend == ExtensionSecretBackend::Passphrase
        ? vaultDesc
        : vaultStorageDescription(status);
    return Json{
        {"backend", jsonqt::jstr(vaultBackendRpcName(status.backend))},
        {"backend_id", jsonqt::jstr(extensionSecretBackendName(status.backend))},
        {"secret_storage", status.toJson()},
        {"keyring_available", keyringAvailable},
        {"vault_exists", vaultExists},
        {"vault_unlocked", vault.unlocked},
        {"vault_opening", vault.opening},
        {"vault_result", jsonqt::jstr(vaultResultName(vault.result))},
        {"description", jsonqt::jstr(description)},
        {"vault_description", jsonqt::jstr(vaultDesc)},
    };
}

Json RuntimeIpcV2::handleExtensionVaultStatus()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    return extensionVaultStatusJson();
}

Json RuntimeIpcV2::handleExtensionVaultSelectBackend(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const auto backend = parseVaultBackend(jsonqt::qstr(args, "backend"));
    if (!backend) {
        return makeError(QStringLiteral("extension-vault-select-backend requires \"backend\" of keyring, passphrase, or memory"),
                         QStringLiteral("invalid-request"));
    }
    if (!m_core.m_extensions->selectSecretBackend(*backend)) {
        return makeError(QStringLiteral("Could not save the credential storage choice."),
                         QStringLiteral("unavailable"));
    }
    publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("vault")});
    return extensionVaultStatusJson();
}

Json RuntimeIpcV2::handleExtensionVaultOpen(const Json &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const bool create = jsonqt::boolField(args, "create", false);
    QString rawPassphrase = jsonqt::qstr(args, "passphrase");
    const auto wipeRaw = muzaiten::native::makeScopeGuard([&rawPassphrase] { wipeQString(rawPassphrase); });
    std::string rawPassStd = rawPassphrase.toStdString();
    const auto wipeStd = muzaiten::native::makeScopeGuard([&rawPassStd] { ExtensionSecrets::wipe(rawPassStd); });
    wipeQString(rawPassphrase);
    auto pass = ExtensionSecrets::passphrase(std::move(rawPassStd));
    if (!pass) {
        return makeError(QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text."),
                         QStringLiteral("invalid-passphrase"));
    }
    m_core.m_extensions->openSecretVault(create, std::move(pass));
    return extensionVaultStatusJson();
}

Json RuntimeIpcV2::handleExtensionVaultLock()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    m_core.m_extensions->lockSecretVault();
    return extensionVaultStatusJson();
}

// ============================================================================
// 10. Radio
// ============================================================================

