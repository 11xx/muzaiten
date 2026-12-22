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

QJsonObject referenceToJson(const ExtensionCatalogue::Reference &ref)
{
    return {
        {QStringLiteral("service"), ref.service},
        {QStringLiteral("item"), ref.item},
        {QStringLiteral("key"), ref.key},
    };
}

QJsonObject catalogueItemToJson(const ExtensionCatalogue::Item &item)
{
    QJsonObject src = referenceToJson(item.source.ref);
    src.insert(QStringLiteral("scope"), reportedScopeName(item.source.reportedScope));

    QJsonObject obj{
        {QStringLiteral("source"), src},
        {QStringLiteral("kind"), subjectKindName(item.kind)},
        {QStringLiteral("playable"), playabilityName(item.playability())},
        {QStringLiteral("deliverable"), item.isDeliverable()},
        {QStringLiteral("delivering_key"), item.deliveringKey()},
    };

    if (!item.occurrenceKey.isEmpty()) obj.insert(QStringLiteral("occurrence_key"), item.occurrenceKey);
    if (item.addedAtMs) obj.insert(QStringLiteral("added_at_ms"), *item.addedAtMs);
    if (item.editable) obj.insert(QStringLiteral("editable"), *item.editable);
    if (const auto *title = factValue(item.fields.title)) obj.insert(QStringLiteral("title"), *title);
    if (const auto *name = factValue(item.fields.name)) obj.insert(QStringLiteral("name"), *name);
    if (const auto *rel = factValue(item.fields.released)) obj.insert(QStringLiteral("released"), *rel);
    if (const auto *origRel = factValue(item.fields.originalReleased)) obj.insert(QStringLiteral("original_released"), *origRel);
    if (const auto *ver = factValue(item.fields.version)) obj.insert(QStringLiteral("version"), *ver);
    if (const auto *dur = factValue(item.fields.durationMs)) obj.insert(QStringLiteral("duration_ms"), static_cast<qint64>(*dur));
    if (const auto *exp = factValue(item.fields.explicitContent)) obj.insert(QStringLiteral("explicit"), *exp);
    if (const auto *sup = factValue(item.supplier)) obj.insert(QStringLiteral("supplier"), *sup);

    if (const auto *credits = factValue(item.fields.credits)) {
        QJsonArray arr;
        QString joined;
        for (const auto &c : *credits) {
            QJsonObject co{{QStringLiteral("name"), c.name}};
            if (c.join) co.insert(QStringLiteral("join"), *c.join);
            if (c.artist) {
                QJsonObject a = referenceToJson(c.artist->ref);
                a.insert(QStringLiteral("scope"), reportedScopeName(c.artist->reportedScope));
                co.insert(QStringLiteral("artist"), a);
            }
            arr.append(co);
            joined += c.name;
            if (c.join) joined += *c.join;
        }
        obj.insert(QStringLiteral("credits"), arr);
        if (!joined.isEmpty()) obj.insert(QStringLiteral("artist"), joined);
    }
    if (const auto *genres = factValue(item.fields.genres)) {
        obj.insert(QStringLiteral("genres"), QJsonArray::fromStringList(QStringList(genres->cbegin(), genres->cend())));
    }
    if (const auto *labels = factValue(item.fields.labels)) {
        obj.insert(QStringLiteral("labels"), QJsonArray::fromStringList(QStringList(labels->cbegin(), labels->cend())));
    }
    if (item.trackNumber) obj.insert(QStringLiteral("track_number"), *item.trackNumber);
    if (item.discNumber) obj.insert(QStringLiteral("disc_number"), *item.discNumber);
    if (!item.likeStatus.isEmpty()) obj.insert(QStringLiteral("like_status"), item.likeStatus);

    if (item.artwork) {
        QJsonObject art{
            {QStringLiteral("ref"), item.artwork->ref},
            {QStringLiteral("handle"), item.artwork->handle},
        };
        if (item.artwork->sha256) art.insert(QStringLiteral("sha256"), QString::fromLatin1(item.artwork->sha256->toHex()));
        if (item.artwork->width) art.insert(QStringLiteral("width"), *item.artwork->width);
        if (item.artwork->height) art.insert(QStringLiteral("height"), *item.artwork->height);
        if (item.artwork->provisional) art.insert(QStringLiteral("provisional"), true);
        obj.insert(QStringLiteral("artwork"), art);
    }
    if (item.release) {
        QJsonObject rel{{QStringLiteral("title"), item.release->title}};
        if (item.release->ref) rel.insert(QStringLiteral("ref"), referenceToJson(*item.release->ref));
        obj.insert(QStringLiteral("release"), rel);
    }
    if (item.listing) {
        QJsonObject l = referenceToJson(item.listing->source.ref);
        l.insert(QStringLiteral("scope"), reportedScopeName(item.listing->source.reportedScope));
        l.insert(QStringLiteral("playable"), playabilityName(item.listing->playable));
        if (const auto *form = factValue(item.listing->form)) l.insert(QStringLiteral("form"), *form);
        if (!item.listing->identifiers.isEmpty()) {
            l.insert(QStringLiteral("identifiers"),
                     QJsonArray::fromStringList(QStringList(item.listing->identifiers.cbegin(), item.listing->identifiers.cend())));
        }
        if (const auto *qual = factValue(item.listing->quality)) {
            QJsonArray qa;
            for (const auto &r : *qual) {
                QJsonObject ro;
                if (r.codec) ro.insert(QStringLiteral("codec"), *r.codec);
                if (r.bitDepth) ro.insert(QStringLiteral("bit_depth"), static_cast<qint64>(*r.bitDepth));
                if (r.sampleRateHz) ro.insert(QStringLiteral("sample_rate_hz"), static_cast<qint64>(*r.sampleRateHz));
                if (r.channels) ro.insert(QStringLiteral("channels"), static_cast<qint64>(*r.channels));
                if (r.bitrateKbps) ro.insert(QStringLiteral("bitrate_kbps"), static_cast<qint64>(*r.bitrateKbps));
                qa.append(ro);
            }
            l.insert(QStringLiteral("quality"), qa);
        }
        obj.insert(QStringLiteral("listing"), l);
    }
    return obj;
}

QJsonObject componentToJson(const ExtensionCatalogue::Component &c)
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

    QJsonObject obj{
        {QStringLiteral("kind"), kindName},
        {QStringLiteral("text"), c.text},
    };
    if (!c.subtitle.isEmpty()) obj.insert(QStringLiteral("subtitle"), c.subtitle);
    if (!c.target.isEmpty()) obj.insert(QStringLiteral("target"), c.target);
    if (c.kind == K::Action) {
        obj.insert(QStringLiteral("action"), actionName);
        obj.insert(QStringLiteral("action_index"), c.actionIndex);
        if (c.actionRow >= 0) obj.insert(QStringLiteral("action_row"), c.actionRow);
        if (c.rating >= 0) obj.insert(QStringLiteral("rating"), c.rating);
        if (!c.preference.isEmpty()) obj.insert(QStringLiteral("preference"), c.preference);
    }
    if (!c.rows.isEmpty()) {
        QJsonArray rowsArr;
        for (const int r : c.rows) rowsArr.append(r);
        obj.insert(QStringLiteral("rows"), rowsArr);
    }
    if (c.subject) {
        obj.insert(QStringLiteral("subject"), QJsonObject{
            {QStringLiteral("row"), c.subject->row},
            {QStringLiteral("cover"), c.subject->cover},
        });
    }
    if (!c.children.isEmpty()) {
        QJsonArray childrenArr;
        for (const auto &child : c.children) childrenArr.append(componentToJson(child));
        obj.insert(QStringLiteral("children"), childrenArr);
    }
    return obj;
}

} // namespace

namespace muzaiten::runtime_ipc_detail {

QJsonObject catalogueResultToJson(const QString &routeId, quint64 serial, const ExtensionCatalogue::Result &res)
{
    QString modeName = QStringLiteral("flat");
    switch (res.presentation.mode) {
    case ExtensionCatalogue::Presentation::Mode::Flat: modeName = QStringLiteral("flat"); break;
    case ExtensionCatalogue::Presentation::Mode::Layout: modeName = QStringLiteral("layout"); break;
    case ExtensionCatalogue::Presentation::Mode::Fallback: modeName = QStringLiteral("fallback"); break;
    }
    QJsonArray comps;
    for (const auto &c : res.presentation.components) comps.append(componentToJson(c));

    QJsonObject out{
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("serial"), static_cast<qint64>(serial)},
        {QStringLiteral("collection_kind"), res.collectionKind},
        {QStringLiteral("ordering"), res.ordering},
        {QStringLiteral("session"), QJsonObject{
            {QStringLiteral("extension_id"), res.session.extension},
            {QStringLiteral("connection_id"), res.session.connection.id},
            {QStringLiteral("connection_generation"), res.session.connection.generation},
            {QStringLiteral("process_generation"), static_cast<qint64>(res.session.processGeneration)},
        }},
        {QStringLiteral("presentation"), QJsonObject{
            {QStringLiteral("mode"), modeName},
            {QStringLiteral("components"), comps},
        }},
    };

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        out.insert(QStringLiteral("kind"), QStringLiteral("page"));
        QJsonArray items;
        for (const auto &it : page->items) items.append(catalogueItemToJson(it));
        out.insert(QStringLiteral("items"), items);
        out.insert(QStringLiteral("next_cursor"), page->next);
        out.insert(QStringLiteral("has_more"), !page->next.isEmpty());
        if (page->totalCount) out.insert(QStringLiteral("total_count"), *page->totalCount);
        else out.insert(QStringLiteral("total_count"), QJsonValue::Null);
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        out.insert(QStringLiteral("kind"), QStringLiteral("item"));
        out.insert(QStringLiteral("item"), catalogueItemToJson(*rootItem));
        QJsonArray items;
        for (const auto &it : res.detailItems) items.append(catalogueItemToJson(it));
        out.insert(QStringLiteral("items"), items);
        out.insert(QStringLiteral("next_cursor"), res.detailNext);
        out.insert(QStringLiteral("has_more"), !res.detailNext.isEmpty());
        if (res.detailTotalCount) out.insert(QStringLiteral("total_count"), *res.detailTotalCount);
        else out.insert(QStringLiteral("total_count"), QJsonValue::Null);
        out.insert(QStringLiteral("detail_dynamic"), res.detailDynamic);
    }
    return out;
}

} // namespace muzaiten::runtime_ipc_detail

namespace {

QString extensionIdFromArgs(const QJsonObject &args)
{
    QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        id = args.value(QStringLiteral("extension_id")).toString().trimmed();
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

QJsonObject serializeSignInView(const QString &extensionId, const ExtensionSignIn::View &view, bool hasSession)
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
    QJsonArray choicesArr;
    QJsonArray fieldsArr;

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
                choicesArr.append(QJsonObject{
                    {QStringLiteral("id"), opt.id},
                    {QStringLiteral("label"), opt.label},
                });
            }
            fieldsArr.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("value")},
                {QStringLiteral("label"), promptLabel},
                {QStringLiteral("kind"), QStringLiteral("choice")},
                {QStringLiteral("masked"), false},
                {QStringLiteral("required"), true},
                {QStringLiteral("options"), choicesArr},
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
            fieldsArr.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("value")},
                {QStringLiteral("label"), promptLabel},
                {QStringLiteral("kind"), inputKind},
                {QStringLiteral("masked"), true},
                {QStringLiteral("required"), true},
                {QStringLiteral("max_bytes"), 1024},
            });
        }
    }

    const QString title = view.extensionName.isEmpty()
        ? QStringLiteral("Sign in")
        : QStringLiteral("Sign in to %1").arg(view.extensionName);

    return {
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("extension_name"), view.extensionName},
        {QStringLiteral("connection_id"), view.connectionId},
        {QStringLiteral("active"), active},
        {QStringLiteral("state"), stateStr},
        {QStringLiteral("stage"), stage},
        {QStringLiteral("title"), title},
        {QStringLiteral("message"), message},
        {QStringLiteral("status_text"), statusText},
        {QStringLiteral("error"), errorText},
        {QStringLiteral("done"), done},
        {QStringLiteral("succeeded"), succeeded},
        {QStringLiteral("ticket"), ticket},
        {QStringLiteral("waiting"), waiting},
        {QStringLiteral("prompt_kind"), promptKind},
        {QStringLiteral("action_label"), actionLabel},
        {QStringLiteral("prompt_label"), promptLabel},
        {QStringLiteral("prompt_secret"), promptSecret},
        {QStringLiteral("input_kind"), inputKind},
        {QStringLiteral("can_answer"), canAnswer},
        {QStringLiteral("can_launch"), canLaunch},
        {QStringLiteral("can_cancel"), active},
        {QStringLiteral("launch_url"), launchUrl},
        {QStringLiteral("verification_uri"), verificationUri},
        {QStringLiteral("user_code"), userCode},
        {QStringLiteral("choices"), choicesArr},
        {QStringLiteral("fields"), fieldsArr},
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
    const auto targetRef = MediaRef::fromUri(uri);
    if (!targetRef) return exactMatches;
    const auto routing = m_core.serviceRouting();

    const auto matchItem = [&](const ExtensionCatalogue::Session &session,
                               const ExtensionCatalogue::Item &item) {
        if (!connectionId.isEmpty() && session.connection.id != connectionId) return;
        auto projected = ExtensionCatalogue::projectTrackFromItem(
            session.extension, session.connection.id, routing.get(), item, /*requireDeliverable=*/false);
        if (!projected) return;
        const bool isPublicOnRoute = !connectionId.isEmpty() && projected->extensionConnectionId.isEmpty();
        if (!connectionId.isEmpty() && !isPublicOnRoute && projected->extensionConnectionId != connectionId) return;
        bool matched = (projected->path == uri);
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

QJsonObject RuntimeIpcV2::serializeCatalogueResult(const QString &routeId, quint64 serial,
                                                   const ExtensionCatalogue::Result &res) const
{
    QJsonObject out = catalogueResultToJson(routeId, serial, res);
    const auto route = m_catalogueRoutes.constFind(routeId);
    if (route != m_catalogueRoutes.cend() && route->lastDetailSerial == serial
        && !route->observedRevision.isEmpty() && out.value(QStringLiteral("item")).toObject()
            .value(QStringLiteral("kind")) == QLatin1String("playlist"))
        out.insert(QStringLiteral("observed_revision"), route->observedRevision);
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
                    recOut = !t.localCatalogue->canonicalRecording.isEmpty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording;
                    relOut = t.localCatalogue->release;
                }
                if (recOut.isEmpty() && !t.extensionListingId.isEmpty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId.toStdString());
                            rec && *rec && !(*rec)->empty()) {
                            recOut = QString::fromStdString(**rec);
                        }
                    }
                }
            };
            QJsonArray items = out.value(QStringLiteral("items")).toArray();
            bool itemsChanged = false;
            for (int k = 0; k < projected.size(); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                QString recId;
                QString relId;
                lookupCoreIds(projected.at(k), recId, relId);
                const int idx = itemIndices.at(k);
                if ((eff >= 0 || !recId.isEmpty() || !relId.isEmpty()) && idx >= 0 && idx < items.size()) {
                    QJsonObject obj = items.at(idx).toObject();
                    if (eff >= 0) obj.insert(QStringLiteral("effective_rating"), eff);
                    if (!recId.isEmpty()) obj.insert(QStringLiteral("recording_id"), recId);
                    if (!relId.isEmpty()) obj.insert(QStringLiteral("release_id"), relId);
                    items.replace(idx, obj);
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out.insert(QStringLiteral("items"), items);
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
                    recOut = !t.localCatalogue->canonicalRecording.isEmpty()
                        ? t.localCatalogue->canonicalRecording
                        : t.localCatalogue->recording;
                    relOut = t.localCatalogue->release;
                }
                if (recOut.isEmpty() && !t.extensionListingId.isEmpty()) {
                    if (!coreReader) {
                        if (auto opened = muzaiten::domain::CoreStore::open(
                                m_core.m_selectedHistory->corePath())) {
                            coreReader.emplace(std::move(*opened));
                        }
                    }
                    if (coreReader) {
                        if (auto rec = coreReader->recordingForHeldListing(t.extensionListingId.toStdString());
                            rec && *rec && !(*rec)->empty()) {
                            recOut = QString::fromStdString(**rec);
                        }
                    }
                }
            };
            QJsonArray items = out.value(QStringLiteral("items")).toArray();
            bool itemsChanged = false;
            for (int k = 0; k < projected.size(); ++k) {
                const int eff = projected.at(k).effectiveRating0To100;
                QString recId;
                QString relId;
                lookupCoreIds(projected.at(k), recId, relId);
                if (eff < 0 && recId.isEmpty() && relId.isEmpty()) continue;
                const int idx = itemIndices.at(k);
                if (idx < 0) {
                    QJsonObject obj = out.value(QStringLiteral("item")).toObject();
                    if (eff >= 0) obj.insert(QStringLiteral("effective_rating"), eff);
                    if (!recId.isEmpty()) obj.insert(QStringLiteral("recording_id"), recId);
                    if (!relId.isEmpty()) obj.insert(QStringLiteral("release_id"), relId);
                    out.insert(QStringLiteral("item"), obj);
                } else if (idx < items.size()) {
                    QJsonObject obj = items.at(idx).toObject();
                    if (eff >= 0) obj.insert(QStringLiteral("effective_rating"), eff);
                    if (!recId.isEmpty()) obj.insert(QStringLiteral("recording_id"), recId);
                    if (!relId.isEmpty()) obj.insert(QStringLiteral("release_id"), relId);
                    items.replace(idx, obj);
                    itemsChanged = true;
                }
            }
            if (itemsChanged) out.insert(QStringLiteral("items"), items);
        }
    }
    return out;
}


QJsonObject AppCore::catalogueObservation(const ExtensionCatalogue::Result &result)
{
    return catalogueResultToJson({}, 0, result);
}

bool RuntimeIpcV2::shouldAutoObservePlaylist(const ExtensionCatalogue::Result &result,
                                             const QJsonObject &payload) const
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
    const auto rootObj = observation.value(QStringLiteral("item")).toObject();
    const auto src = rootObj.value(QStringLiteral("source")).toObject();
    const QString service = src.value(QStringLiteral("service")).toString();
    const QString key = src.value(QStringLiteral("key")).toString();
    const QString account = observation.value(QStringLiteral("account_pin")).toString();
    const QString extId = observation.value(QStringLiteral("session")).toObject()
        .value(QStringLiteral("extension_id")).toString();
    if (service.isEmpty() || account.isEmpty() || key.isEmpty() || extId.isEmpty()) {
        return false;
    }
    const auto existing = ObservedPlaylists(m_core.m_stores.profile()).lookup(service, account, key);
    return !existing.isEmpty() && existing.value(QStringLiteral("extension")).toString() == extId;
}

QJsonObject RuntimeIpcV2::observeCatalogueResult(const QJsonObject &result, QString *errorOut)
{
    if (result.value(QStringLiteral("item")).toObject().value(QStringLiteral("kind")) != QLatin1String("playlist"))
        return {};
    QString error;
    auto route = m_catalogueRoutes.find(muzaiten::runtime_ipc_detail::parseCanonicalUuid(
        result.value(QStringLiteral("route_id")).toString()));
    if (route == m_catalogueRoutes.end()) return {};
    const auto previous = route->detailQuery.cursor.isEmpty() ? QString{} : route->observedRevision;
    auto observation = result;
    if (!ObservedPlayback::bindObservation(observation, *m_core.serviceRouting())) {
        route->observedRevision.clear();
        if (errorOut) *errorOut = QStringLiteral("Open the matching provider account and refresh the playlist.");
        return {};
    }
    const auto services = m_core.serviceRouting()->declaredServices(
        observation.value(QStringLiteral("session")).toObject().value(QStringLiteral("extension_id")).toString());
    auto items = observation.value(QStringLiteral("items")).toArray();
    for (qsizetype i = 0; i < items.size(); ++i) {
        auto row = items.at(i).toObject();
        const auto source = row.value(QStringLiteral("source")).toObject();
        const auto listing = row.value(QStringLiteral("listing")).toObject();
        if (services.contains(source.value(QStringLiteral("service")).toString())
            && (listing.isEmpty() || services.contains(listing.value(QStringLiteral("service")).toString()))) continue;
        row.insert(QStringLiteral("exclude_artwork"), true);
        items.replace(i, row);
    }
    observation.insert(QStringLiteral("items"), items);
    const auto record = ObservedPlaylists(m_core.m_stores.profile()).observe(observation, &error, previous);
    route->observedRevision = record.value(QStringLiteral("revision")).toString();
    if (record.isEmpty()) {
        if (errorOut) *errorOut = error;
        muzaiten::native::logWarnf("Could not save playlist observation: %s", qPrintable(error));
        return {};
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

QJsonObject RuntimeIpcV2::closedCatalogueRouteError(const QString &routeId)
{
    const qint64 nowMs = closedCatalogueNowMs();
    pruneClosedCatalogueErrors(nowMs);
    if (!routeId.isEmpty()) {
        if (const auto errIt = m_closedCatalogueErrors.constFind(routeId);
            errIt != m_closedCatalogueErrors.cend()) {
            const Async::Error &err = errIt.value().error;
            QJsonObject out = makeError(
                err.message.isEmpty() ? QStringLiteral("Catalogue route closed") : err.message,
                err.code.isEmpty() ? QStringLiteral("route_invalidated") : err.code);
            out.insert(QStringLiteral("route_closed"), true);
            return out;
        }
    }
    QJsonObject out = makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    out.insert(QStringLiteral("route_closed"), true);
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
            err.message = message;
            err.code = code;
            m_openingCatalogueError = std::move(err);
        }
        auto pending = std::exchange(it.value().pending, {});
        m_catalogueRoutes.erase(it);
        failCatalogueArtworkForRoute(update.route);
        if (m_core.m_extensions != nullptr && m_core.m_extensions->hasCatalogueRoute(update.route)) {
            m_core.m_extensions->closeCatalogueRoute(update.route);
        }
        QJsonObject errObj = makeError(message, code);
        errObj.insert(QStringLiteral("route_closed"), true);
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
            remembered.message = message;
            remembered.code = code;
            m_closedCatalogueErrors.insert(update.route, {std::move(remembered), nowMs});
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("catalogue_route_closed")},
                               {{QStringLiteral("route_id"), update.route},
                                {QStringLiteral("extension_id"), routeExtensionId},
                                {QStringLiteral("code"), code},
                                {QStringLiteral("message"), message}});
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
        const QString msg = update.reply.error.message.isEmpty()
            ? QStringLiteral("Catalogue query failed")
            : update.reply.error.message;
        const QString code = update.reply.error.code;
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
                    const QJsonObject payload = catalogueResultToJson(update.route, update.serial, result);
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
                : makeError(update.reply.error.message.isEmpty() ? QStringLiteral("Catalogue query failed")
                                                                  : update.reply.error.message, update.reply.error.code));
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

QJsonObject RuntimeIpcV2::handleExtensionCatalogueOpen(const QJsonObject &args)
{
    constexpr qsizetype kMaxCatalogueRoutesPerClient = 64;
    constexpr qsizetype kMaxTotalCatalogueRoutes = 256;
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    const QString destination = args.value(QStringLiteral("destination")).toString().trimmed();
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
        const QString msg = (m_openingCatalogueError && !m_openingCatalogueError->message.isEmpty())
            ? m_openingCatalogueError->message
            : QStringLiteral("Catalogue route could not be opened");
        const QString code = (m_openingCatalogueError && !m_openingCatalogueError->code.isEmpty())
            ? m_openingCatalogueError->code
            : QStringLiteral("extension_unavailable");
        return makeError(msg, code);
    }
    QJsonObject opened{
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("serial"), 1},
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("destination"), destination},
    };
    const auto active = m_core.m_extensions->activeConnectionId(extensionId);
    if (!active.isEmpty()) {
        for (const auto &extension : m_core.m_extensions->extensions()) {
            if (extension.id != extensionId) continue;
            for (const auto &account : extension.connections) {
                if (account.retired || account.ref.id != active) continue;
                opened.insert(QStringLiteral("connection_id"), active);
                opened.insert(QStringLiteral("connection_generation"), account.ref.generation);
                break;
            }
        }
    }
    return opened;
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueBrowse(const QJsonObject &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Browse{
        args.value(QStringLiteral("destination")).toString().trimmed(), {}});
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueSearch(const QJsonObject &args)
{
    return requestCataloguePage(args, ExtensionCatalogue::Search{args.value(QStringLiteral("query")).toString(), {}});
}

QJsonObject RuntimeIpcV2::requestCataloguePage(const QJsonObject &args, ExtensionCatalogue::Query query)
{
    using namespace Qt::StringLiterals;
    using namespace ExtensionCatalogue;
    if (!m_core.m_extensions) return makeError(u"Extensions host is unavailable"_s);
    const auto routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(args.value("route_id"_L1).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isEmpty() || it == m_catalogueRoutes.end()) return closedCatalogueRouteError(routeId);
    auto &route = it.value();
    if (!m_core.m_ipc || route.clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(u"Unknown catalogue route"_s, u"not-found"_s);
    const auto supplied = args.value("cursor"_L1);
    const auto cursor = muzaiten::runtime_ipc_detail::parseCanonicalUuid(supplied.toString());
    const auto stale = [] { return makeError(u"Catalogue continuation is stale"_s, u"stale_cursor"_s); };
    if (!supplied.isUndefined() && !supplied.isNull()
        && (!supplied.isString() || (!supplied.toString().isEmpty() && cursor.isEmpty()))) return stale();
    auto *browse = std::get_if<Browse>(&query);
    auto *detail = std::get_if<Detail>(&query);
    if (browse && !args.contains("destination"_L1)) browse->destination = route.destination;
    const auto pin = args.value("account_pin"_L1).toString().trimmed();
    if (!pin.isEmpty()) {
        const auto connection = m_core.serviceRouting()->connectionForAccountPin(route.extensionId, pin);
        if (!connection || (route.lastSession && *connection != route.lastSession->connection.id))
            return makeError(u"Catalogue account is unavailable"_s, u"needs_sign_in"_s);
    }
    if (!cursor.isEmpty()) {
        if (detail) {
            if (!route.lastDetailResult || cursor != route.lastDetailResult->detailNext || detail->refresh)
                return stale();
            if (!args.contains("limit"_L1)) detail->limit = route.detailQuery.limit;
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
            : makeError(update->reply.error.message.isEmpty() ? u"Catalogue browse failed"_s : update->reply.error.message,
                        update->reply.error.code);
    }
    auto reply = m_core.m_ipc->deferReply();
    if (!reply) {
        if (m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(u"Deferred IPC reply is unavailable"_s);
    }
    if (initial) route.initialConsumed = true;
    for (auto &pending : route.pending) {
        if (pending.query == query && (initial || pending.accountPin == pin)) {
            if (initial) pending.accountPin = pin;
            pending.replies.push_back(std::move(reply));
            return {};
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
    return {};
}

const Track *RuntimeIpcV2::navigationTrack(const QJsonObject &args) const
{
    const QString occurrence = args.value(QStringLiteral("occurrence_id")).toString();
    if (!m_core.m_player || occurrence.isEmpty()) return nullptr;
    const int index = m_core.m_player->indexOfOccurrence(occurrence);
    if (index < 0) return nullptr;
    return &m_core.m_player->queue().at(index);
}

QJsonObject RuntimeIpcV2::handleTrackEntityDetail(const QJsonObject &args)
{
    const auto *track = navigationTrack(args);
    const QString field = args.value(QStringLiteral("field")).toString();
    const auto target = args.value(QStringLiteral("target")).toObject();
    if (!track || target.isEmpty() || (field != QLatin1String("artist") && field != QLatin1String("album")))
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));

    // The visible row's authorization must still match the exact occurrence and live session.
    QJsonObject navigation;
    addTrackNavigation(navigation, *track);
    const auto links = navigation.value(QStringLiteral("entity_links")).toObject();
    bool authorized = links.value(field).toObject() == target;
    if (!authorized && field == QLatin1String("artist")) {
        auto withoutName = [](QJsonObject obj) {
            obj.remove(QStringLiteral("name"));
            return obj;
        };
        const bool targetHasName = target.contains(QStringLiteral("name"));
        const QJsonObject targetBase = targetHasName ? QJsonObject{} : withoutName(target);
        const auto artists = links.value(QStringLiteral("artists")).toArray();
        for (const auto &entry : artists) {
            const QJsonObject candidate = entry.toObject();
            if (candidate == target || (!targetHasName && withoutName(candidate) == targetBase)) {
                authorized = true;
                break;
            }
        }
    }
    if (!authorized)
        return makeError(QStringLiteral("Track entity link is no longer available"), QStringLiteral("stale_navigation"));
    const auto session = m_core.m_extensions->readyTrackSession(*track, ExtensionCatalogue::capability);
    const auto kind = parseSubjectKind(target.value(QStringLiteral("kind")).toString());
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
    const QString destination = target.value(QStringLiteral("destination")).toString();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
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
        target.value(QStringLiteral("service")).toString(),
        target.value(QStringLiteral("item")).toString(),
        target.value(QStringLiteral("key")).toString()}, *kind};
    state.pending.push_back({1, query, {}, {[this, routeId, destination, extension = session->extension,
                                             reply = std::move(reply)](QJsonObject result) {
        if (result.contains(QStringLiteral("error"))) {
            m_catalogueRoutes.remove(routeId);
            m_core.m_extensions->closeCatalogueRoute(routeId);
        } else {
            result.insert(QStringLiteral("extension_id"), extension);
            result.insert(QStringLiteral("destination"), destination);
        }
        reply(std::move(result));
    }}});
    m_catalogueRoutes.insert(routeId, std::move(state));
    m_core.m_extensions->openCatalogueDetailRoute(routeId, 1, *session, destination, query);
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueDetail(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("target"))) return handleTrackEntityDetail(args);
    const QString service = args.value(QStringLiteral("service")).toString();
    const QString item = args.value(QStringLiteral("item")).toString();
    const QString key = args.value(QStringLiteral("key")).toString();
    const auto kind = parseSubjectKind(args.value(QStringLiteral("kind")).toString());
    if (key.isEmpty() || !kind) {
        return makeError(QStringLiteral("extension-catalogue-detail requires \"key\" and valid \"kind\""),
                         QStringLiteral("invalid-request"));
    }
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 50, 1, 200);
    return requestCataloguePage(args, ExtensionCatalogue::Detail{
        {service, item, key}, *kind, {}, limit, args.value(QStringLiteral("refresh")).toBool()});
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueClose(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
        args.value(QStringLiteral("route_id")).toString());
    if (routeId.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-close requires \"route_id\""), QStringLiteral("invalid-request"));
    }
    const bool detailOnly = args.value(QStringLiteral("detail_only")).toBool(false);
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
    return {
        {QStringLiteral("closed"), true},
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("detail_only"), detailOnly},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueAction(const QJsonObject &args)
{
    const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
        args.value(QStringLiteral("route_id")).toString());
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
    if (args.contains(QStringLiteral("placement"))) {
        if (!args.value(QStringLiteral("placement")).isString()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(args.value(QStringLiteral("placement")).toString());
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const bool detail = args.value(QStringLiteral("detail")).toBool(false);
    ExtensionCatalogue::ActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = args.contains(QStringLiteral("serial"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.index = args.value(QStringLiteral("index")).toInt(0);
    sel.subject = {
        args.value(QStringLiteral("service")).toString(),
        args.value(QStringLiteral("item")).toString(),
        args.value(QStringLiteral("key")).toString(),
    };
    sel.revision = args.contains(QStringLiteral("revision"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)))
        : m_core.m_player->queueRevision();
    const QJsonObject input = args.value(QStringLiteral("input")).toObject();

    m_core.submitCatalogueAction(std::move(sel), input, std::move(reply), playIntent);
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueDirectAction(const QJsonObject &args)
{
    const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
        args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isEmpty() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!m_core.m_ipc || it->clientId != m_core.m_ipc->currentIpcClientId())
        return makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    const QString action = args.value(QStringLiteral("action")).toString().trimmed();
    if (action.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-direct-action requires \"action\""),
                         QStringLiteral("invalid-request"));
    }
    AppCore::PlayIntent playIntent = AppCore::PlayIntent::Default;
    if (args.contains(QStringLiteral("placement"))) {
        if (!args.value(QStringLiteral("placement")).isString()) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        const auto parsed = AppCore::parsePlayIntent(args.value(QStringLiteral("placement")).toString());
        if (!parsed) {
            return makeError(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
        }
        playIntent = *parsed;
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool detail = args.value(QStringLiteral("detail")).toBool(false);
    ExtensionCatalogue::DirectActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = args.contains(QStringLiteral("serial"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.action = action;
    sel.startIndex = args.value(QStringLiteral("start_index")).toInt(0);
    sel.revision = args.contains(QStringLiteral("revision"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)))
        : m_core.m_player->queueRevision();

    const auto &cachedResult = detail ? it->lastDetailResult : it->lastPageResult;
    if (args.value(QStringLiteral("detail_root")).toBool(false) && detail && cachedResult) {
        if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&cachedResult->content)) {
            sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(*rootItem, std::nullopt));
        }
    } else if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray() && cachedResult) {
        const QVector<ExtensionCatalogue::Item> *sourceItems = nullptr;
        if (detail) {
            sourceItems = &cachedResult->detailItems;
        } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&cachedResult->content)) {
            sourceItems = &page->items;
        }
        if (sourceItems != nullptr) {
            for (const auto &v : args.value(QStringLiteral("rows")).toArray()) {
                const int row = v.toInt(-1);
                if (row < 0 || row >= sourceItems->size()) {
                    reply(makeError(QStringLiteral("Invalid catalogue row"), QStringLiteral("invalid-request")));
                    return {};
                }
                sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(sourceItems->at(row), row));
            }
        }
    } else if (args.contains(QStringLiteral("items")) && args.value(QStringLiteral("items")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("items")).toArray()) {
            const QJsonObject obj = v.toObject();
            ExtensionCatalogue::DirectActionItem item;
            item.subject = {
                obj.value(QStringLiteral("service")).toString(),
                obj.value(QStringLiteral("item")).toString(),
                obj.value(QStringLiteral("key")).toString(),
            };
            if (obj.contains(QStringLiteral("row"))) item.row = obj.value(QStringLiteral("row")).toInt(-1);
            sel.items.push_back(std::move(item));
        }
    }

    if (cachedResult) {
        sel.collectionKind = cachedResult->collectionKind;
        sel.ordering = cachedResult->ordering;
        sel.continuationDynamic = sel.collectionKind == QLatin1String("generated");
        const bool follow = sel.action == QLatin1String("play_now")
            && args.value(QStringLiteral("with_continuation")).toBool(true);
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
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionAccountsList(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    if (extensionId.isEmpty()) {
        return makeError(QStringLiteral("extension-accounts-list requires \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const QPointer<RuntimeIpcV2> guard(this);
    m_core.m_extensions->listAccounts(
        extensionId,
        [guard, extensionId, reply = std::move(reply)](Async::Result<QVector<ExtensionAccountEntry>> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Failed to list extension accounts")
                                                            : res.error.message,
                                res.error.code));
                return;
            }
            QJsonArray arr;
            for (const auto &acc : *res.value) {
                QJsonObject obj{
                    {QStringLiteral("id"), acc.id},
                    {QStringLiteral("label"), acc.label},
                    {QStringLiteral("handle"), acc.handle},
                    {QStringLiteral("active"), acc.active},
                    {QStringLiteral("is_brand"), acc.isBrand},
                };
                if (acc.avatar) {
                    obj.insert(QStringLiteral("avatar"), acc.avatar->toJson());
                }
                arr.append(std::move(obj));
            }
            QJsonObject payload{
                {QStringLiteral("extension_id"), extensionId},
                {QStringLiteral("accounts"), arr},
            };
            if (guard && guard->m_core.m_extensions != nullptr) {
                if (const auto activeAvatar = guard->m_core.m_extensions->activeAccountAvatar(extensionId)) {
                    payload.insert(QStringLiteral("active_avatar"), activeAvatar->toJson());
                }
            }
            reply(std::move(payload));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionAccountSwitch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    if (extensionId.isEmpty() || accountId.isEmpty()) {
        return makeError(QStringLiteral("extension-account-switch requires \"extension_id\" and \"account_id\""),
                         QStringLiteral("invalid-request"));
    }
    const QString label = args.value(QStringLiteral("label")).toString();
    const QString handle = args.value(QStringLiteral("handle")).toString();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const QPointer<RuntimeIpcV2> guard(this);
    m_core.m_extensions->switchAccount(
        extensionId, accountId, label, handle,
        [guard, extensionId, accountId, reply = std::move(reply)](Async::Result<QJsonObject> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Failed to switch extension account")
                                                            : res.error.message,
                                res.error.code));
                return;
            }
            QJsonObject payload{
                {QStringLiteral("extension_id"), extensionId},
                {QStringLiteral("account_id"), accountId},
                {QStringLiteral("result"), *res.value},
            };
            if (guard && guard->m_core.m_extensions != nullptr) {
                if (const auto activeAvatar = guard->m_core.m_extensions->activeAccountAvatar(extensionId)) {
                    payload.insert(QStringLiteral("account_avatar"), activeAvatar->toJson());
                }
            }
            reply(std::move(payload));
        });
    return {};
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

QJsonObject RuntimeIpcV2::handleExtensionManagementOptions(const QJsonObject &args)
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
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), found->name},
        {QStringLiteral("ungranted"), QJsonArray::fromStringList(optional)},
        {QStringLiteral("actions"), enabled ? status.value(QStringLiteral("actions")) : QJsonValue(QJsonArray{})},
        {QStringLiteral("connections"), status.value(QStringLiteral("connections"))},
        {QStringLiteral("backend"), vaultBackendRpcName(m_core.m_extensions->secretStatus().backend)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCapabilityGrant(const QJsonObject &args)
{
    const auto id = extensionIdFromArgs(args);
    const auto capability = args.value(QStringLiteral("capability")).toString();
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

QJsonObject RuntimeIpcV2::handleExtensionSettingsGet(const QJsonObject &args)
{
    auto *host = m_core.m_extensions;
    if (!host) {
        return makeError(QStringLiteral("Extensions are unavailable"), QStringLiteral("unavailable"));
    }
    const QJsonValue idVal = args.value(QStringLiteral("extension_id"));
    if (!idVal.isString() || !ExtensionSettings::isValidExtensionId(idVal.toString())) {
        return makeError(QStringLiteral("extension-settings-get requires a valid string \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    const auto res = host->extensionSettings(idVal.toString());
    if (!res.ok) {
        return makeError(res.errorMessage, res.errorCode);
    }
    return {
        {QStringLiteral("extension_id"), res.snapshot.extensionId},
        {QStringLiteral("settings"), ExtensionSettings::schemaToJson(res.snapshot.settings)},
        {QStringLiteral("values"), res.snapshot.values},
        {QStringLiteral("restart_required"), res.snapshot.restartRequired},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSettingsSet(const QJsonObject &args)
{
    auto *host = m_core.m_extensions;
    if (!host) {
        return makeError(QStringLiteral("Extensions are unavailable"), QStringLiteral("unavailable"));
    }
    const QJsonValue idVal = args.value(QStringLiteral("extension_id"));
    if (!idVal.isString() || !ExtensionSettings::isValidExtensionId(idVal.toString())) {
        return makeError(QStringLiteral("extension-settings-set requires a valid string \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    const QJsonValue resetVal = args.value(QStringLiteral("reset"));
    const QJsonValue valuesVal = args.value(QStringLiteral("values"));
    if (!resetVal.isUndefined() && !resetVal.isBool()) {
        return makeError(QStringLiteral("extension-settings-set \"reset\" must be a boolean"),
                         QStringLiteral("invalid-request"));
    }
    const bool reset = resetVal.toBool(false);
    ExtensionHost::ExtensionSettingsResult res;
    if (reset) {
        if (!valuesVal.isUndefined()) {
            return makeError(QStringLiteral("Specify either \"values\" or \"reset\": true, not both"),
                             QStringLiteral("invalid-request"));
        }
        res = host->resetExtensionSettings(idVal.toString());
    } else {
        if (!valuesVal.isObject()) {
            return makeError(QStringLiteral("extension-settings-set requires a \"values\" object or \"reset\": true"),
                             QStringLiteral("invalid-request"));
        }
        res = host->setExtensionSettings(idVal.toString(), valuesVal.toObject());
    }
    if (!res.ok) {
        return makeError(res.errorMessage, res.errorCode);
    }
    return {
        {QStringLiteral("extension_id"), res.snapshot.extensionId},
        {QStringLiteral("settings"), ExtensionSettings::schemaToJson(res.snapshot.settings)},
        {QStringLiteral("values"), res.snapshot.values},
        {QStringLiteral("restart_required"), res.snapshot.restartRequired},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCredentialsCopy(const QJsonObject &args)
{
    auto *host = m_core.m_extensions;
    if (!host) return makeError(QStringLiteral("Extensions are unavailable"));
    const auto id = extensionIdFromArgs(args);
    const auto connection = ExtensionConnectionRef::read(args);
    const auto source = parseVaultBackend(args.value(QStringLiteral("source")).toString());
    const auto destination = parseVaultBackend(args.value(QStringLiteral("destination")).toString());
    if (id.isEmpty() || !connection || !source || !destination || *source == *destination
        || *destination == ExtensionSecretBackend::SessionMemory
        || !args.value(QStringLiteral("confirmed")).toBool()) {
        return makeError(QStringLiteral("Confirm the connection and credential storage locations"), QStringLiteral("invalid-request"));
    }
    if ((*source == ExtensionSecretBackend::Passphrase || *destination == ExtensionSecretBackend::Passphrase)
        && !host->secretVaultState().unlocked) {
        return makeError(QStringLiteral("Unlock the passphrase vault before copying credentials"), QStringLiteral("vault-locked"));
    }
    auto permit = std::make_shared<std::atomic_bool>(true);
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([permit] { *permit = false; }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    host->transferSecrets(id, *connection, *source, *destination, false, permit,
        [send = std::make_shared<IpcServer::Reply>(std::move(reply))](ExtensionSecrets::TransferReport report) {
            if (!*send) return;
            if (report.result != ExtensionSecrets::Result::Ok) {
                return (*send)(makeError(QStringLiteral("Credential copy could not complete"), vaultResultName(report.result)));
            }
            QJsonArray copiedSlots;
            for (const auto &row : report.entries) {
                copiedSlots.append(QJsonObject{{QStringLiteral("slot"), row.slot},
                    {QStringLiteral("result"), vaultResultName(row.result)}});
            }
            (*send)({{QStringLiteral("slots"), copiedSlots}});
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInBegin(const QJsonObject &args)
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
            return {
                {QStringLiteral("started"), false},
                {QStringLiteral("view"), serializeSignInView(id, existingView, /*hasSession=*/true)},
            };
        }
    }

    QString requestedConnId = args.value(QStringLiteral("connection_id")).toString().trimmed();
    if (requestedConnId.isEmpty()) {
        requestedConnId = args.value(QStringLiteral("connection")).toString().trimmed();
    }
    qint64 requestedGen = args.value(QStringLiteral("generation")).toInteger(0);
    if (requestedGen <= 0) {
        requestedGen = args.value(QStringLiteral("connection_generation")).toInteger(0);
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
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("view"), serializeSignInView(id, unavailable, /*hasSession=*/true)},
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
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("view"), serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    m_clientSignInOwners.insert(key, owner);
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSignInView(const QJsonObject &args)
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
        return {{QStringLiteral("view"), serializeSignInView(id, {}, /*hasSession=*/false)}};
    }
    return {{QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInAnswer(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = args.value(QStringLiteral("ticket")).toString().trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-answer requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }

    QString value;
    const auto wipeValue = muzaiten::native::makeScopeGuard([&value] { wipeQString(value); });
    if (args.contains(QStringLiteral("value"))) {
        if (!args.value(QStringLiteral("value")).isString()) {
            return makeError(QStringLiteral("extension-signin-answer \"value\" must be a string"),
                             QStringLiteral("invalid-request"));
        }
        value = args.value(QStringLiteral("value")).toString();
    } else if (args.value(QStringLiteral("fields")).isObject()) {
        const QJsonObject fields = args.value(QStringLiteral("fields")).toObject();
        if (fields.contains(QStringLiteral("value"))) {
            value = fields.value(QStringLiteral("value")).toString();
        } else if (fields.size() == 1) {
            value = fields.constBegin().value().toString();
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
    return {{QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInLaunch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = args.value(QStringLiteral("ticket")).toString().trimmed();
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
    const bool opened = args.contains(QStringLiteral("opened"))
        ? args.value(QStringLiteral("opened")).toBool(true)
        : true;
    m_core.m_extensions->signInLaunched(id, owner, ticket, opened);
    return {
        {QStringLiteral("url"), url},
        {QStringLiteral("opened"), opened},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSignInCancel(const QJsonObject &args)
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
        return {
            {QStringLiteral("cancelled"), false},
            {QStringLiteral("view"), serializeSignInView(id, {}, /*hasSession=*/false)},
        };
    }
    m_core.m_extensions->cancelSignIn(id, owner);
    return {
        {QStringLiteral("cancelled"), true},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::extensionVaultStatusJson() const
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
    return {
        {QStringLiteral("backend"), vaultBackendRpcName(status.backend)},
        {QStringLiteral("backend_id"), extensionSecretBackendName(status.backend)},
        {QStringLiteral("secret_storage"), status.toJson()},
        {QStringLiteral("keyring_available"), keyringAvailable},
        {QStringLiteral("vault_exists"), vaultExists},
        {QStringLiteral("vault_unlocked"), vault.unlocked},
        {QStringLiteral("vault_opening"), vault.opening},
        {QStringLiteral("vault_result"), vaultResultName(vault.result)},
        {QStringLiteral("description"), description},
        {QStringLiteral("vault_description"), vaultDesc},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionVaultStatus()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultSelectBackend(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const auto backend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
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

QJsonObject RuntimeIpcV2::handleExtensionVaultOpen(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const bool create = args.value(QStringLiteral("create")).toBool(false);
    QString rawPassphrase = args.value(QStringLiteral("passphrase")).toString();
    const auto wipeRaw = muzaiten::native::makeScopeGuard([&rawPassphrase] { wipeQString(rawPassphrase); });
    auto pass = ExtensionSecrets::passphrase(std::move(rawPassphrase));
    wipeQString(rawPassphrase);
    if (!pass) {
        return makeError(QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text."),
                         QStringLiteral("invalid-passphrase"));
    }
    m_core.m_extensions->openSecretVault(create, std::move(pass));
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultLock()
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

