#include "RuntimeFixture.h"
#include "db/Database.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"

#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QImage>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <algorithm>
#include <array>
#include <sys/resource.h>

using namespace Qt::StringLiterals;
using namespace ExtensionCatalogue;

namespace {
const QString id = u"fixture.catalogue"_s;

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

struct Replies {
    QVector<Async::Result<Result>> values;
    Reply receive() { return [this](auto result) { values.append(std::move(result)); }; }
    [[nodiscard]] bool ready() { return QTest::qWaitFor([this] { return !values.isEmpty(); }); }
    const Page *page() const
    {
        return values.size() == 1 && values[0].ok() ? std::get_if<Page>(&values[0].value->content) : nullptr;
    }
    const Item *item() const
    {
        return values.size() == 1 && values[0].ok() ? std::get_if<Item>(&values[0].value->content) : nullptr;
    }
    QString error() const { return values.size() == 1 ? values[0].error.code : u"unexpected terminal count"_s; }
};

class Fixture {
public:
    QTemporaryDir root;
    RuntimeFixture runtime;

    bool start(bool artwork = false, bool second = false)
    {
        const QDir files(qEnvironmentVariable("MUZAITEN_CATALOGUE_FIXTURES"));
        const auto e0 = readFile(files.filePath(u"service_exchange.py"_s));
        const auto driver = readFile(files.filePath(u"extension_catalogue_fixture.py"_s));
        const auto manifests = root.filePath(u"data/extensions"_s);
        if (e0.isEmpty() || driver.isEmpty() || !QDir().mkpath(manifests)) return false;
        QFile executable(root.filePath(u"catalogue-fixture"_s));
        const auto script = "#!/usr/bin/python3\n" + e0 + "\n" + driver;
        if (!executable.open(QIODevice::WriteOnly) || executable.write(script) != script.size()
            || !executable.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        executable.close();
        auto extensions = QStringList{id};
        if (second) extensions.append(id + u".other"_s);
        for (const auto &extension : extensions) {
            auto optional = QJsonArray{capability};
            if (artwork) optional.append(ExtensionArtwork::capability);
            const QJsonObject manifest{
                {u"manifest_version"_s, 1}, {u"id"_s, extension}, {u"name"_s, u"Synthetic Catalogue"_s}, {u"version"_s, u"1"_s},
                {u"executable"_s, executable.fileName()}, {u"args"_s, QJsonArray{extension}}, {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s}}, {u"optional_capabilities"_s, optional},
            };
            const auto bytes = QJsonDocument(manifest).toJson();
            QFile file(QDir(manifests).filePath(extension + u".extension.json"_s));
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) return false;
            if (!artwork) continue;
            const auto path = root.filePath(u"state/extensions/"_s + extension);
            if (!QDir().mkpath(path)) return false;
            QImage cover(512, 512, QImage::Format_RGB32);
            cover.fill(QColor(214, 38, 63));
            for (int y = 16; y < cover.height(); ++y) {
                auto *row = reinterpret_cast<QRgb *>(cover.scanLine(y));
                for (int x = 0; x < cover.width(); ++x)
                    row[x] = qRgb((x * 7 + y * 23) % 256, (x * 31 + y * 3) % 256, (x * 5 + y * 29) % 256);
            }
            QImageWriter jpeg(QDir(path).filePath(u"cover.jpg"_s));
            jpeg.setQuality(90);
            if (!jpeg.write(cover)) return false;
            QImageWriter progressive(QDir(path).filePath(u"progressive.jpg"_s));
            progressive.setProgressiveScanWrite(true);
            if (!progressive.write(cover)) return false;
        }
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        return runtime.start() && QTest::qWaitFor([this] {
            return statusJson().value(u"storage_ready"_s).toBool();
        });
    }
    ExtensionHost &host() { return *runtime.core().extensionHost(); }
    ExtensionStatus status(const QString &extensionId = id)
    {
        for (const auto &extension : host().extensions())
            if (extension.id == extensionId) return extension;
        return {};
    }
    QJsonObject statusJson() { return host().handleIpc(u"extensions-status"_s, {}); }
    std::optional<ExtensionConnectionRef> connection(const QString &extension = id)
    {
        for (const auto &connection : status(extension).connections)
            if (connection.connected && !connection.retired) return connection.ref;
        return {};
    }
    bool ready(const QString &extension = id, const QString &service = capability)
    {
        const auto active = connection(extension);
        return active && std::ranges::any_of(status(extension).readiness, [&](const auto &ready) {
            return ready.capability == service && ready.connection == active
                && ready.state == ExtensionReadiness::State::Ready;
        });
    }
    bool connectHelper(bool grant = true, bool art = false, const QString &extension = id)
    {
        auto grants = grant ? QStringList{capability} : QStringList{};
        if (art) grants.append(ExtensionArtwork::capability);
        if (!host().setEnabled(extension, true, false, grants)) return false;
        return host().handleIpc(u"extensions-connect"_s, {{u"id"_s, extension}}).value(u"ok"_s).toBool()
            && QTest::qWaitFor([&] { return grant ? ready(extension) && (!art || ready(extension, ExtensionArtwork::capability))
                                                 : connection(extension).has_value(); });
    }
    Async::RequestId request(QObject &owner, Query query, Replies &done, const QString &extension = id)
    {
        return host().requestCatalogue(owner, extension, connection(extension).value_or(ExtensionConnectionRef{}),
                                       std::move(query), done.receive());
    }
    QStringList checks()
    {
        return QString::fromUtf8(readFile(state(u"checks"_s))).split(u'\n', Qt::SkipEmptyParts);
    }
    qsizetype sent()
    {
        return std::ranges::count_if(checks(), [](const auto &line) { return line.startsWith(u"request:"_s); });
    }
    QString state(const QString &file) const
    {
        return root.filePath(u"state/extensions/"_s + id + u"/"_s + file);
    }
    bool cleanDiagnostics()
    {
        const auto log = readFile(root.filePath(u"cache/extensions/"_s + id + u"/host.log"_s));
        const auto status = QJsonDocument(statusJson()).toJson();
        return !log.contains("sentinel") && !status.contains("sentinel")
            && !status.contains(root.filePath(u"cache/extensions"_s).toUtf8());
    }
    bool stagedArtworkAbsent(const QString &extension = id)
    {
        const QDir cache(root.filePath(u"cache/extensions/"_s + extension));
        const QStringList staging{u"private-*-sentinel*"_s};
        const auto kinds = QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot;
        return cache.entryList(staging, kinds).isEmpty()
            && QDir(cache.filePath(u"images"_s)).entryList(staging, kinds).isEmpty()
            && QDir(cache.filePath(u"../retired-art-root"_s)).entryList(staging, kinds).isEmpty();
    }
};

struct ArtworkReplies {
    QVector<Async::Result<ExtensionArtwork::Result>> values;
    ExtensionArtwork::Reply receive() { return [this](auto result) { values.append(std::move(result)); }; }
    bool ready(int timeout = 5000) { return QTest::qWaitFor([this] { return !values.isEmpty(); }, timeout); }
    const ExtensionArtwork::Result *result() const
    {
        return values.size() == 1 && values[0].ok() ? &*values[0].value : nullptr;
    }
    QString error() const { return values.size() == 1 ? values[0].error.code : u"unexpected terminal count"_s; }
};

std::optional<std::pair<Session, Artwork>> descriptor(Fixture &fixture, QObject &owner, const QString &ref,
                                                      const QString &extension = id)
{
    Replies page;
    fixture.request(owner, ExtensionCatalogue::Search{u"art-"_s + ref, {}}, page, extension);
    if (!page.ready() || !page.page() || page.page()->items.size() != 1 || !page.page()->items.first().artwork)
        return {};
    return std::pair{page.values.first().value->session, *page.page()->items.first().artwork};
}

bool colorNear(QByteArrayView rgba, QColor color, int tolerance)
{
    return rgba.size() >= 4 && std::abs(int(uchar(rgba[0])) - color.red()) <= tolerance
        && std::abs(int(uchar(rgba[1])) - color.green()) <= tolerance
        && std::abs(int(uchar(rgba[2])) - color.blue()) <= tolerance && uchar(rgba[3]) == 255;
}

Detail detail(QString item, QString key, SubjectKind kind)
{
    return {{u"example"_s, std::move(item), std::move(key)}, kind};
}
}

class ExtensionCatalogueTest final : public QObject {
    Q_OBJECT
    QByteArray savedRoot;

private slots:
    void init() { savedRoot = qgetenv("MUZAITEN_STATE_ROOT"); }
    void cleanup() { qputenv("MUZAITEN_STATE_ROOT", savedRoot); }

    void presentationBounds()
    {
        const auto row = QJsonObject{
            {u"ref"_s, QJsonObject{{u"service"_s, u"example"_s}, {u"item"_s, u"release"_s}, {u"key"_s, u"1"_s}}},
            {u"subject_kind"_s, u"release"_s}, {u"fields"_s, QJsonObject{{u"title"_s, u"Test release"_s}}}};
        const auto checked = [&](QJsonArray components) {
            return Wire::decode({{u"items"_s, QJsonArray{row}}, {u"next"_s, QJsonValue::Null},
                {u"presentation"_s, QJsonObject{{u"pm_version"_s, 1}, {u"components"_s, components}}}},
                Browse{u"library"_s, {}});
        };
        const auto grid = QJsonObject{{u"type"_s, u"grid"_s}, {u"rows"_s, QJsonArray{0}}};
        QJsonArray level{grid};
        for (int i = 0; i < 3; ++i) level = {QJsonObject{{u"type"_s, u"group"_s}, {u"components"_s, level}}};
        auto decoded = checked(level);
        QVERIFY(decoded);
        QCOMPARE(decoded->presentation.mode, Presentation::Mode::Layout);
        decoded = checked({QJsonObject{{u"type"_s, u"group"_s}, {u"components"_s, level}}});
        QVERIFY(decoded);
        QCOMPARE(decoded->presentation.mode, Presentation::Mode::Fallback);
        for (const QJsonArray &components : {
            QJsonArray{grid, grid},
            QJsonArray{QJsonObject{{u"type"_s, u"list"_s}, {u"rows"_s, QJsonArray{1}}}},
            QJsonArray{QJsonObject{{u"type"_s, u"text"_s}, {u"text"_s, QString(1025, u'x')}}},
        }) {
            decoded = checked(components);
            QVERIFY(decoded);
            QCOMPARE(decoded->presentation.mode, Presentation::Mode::Fallback);
            QCOMPARE(std::get<Page>(decoded->content).items.size(), 1);
        }
    }

    // A native caller at normal AppCore startup can follow both page and
    // query continuations. The returned observations keep exact subject and
    // credit identities and distinguish missing, null, withheld and zero.
    void typedPagesSearchAndDetail()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject browse, search, details;
        Replies first, second, search1, search2, track, album, unknown, empty;
        f.runtime.client().post([&](AppCore &core) {
            core.extensionHost()->requestCatalogue(browse, id, *f.connection(), Browse{u"library"_s, {}}, first.receive());
        });
        QVERIFY(first.ready());
        QVERIFY(first.page());
        QCOMPARE(first.page()->items.size(), 1);
        QVERIFY(!first.page()->next.isNull());
        const auto &item = first.page()->items.first();
        QCOMPARE(item.source.ref, (Reference{u"example"_s, u"track"_s, u"1"_s}));
        QCOMPARE(item.source.reportedScope, ReportedScope::Public);
        QCOMPARE(first.values.first().value->session.connection, *f.connection());
        QVERIFY(!first.values.first().value->session.fingerprint.isEmpty());
        QCOMPARE(item.kind, SubjectKind::Track);
        QCOMPARE(item.playable, Playability::Playable);
        QCOMPARE(std::get<QString>(item.fields.title), u"Track 1"_s);
        QCOMPARE(std::get<QString>(item.fields.released), u"2024-02-29"_s);
        QCOMPARE(std::get<ReplayGain>(item.fields.replayGain).gainDb, u"-7.10"_s);
        QVERIFY(std::holds_alternative<Null>(item.fields.version));
        QVERIFY(std::holds_alternative<Absent>(item.fields.originalReleased));
        QCOMPARE(std::get<PrivacyClass>(item.fields.copyright), PrivacyClass::Private);
        const auto *duration = std::get_if<quint64>(&item.fields.durationMs);
        QVERIFY(duration);
        QCOMPARE(*duration, 0U);
        QCOMPARE(std::get<bool>(item.fields.explicitContent), false);
        QCOMPARE(std::get<QVector<QString>>(item.fields.identifiers), (QVector<QString>{
            u"example/track:1"_s, u"isrc:GBABC2500001"_s, u"isrc:GBABC2500002"_s, u"isrc:ambiguous"_s}));
        const auto &credits = std::get<QVector<Credit>>(item.fields.credits);
        QCOMPARE(credits.size(), 2);
        QCOMPARE(credits[0].name, u"North"_s);
        QCOMPARE(credits[1].name, credits[0].name);
        QCOMPARE(credits[0].artist.ref, (Reference{u"example"_s, u"artist"_s, u"a"_s}));
        QCOMPARE(credits[1].artist.ref, (Reference{u"example"_s, u"performer"_s, u"b"_s}));
        QCOMPARE(credits[0].artist.reportedScope, ReportedScope::Public);
        QCOMPARE(credits[1].artist.reportedScope, ReportedScope::Account);
        QCOMPARE(credits[0].join, u" & "_s);
        QVERIFY(!credits[1].join);
        const auto &contributors = std::get<QVector<Contributor>>(item.fields.contributors);
        QCOMPARE(contributors.first().artist->ref, credits[1].artist.ref);
        QCOMPARE(contributors.first().roles[1].text, u"Programming"_s);
        QVERIFY(!contributors.first().roles[1].role);
        QCOMPARE(std::get<QString>(item.form), u"audio-track"_s);
        QCOMPARE(std::get<QVector<Rendition>>(item.quality).first().sampleRateHz, 48000U);
        QVERIFY(item.artwork);
        QCOMPARE(item.artwork->ref, u"cover"_s);
        QCOMPARE(item.artwork->sha256, QByteArray(32, '\xab'));
        QCOMPARE(item.artwork->width, 320);
        QCOMPARE(item.artwork->height, 200);

        f.request(browse, Browse{u"library"_s, first.page()->next}, second);
        f.request(search, ExtensionCatalogue::Search{u"paged-search"_s, {}}, search1);
        QVERIFY(second.ready());
        QVERIFY(search1.ready());
        QVERIFY(second.page() && search1.page());
        QVERIFY(second.page()->next.isNull());
        QVERIFY(!search1.page()->next.isNull());
        f.request(search, ExtensionCatalogue::Search{u"paged-search"_s, search1.page()->next}, search2);
        QVERIFY(search2.ready());
        QVERIFY(search2.page());
        QCOMPARE(search2.page()->items.first().source.ref.key, u"2"_s);
        QCOMPARE(second.page()->items.first().source.ref.key, u"2"_s);

        f.request(details, detail(u"track"_s, u"2"_s, SubjectKind::Track), track);
        QVERIFY(track.ready());
        QVERIFY(track.item());
        f.request(details, detail(u"album"_s, u"2"_s, SubjectKind::Release), album);
        QVERIFY(album.ready());
        QVERIFY(album.item());
        QCOMPARE(track.item()->source.ref.service, album.item()->source.ref.service);
        QCOMPARE(track.item()->source.ref.key, album.item()->source.ref.key);
        QVERIFY(track.item()->source.ref != album.item()->source.ref);
        const auto &secondTrack = second.page()->items.first();
        QCOMPARE(secondTrack.source.reportedScope, ReportedScope::Unspecified);
        QCOMPARE(track.item()->playable, Playability::Unplayable);
        QCOMPARE(album.item()->playable, Playability::Unknown);
        QCOMPARE(std::get<QVector<Credit>>(secondTrack.fields.credits).first().artist.ref, credits[1].artist.ref);
        QCOMPARE(std::get<QVector<Rendition>>(track.item()->quality).first().sampleRateHz, 96000U);
        QCOMPARE(std::get<QVector<Rendition>>(track.item()->quality).first().bitDepth, 24U);
        QCOMPARE(std::get<QVector<Rendition>>(album.item()->quality).first().bitDepth, 32U);
        QCOMPARE(std::get<QString>(album.item()->fields.title), u"Track 2 (Deluxe)"_s);
        QCOMPARE(std::get<QString>(album.item()->fields.version), u"Deluxe"_s);
        QVERIFY(std::get<QVector<QString>>(album.item()->fields.labels).isEmpty());
        QVERIFY(std::holds_alternative<Null>(album.item()->fields.originalReleased));

        f.request(details, detail(u"album"_s, u"missing"_s, SubjectKind::Release), unknown);
        f.request(browse, Browse{u"empty"_s, {}}, empty);
        QVERIFY(unknown.ready());
        QCOMPARE(unknown.error(), u"unknown_item"_s);
        QVERIFY(empty.ready());
        QVERIFY(empty.page() && empty.page()->items.isEmpty() && empty.page()->next.isNull());
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        QVERIFY(f.runtime.client().player()->queue().isEmpty());
    }

    // A continuation belongs to one live owner and route. Killing or editing
    // a navigation fences already sent and already read results.
    void navigationAndCancellation()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner, other;
        Replies first, foreign, route, method, staleToken, second;
        f.request(owner, Browse{u"library"_s, {}}, first);
        QVERIFY(first.ready());
        QVERIFY(first.page());
        const auto cursor = first.page()->next;
        const auto before = f.sent();
        f.request(other, Browse{u"library"_s, cursor}, foreign);
        f.request(owner, Browse{u"other-destination"_s, cursor}, route);
        f.request(owner, ExtensionCatalogue::Search{u"library"_s, cursor}, method);
        QVERIFY(foreign.ready() && route.ready() && method.ready());
        for (const auto *reply : {&foreign, &route, &method})
            QCOMPARE(reply->error(), u"stale_cursor"_s);
        QCOMPARE(f.sent(), before);
        f.request(owner, Browse{u"library"_s, cursor}, second);
        f.request(owner, Browse{u"library"_s, cursor}, staleToken);
        QVERIFY(second.ready() && staleToken.ready());
        QVERIFY(second.page());
        QCOMPARE(staleToken.error(), u"stale_cursor"_s);

        Replies oldSearch, newSearch;
        f.request(owner, ExtensionCatalogue::Search{u"hold-old-query"_s, {}}, oldSearch);
        QTRY_VERIFY(f.checks().contains(u"held:hold-old-query"_s));
        f.request(owner, ExtensionCatalogue::Search{u"new"_s, {}}, newSearch);
        QVERIFY(oldSearch.ready() && newSearch.ready());
        QCOMPARE(oldSearch.values.first().status, Async::Status::Superseded);
        QCOMPARE(oldSearch.error(), u"stale_navigation"_s);
        QVERIFY(newSearch.page());
        QCOMPARE(newSearch.page()->items.first().source.ref.key, u"2"_s);
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-old-query"_s));

        Replies canceled;
        const auto held = f.request(owner, ExtensionCatalogue::Search{u"hold-user-cancel"_s, {}}, canceled);
        QTRY_VERIFY(f.checks().contains(u"held:hold-user-cancel"_s));
        f.host().cancel(held);
        QVERIFY(canceled.ready());
        QCOMPARE(canceled.values.first().status, Async::Status::Canceled);
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-user-cancel"_s));

        Replies alreadyRead;
        Async::RequestId readRequest = 0;
        bool afterWire = false;
        QObject::connect(&f.host(), &ExtensionHost::extensionsChanged, &owner, [&] {
            for (const auto &status : f.status().readiness) {
                if (status.capability == capability && status.reason == u"storage_unavailable"_s) {
                    afterWire = true;
                    f.host().cancel(readRequest);
                }
            }
        });
        readRequest = f.request(owner, ExtensionCatalogue::Search{u"wire-delivered"_s, {}}, alreadyRead);
        QVERIFY(alreadyRead.ready());
        QVERIFY(afterWire);
        QCOMPARE(alreadyRead.values.first().status, Async::Status::Canceled);
        QVERIFY(!alreadyRead.values.first().value);

        Replies vanished;
        auto destroyed = std::make_unique<QObject>();
        f.request(*destroyed, ExtensionCatalogue::Search{u"hold-owner-destroyed"_s, {}}, vanished);
        QTRY_VERIFY(f.checks().contains(u"held:hold-owner-destroyed"_s));
        destroyed.reset();
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-owner-destroyed"_s));
        Replies final;
        f.request(other, ExtensionCatalogue::Search{u"empty"_s, {}}, final);
        QVERIFY(final.ready() && final.page());
        QVERIFY(vanished.values.isEmpty());
        QCOMPARE(oldSearch.values.size(), 1);
        QCOMPARE(canceled.values.size(), 1);
        QCOMPARE(alreadyRead.values.size(), 1);
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        QVERIFY(f.runtime.client().player()->queue().isEmpty());
        QVERIFY(f.cleanDiagnostics());
    }

    // Authorization and lifecycle changes remove pending work and cursors.
    // The same durable account can reopen with a different generation.
    void approvalAndAccountBinding()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper(false));
        QObject owner, change;
        Replies denied, first, held, reopen, wrongConnection, wrongCursor, replacement, revoked;
        f.request(owner, Browse{u"library"_s, {}}, denied);
        QVERIFY(denied.ready());
        QCOMPARE(denied.error(), u"capability_denied"_s);
        QCOMPARE(f.sent(), 0);
        QVERIFY(f.connectHelper());
        const auto initial = *f.connection();
        f.request(owner, Browse{u"library"_s, {}}, first);
        QVERIFY(first.ready() && first.page());
        const auto cursor = first.page()->next;
        f.request(change, ExtensionCatalogue::Search{u"reconnect"_s, {}}, reopen);
        QVERIFY(reopen.ready());
        QCOMPARE(reopen.error(), u"stale_connection"_s);
        QTRY_VERIFY(f.ready() && f.connection()->generation > initial.generation);
        const auto reopened = *f.connection();
        QCOMPARE(reopened.id, initial.id);
        QCOMPARE(reopened.generation, initial.generation + 1);
        f.host().requestCatalogue(owner, id, initial, Browse{u"library"_s, cursor}, wrongConnection.receive());
        f.request(owner, Browse{u"library"_s, cursor}, wrongCursor);
        QVERIFY(wrongConnection.ready() && wrongCursor.ready());
        QCOMPARE(wrongConnection.error(), u"stale_connection"_s);
        QCOMPARE(wrongCursor.error(), u"stale_cursor"_s);

        f.request(owner, ExtensionCatalogue::Search{u"hold-account-switch"_s, {}}, held);
        QTRY_VERIFY(f.checks().contains(u"held:hold-account-switch"_s));
        f.request(change, ExtensionCatalogue::Search{u"switch"_s, {}}, replacement);
        QVERIFY(held.ready() && replacement.ready());
        QCOMPARE(held.error(), u"stale_connection"_s);
        QCOMPARE(replacement.error(), u"stale_connection"_s);
        QTRY_VERIFY(f.ready() && f.connection()->id != reopened.id);
        QVERIFY(f.connection()->id != reopened.id);
        f.request(owner, ExtensionCatalogue::Search{u"hold-revoked"_s, {}}, revoked);
        QTRY_VERIFY(f.checks().contains(u"held:hold-revoked"_s));
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(revoked.ready());
        QCOMPARE(revoked.error(), u"capability_denied"_s);
        QVERIFY(!revoked.values.first().value);
        QVERIFY(f.cleanDiagnostics());
    }

    void readiness_data()
    {
        QTest::addColumn<QString>("query");
        QTest::addColumn<QString>("code");
        QTest::newRow("signed out") << u"signed-out"_s << u"needs_sign_in"_s;
        QTest::newRow("upstream outage") << u"outage"_s << u"upstream_unavailable"_s;
        QTest::newRow("unavailable") << u"unavailable"_s << u"unavailable"_s;
        QTest::newRow("helper death") << u"die"_s << u"extension_unavailable"_s;
        QTest::newRow("oversized wire line") << u"line-limit"_s << u"invalid_catalogue_reply"_s;
    }
    void readiness()
    {
        QFETCH(QString, query);
        QFETCH(QString, code);
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner, other;
        Replies bad, next;
        f.request(owner, ExtensionCatalogue::Search{query, {}}, bad);
        QVERIFY(bad.ready());
        QCOMPARE(bad.error(), code);
        QVERIFY(!bad.values.first().value);
        const auto sent = f.sent();
        f.request(other, Browse{u"empty"_s, {}}, next);
        QVERIFY(next.ready());
        QCOMPARE(next.error(), query == u"line-limit"_s ? u"extension_unavailable"_s : code);
        QCOMPARE(f.sent(), sent);
    }

    // Reject identity/type/quantity failures without delivering a partial item
    // or copying an arbitrary helper code into any native error or diagnostic.
    void invalidAndPrivateValues()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner;
        for (const auto &name : {u"wrong-subject"_s, u"portable-id"_s, u"wrong-type"_s, u"bad-date"_s,
                 u"album-credit"_s, u"bad-withheld"_s, u"bad-code-order"_s, u"bad-artwork"_s, u"bad-url"_s, u"bad-cursor"_s,
                 u"bad-text-size"_s, u"bad-rendition"_s, u"deep"_s, u"item-limit"_s, u"retained-limit"_s}) {
            Replies invalid;
            f.request(owner, ExtensionCatalogue::Search{name, {}}, invalid);
            QVERIFY2(invalid.ready(), qPrintable(name));
            QVERIFY2(invalid.error() == u"invalid_catalogue_reply"_s, qPrintable(name + u": "_s + invalid.error()));
            QVERIFY(!invalid.values.first().value);
        }
        Replies wrongItem;
        f.request(owner, detail(u"track"_s, u"wrong-item"_s, SubjectKind::Track), wrongItem);
        QVERIFY(wrongItem.ready());
        QCOMPARE(wrongItem.error(), u"invalid_catalogue_reply"_s);
        for (const auto &name : {u"wrong-echo"_s, u"wrong-generation"_s, u"wrong-error-scope"_s}) {
            Replies wrong;
            f.request(owner, ExtensionCatalogue::Search{name, {}}, wrong);
            QVERIFY(wrong.ready());
            QCOMPARE(wrong.error(), u"stale_connection"_s);
        }
        Replies stale, unknownError, protectedFields;
        f.request(owner, ExtensionCatalogue::Search{u"stale-wire-cursor"_s, {}}, stale);
        QVERIFY(stale.ready());
        QCOMPARE(stale.error(), u"stale_cursor"_s);
        f.request(owner, ExtensionCatalogue::Search{u"unknown-error"_s, {}}, unknownError);
        QVERIFY(unknownError.ready());
        QCOMPARE(unknownError.error(), u"extension_request_failed"_s);
        f.request(owner, ExtensionCatalogue::Search{u"raw-secrets"_s, {}}, protectedFields);
        QVERIFY(protectedFields.ready() && protectedFields.page());
        QCOMPARE(std::get<QString>(protectedFields.page()->items.first().fields.title), u"Track 1"_s);
        QVERIFY(f.cleanDiagnostics());
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
        QVERIFY(f.runtime.client().player()->queue().isEmpty());
    }

    // Measure the real pipe path and the checked projection separately, then
    // fill both host limits and make sure cancellation/close frees capacity.
    void boundsAndCleanup()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QObject owner;
        Replies nearLimit;
        QElapsedTimer timer;
        timer.start();
        f.request(owner, ExtensionCatalogue::Search{u"measure"_s, {}}, nearLimit);
        QVERIFY(nearLimit.ready() && nearLimit.page());
        const auto roundTrip = timer.nsecsElapsed();
        QCOMPARE(nearLimit.page()->items.size(), 200);
        const auto wire = readFile(f.state(u"measurement.json"_s));
        QVERIFY(wire.size() > 950000 && wire.size() < 1024 * 1024);
        const auto data = QJsonDocument::fromJson(wire).object();
        QVector<qint64> ns;
        for (int i = 0; i < 15; ++i) {
            timer.restart();
            const auto parsed = Wire::decode(data, ExtensionCatalogue::Search{u"measure"_s, {}});
            ns.append(timer.nsecsElapsed());
            QVERIFY(parsed && parsed->retainedBytes == nearLimit.values.first().value->retainedBytes);
        }
        std::ranges::sort(ns);
        qInfo() << "Catalogue 200-item result bytes (JSON payload / accounted retained):"
                << wire.size() << nearLimit.values.first().value->retainedBytes
                << "native round-trip ns:" << roundTrip
                << "typed projection ns (median / max):" << ns[7] << ns.last();

        std::array<QObject, Wire::maxNavigations + 1> owners;
        std::array<Replies, Wire::maxPending + 1> pending;
        std::array<Async::RequestId, Wire::maxPending> ids;
        for (qsizetype i = 0; i < Wire::maxPending; ++i)
            ids[i] = f.request(owners[i], ExtensionCatalogue::Search{u"hold-limit-%1"_s.arg(i), {}}, pending[i]);
        f.request(owners[Wire::maxPending], ExtensionCatalogue::Search{u"hold-overflow"_s, {}}, pending.back());
        QVERIFY(pending.back().ready());
        QCOMPARE(pending.back().error(), u"extension_busy"_s);
        QTRY_VERIFY(f.checks().contains(u"held:hold-limit-7"_s));
        timer.restart();
        for (auto request : ids) f.host().cancel(request);
        for (qsizetype i = 0; i < Wire::maxPending; ++i) {
            QVERIFY(pending[i].ready());
            QCOMPARE(pending[i].values.first().status, Async::Status::Canceled);
        }
        QTRY_VERIFY(f.checks().contains(u"cancel:hold-limit-7"_s));
        qInfo() << "Catalogue canceled requests / cleanup ns:" << Wire::maxPending << timer.nsecsElapsed();

        for (qsizetype i = 0; i < Wire::maxNavigations; ++i) {
            Replies result;
            f.request(owners[i], Browse{u"library"_s, {}}, result);
            QVERIFY(result.ready() && result.page());
        }
        Replies busy, recovered;
        f.request(owners.back(), Browse{u"library"_s, {}}, busy);
        QVERIFY(busy.ready());
        QCOMPARE(busy.error(), u"extension_busy"_s);
        f.host().closeCatalogue(owners[0]);
        f.request(owners.back(), Browse{u"library"_s, {}}, recovered);
        QVERIFY(recovered.ready() && recovered.page());
        QCOMPARE(f.status().outboxBacklog, 0);
    }

    // The runtime delivers verified pixels after the helper removes the staged file.
    // Identical refs for two helpers or accounts still have independent authority.
    void artworkSnapshotsAndScope()
    {
        Fixture f;
        QVERIFY(f.start(true, true));
        QVERIFY(f.connectHelper(true, true));
        const auto other = id + u".other"_s;
        QVERIFY(f.connectHelper(true, true, other));
        QObject owner, otherOwner, stranger;
        const auto png = descriptor(f, owner, u"cover"_s);
        const auto otherPng = descriptor(f, otherOwner, u"cover"_s, other);
        QVERIFY(png && otherPng);
        QCOMPARE(png->second.ref, otherPng->second.ref);
        const auto appCache = f.root.filePath(u"cache/artwork.sqlite"_s);
        QVERIFY(!QFileInfo::exists(appCache));
        QVERIFY(f.stagedArtworkAbsent() && f.stagedArtworkAbsent(other));
        ArtworkReplies wrongOwner, wrongHelper, fabricated;
        f.host().requestArtwork(stranger, png->first, png->second, wrongOwner.receive());
        f.host().requestArtwork(otherOwner, otherPng->first, png->second, wrongHelper.receive());
        auto changed = png->second;
        changed.width = 1;
        f.host().requestArtwork(owner, png->first, changed, fabricated.receive());
        for (auto *reply : {&wrongOwner, &wrongHelper, &fabricated}) {
            QVERIFY(reply->ready());
            QCOMPARE(reply->error(), u"stale_navigation"_s);
        }
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 0);
        ArtworkReplies a, b;
        QElapsedTimer wall;
        wall.start();
        f.runtime.client().post([&](AppCore &core) {
            core.extensionHost()->requestArtwork(owner, png->first, png->second, a.receive());
            core.extensionHost()->requestArtwork(otherOwner, otherPng->first, otherPng->second, b.receive());
        });
        QVERIFY2(a.ready() && a.result(), qPrintable(a.error()));
        auto pngNs = wall.nsecsElapsed();
        QVERIFY2(b.ready() && b.result(), qPrintable(b.error()));
        QVERIFY(f.stagedArtworkAbsent() && f.stagedArtworkAbsent(other));
        QCOMPARE(a.result()->session, png->first);
        QCOMPARE(a.result()->artwork, png->second.handle);
        const auto &image = a.result()->image;
        QCOMPARE(image.mime, u"image/png"_s);
        QCOMPARE(image.width, *png->second.width);
        QCOMPARE(image.height, *png->second.height);
        QVERIFY(image.sha256 == *png->second.sha256);
        QVERIFY(image.sha256 == QCryptographicHash::hash(image.encoded, QCryptographicHash::Sha256));
        QCOMPARE(image.rgba.size(), image.width * image.height * 4);
        QVERIFY(colorNear(image.rgba, QColor(18, 52, 86), 0));
        QVERIFY(colorNear(b.result()->image.rgba, QColor(228, 17, 42), 0));
        QCOMPARE(f.checks().count(u"consumed:cover"_s), 1);

        const auto helperCache = f.root.filePath(u"cache/extensions/"_s + id);
        QVERIFY(QDir().rename(helperCache, helperCache + u".offline"_s));
        ArtworkReplies noRoot;
        f.host().requestArtwork(owner, png->first, png->second, noRoot.receive());
        QVERIFY(noRoot.ready());
        QCOMPARE(noRoot.error(), u"resource_cache_unavailable"_s);
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 1);
        QVERIFY(QDir().rename(helperCache + u".offline"_s, helperCache));

        QVERIFY(QDir().mkdir(appCache));
        const auto jpeg = descriptor(f, owner, u"jpeg"_s);
        QVERIFY(jpeg);
        ArtworkReplies jpg, stale;
        f.host().requestArtwork(owner, png->first, png->second, stale.receive());
        QVERIFY(stale.ready());
        QCOMPARE(stale.error(), u"stale_navigation"_s);
        wall.restart();
        f.host().requestArtwork(owner, jpeg->first, jpeg->second, jpg.receive());
        QVERIFY2(jpg.ready() && jpg.result(), qPrintable(jpg.error()));
        const auto jpegNs = wall.nsecsElapsed();
        QVERIFY(f.stagedArtworkAbsent());
        QVERIFY(QFileInfo(appCache).isDir());
        QCOMPARE(f.checks().count(u"consumed:jpeg"_s), 1);
        const auto &jpegImage = jpg.result()->image;
        QCOMPARE(jpegImage.mime, u"image/jpeg"_s);
        QCOMPARE(jpegImage.width, 512);
        QCOMPARE(jpegImage.height, 512);
        QVERIFY(jpegImage.sha256 == *jpeg->second.sha256);
        QVERIFY(jpegImage.sha256 == QCryptographicHash::hash(jpegImage.encoded, QCryptographicHash::Sha256));
        QVERIFY(colorNear(jpegImage.rgba, QColor(214, 38, 63), 3));
        qInfo() << "PNG and JPEG encoded bytes / native round trip ns:"
                << image.encoded.size() << pngNs << jpegImage.encoded.size() << jpegNs;

        Replies switching;
        f.request(owner, ExtensionCatalogue::Search{u"switch"_s, {}}, switching);
        QVERIFY(switching.ready());
        QTRY_VERIFY(f.ready(id, ExtensionArtwork::capability) && f.connection() != png->first.connection);
        const auto newPng = descriptor(f, owner, u"cover"_s);
        QVERIFY(newPng);
        ArtworkReplies oldAccount, newAccount;
        f.host().requestArtwork(owner, png->first, png->second, oldAccount.receive());
        f.host().requestArtwork(owner, newPng->first, newPng->second, newAccount.receive());
        QVERIFY(oldAccount.ready());
        QCOMPARE(oldAccount.error(), u"stale_connection"_s);
        QVERIFY2(newAccount.ready() && newAccount.result(), qPrintable(newAccount.error()));
        QVERIFY(colorNear(newAccount.result()->image.rgba, QColor(228, 17, 42), 0));
        QCOMPARE(f.checks().count(u"consumed:cover"_s), 2);
        QVERIFY(!f.checks().contains(u"reused-ticket"_s));
        QVERIFY(!f.checks().contains(u"bad-consume"_s));
        QVERIFY(f.cleanDiagnostics());
        QCOMPARE(f.status().outboxBacklog, 0);
        QVERIFY(f.runtime.core().database()->allTracksForSearch().isEmpty());
    }

    // A malformed or inconsistent fetch never delivers a partial image or consumes a ticket.
    void artworkFailures()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper(true, true));
        QObject owner;
        const std::pair<QString, QString> cases[] = {
            {u"refused"_s, u"resource_unavailable"_s}, {u"wrong-scope"_s, u"stale_connection"_s},
            {u"ticket"_s, u"invalid_resource_reply"_s}, {u"uppercase"_s, u"invalid_resource_reply"_s},
            {u"parent"_s, u"invalid_resource_path"_s}, {u"absolute"_s, u"invalid_resource_path"_s},
            {u"symlink"_s, u"invalid_resource_source"_s}, {u"directory-link"_s, u"invalid_resource_source"_s},
            {u"hardlink"_s, u"invalid_resource_source"_s}, {u"fifo"_s, u"invalid_resource_source"_s},
            {u"missing"_s, u"invalid_resource_source"_s}, {u"size"_s, u"resource_size_mismatch"_s},
            {u"digest"_s, u"resource_digest_mismatch"_s}, {u"expected-digest"_s, u"descriptor_mismatch"_s},
            {u"expected-dimensions"_s, u"descriptor_mismatch"_s}, {u"mime"_s, u"resource_mime_mismatch"_s},
            {u"format"_s, u"unsupported_image"_s}, {u"truncated"_s, u"invalid_image"_s},
            {u"discontinuous"_s, u"invalid_image"_s},
            {u"truncated-jpeg"_s, u"invalid_image"_s}, {u"zero"_s, u"invalid_image"_s},
            {u"progressive"_s, u"unsupported_image"_s}, {u"animated"_s, u"unsupported_image"_s},
            {u"encoded-over"_s, u"encoded_limit"_s}, {u"actual-over"_s, u"encoded_limit"_s},
            {u"pixels-over"_s, u"image_limit"_s}, {u"dimension-over"_s, u"image_limit"_s},
            {u"replace-root"_s, u"invalid_resource_source"_s},
        };
        for (const auto &[ref, code] : cases) {
            if (ref == u"replace-root"_s) QTRY_VERIFY(f.stagedArtworkAbsent());
            const auto item = descriptor(f, owner, ref);
            QVERIFY2(item, qPrintable(ref));
            ArtworkReplies reply;
            f.host().requestArtwork(owner, item->first, item->second, reply.receive());
            QVERIFY2(reply.ready(), qPrintable(ref));
            const auto outcome = reply.result() ? u"delivered image"_s : reply.error();
            QVERIFY2(outcome == code, qPrintable(ref + u": "_s + outcome));
            QVERIFY(!reply.values.first().value.has_value());
        }
        QVERIFY(std::ranges::none_of(f.checks(), [](const auto &line) { return line.startsWith(u"consumed:"_s); }));
        QTRY_VERIFY(f.stagedArtworkAbsent());
        QVERIFY(f.cleanDiagnostics());
    }

    // Backpressure counts both wire and completed work awaiting consumption.
    // Cancel and navigation disposal retire late replies, with no second completion.
    void artworkCancellationAndCapacity()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper());
        auto owner = std::make_unique<QObject>();
        const auto unapproved = descriptor(f, *owner, u"cover"_s);
        QVERIFY(unapproved && unapproved->second.handle.isNull());
        ArtworkReplies denied;
        f.host().requestArtwork(*owner, unapproved->first, unapproved->second, denied.receive());
        QVERIFY(denied.ready());
        QCOMPARE(denied.error(), u"capability_denied"_s);
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 0);
        QVERIFY(f.connectHelper(true, true));
        const auto paused = descriptor(f, *owner, u"resource-signed-out"_s);
        QVERIFY(paused);
        ArtworkReplies signedOut;
        f.host().requestArtwork(*owner, paused->first, paused->second, signedOut.receive());
        QVERIFY(signedOut.ready());
        QCOMPARE(signedOut.error(), u"needs_sign_in"_s);
        QCOMPARE(f.checks().count(u"fetch:cover"_s), 0);
        QVERIFY(descriptor(f, *owner, u"resource-ready"_s));

        QObject two, three;
        const auto active = descriptor(f, two, u"hold-signout"_s);
        QVERIFY(active);
        ArtworkReplies signout;
        f.host().requestArtwork(two, active->first, active->second, signout.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-signout"_s));
        QVERIFY(descriptor(f, three, u"resource-signed-out"_s));
        QVERIFY(signout.ready());
        QCOMPARE(signout.error(), u"needs_sign_in"_s);
        QTRY_VERIFY(f.checks().contains(u"cancel-art:hold-signout"_s));
        QVERIFY(descriptor(f, three, u"resource-ready"_s));

        const auto delayed = descriptor(f, *owner, u"hold-fetch"_s);
        const auto retained = descriptor(f, two, u"hold-consume"_s);
        const auto good = descriptor(f, three, u"cover"_s);
        QVERIFY(delayed && retained && good);
        ArtworkReplies silentOwner, waiting, busy, recovered;
        f.host().requestArtwork(*owner, delayed->first, delayed->second, silentOwner.receive());
        const auto pending = f.host().requestArtwork(two, retained->first, retained->second, waiting.receive());
        QTRY_VERIFY(f.checks().contains(u"consumed:hold-consume"_s));
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-fetch"_s));
        f.host().requestArtwork(three, good->first, good->second, busy.receive());
        QVERIFY(busy.ready());
        QCOMPARE(busy.error(), u"resource_busy"_s);
        QElapsedTimer cancellation;
        cancellation.start();
        owner.reset();
        f.host().cancel(pending);
        QVERIFY(waiting.ready());
        QCOMPARE(waiting.values.first().status, Async::Status::Canceled);
        const auto cancelNs = cancellation.nsecsElapsed();
        QTRY_VERIFY(f.checks().contains(u"cancel-art:hold-fetch"_s) && f.checks().contains(u"cancel-art:hold-consume"_s));
        QCOMPARE(silentOwner.values.size(), 0);
        QVERIFY(f.stagedArtworkAbsent());
        f.host().requestArtwork(three, good->first, good->second, recovered.receive());
        QVERIFY2(recovered.ready() && recovered.result(), qPrintable(recovered.error()));
        QCOMPARE(waiting.values.size(), 1);
        QCOMPARE(f.checks().count(u"consumed:hold-consume"_s), 1);
        QCOMPARE(f.checks().count(u"consumed:hold-fetch"_s), 0);
        qInfo() << "Artwork retained slots / cancellation to native completion ns:"
                << ExtensionArtwork::maxPending << cancelNs;

        const auto badAck = descriptor(f, two, u"wrong-consume"_s);
        QVERIFY(badAck);
        ArtworkReplies badConsumption;
        f.host().requestArtwork(two, badAck->first, badAck->second, badConsumption.receive());
        QVERIFY(badConsumption.ready());
        QCOMPARE(badConsumption.error(), u"invalid_consumption_reply"_s);
        QCOMPARE(f.checks().count(u"consumed:wrong-consume"_s), 1);
        QVERIFY(f.stagedArtworkAbsent());

        const auto oldBinding = descriptor(f, two, u"hold-retire"_s);
        QVERIFY(oldBinding);
        ArtworkReplies retired;
        f.host().requestArtwork(two, oldBinding->first, oldBinding->second, retired.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-retire"_s));
        Replies switchAccount;
        f.request(three, ExtensionCatalogue::Search{u"switch"_s, {}}, switchAccount);
        QVERIFY(retired.ready());
        QCOMPARE(retired.error(), u"stale_connection"_s);
        QTRY_VERIFY(f.ready(id, ExtensionArtwork::capability) && f.connection() != oldBinding->first.connection);

        const auto expiring = descriptor(f, two, u"hold-expiry"_s);
        QVERIFY(expiring);
        ArtworkReplies expired;
        f.host().requestArtwork(two, expiring->first, expiring->second, expired.receive());
        QVERIFY(expired.ready(9500));
        QCOMPARE(expired.error(), u"timeout"_s);
        QTRY_VERIFY(f.checks().contains(u"cancel-art:hold-expiry"_s));

        const auto crashing = descriptor(f, two, u"hold-crash"_s);
        QVERIFY(crashing);
        ArtworkReplies lost;
        f.host().requestArtwork(two, crashing->first, crashing->second, lost.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-crash"_s));
        Replies crash;
        f.request(three, ExtensionCatalogue::Search{u"die"_s, {}}, crash);
        QVERIFY(lost.ready());
        QCOMPARE(lost.error(), u"extension_unavailable"_s);
        QVERIFY(crash.ready());
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(f.connectHelper(true, true));
        const auto afterRestart = descriptor(f, two, u"cover"_s);
        QVERIFY(afterRestart && afterRestart->first.processGeneration != crashing->first.processGeneration);
        QVERIFY(afterRestart->first.fingerprint == crashing->first.fingerprint);
        ArtworkReplies oldProcess;
        f.host().requestArtwork(two, crashing->first, crashing->second, oldProcess.receive());
        QVERIFY(oldProcess.ready());
        QVERIFY(oldProcess.error() == u"stale_connection"_s || oldProcess.error() == u"stale_navigation"_s);

        const auto toDisable = descriptor(f, two, u"hold-disable"_s);
        QVERIFY(toDisable);
        ArtworkReplies revoked;
        f.host().requestArtwork(two, toDisable->first, toDisable->second, revoked.receive());
        QTRY_VERIFY(f.checks().contains(u"fetch:hold-disable"_s));
        QVERIFY(f.host().setEnabled(id, false));
        QVERIFY(revoked.ready());
        QCOMPARE(revoked.error(), u"capability_denied"_s);
        QCOMPARE(retired.values.size(), 1);
        QCOMPARE(expired.values.size(), 1);
        QVERIFY(f.cleanDiagnostics());
    }

    // Exact encoded, decoded and dimension limits each accept their boundary.
    void artworkImageBoundaries()
    {
        Fixture f;
        QVERIFY(f.start(true));
        QVERIFY(f.connectHelper(true, true));
        QObject owner;
        const auto measure = [&](const QString &ref, qsizetype pixels, qsizetype encoded = 0) {
            const auto item = descriptor(f, owner, ref);
            QVERIFY(item);
            ArtworkReplies reply;
            QElapsedTimer wall;
            wall.start();
            f.host().requestArtwork(owner, item->first, item->second, reply.receive());
            QVERIFY2(reply.ready() && reply.result(), qPrintable(reply.error()));
            const auto nativeNs = wall.nsecsElapsed();
            QVERIFY(f.stagedArtworkAbsent());
            const auto &image = reply.result()->image;
            QCOMPARE(image.rgba.size(), pixels);
            if (encoded) QCOMPARE(image.encoded.size(), encoded);
            QVERIFY(colorNear(QByteArrayView(image.rgba).last(4), QColor(18, 52, 86), 0));
            QCOMPARE(f.checks().count(u"consumed:"_s + ref), 1);
            struct rusage usage{};
            QVERIFY(::getrusage(RUSAGE_SELF, &usage) == 0);
            const auto nativePeak = usage.ru_maxrss;
            // Measure the same checked projection independently of JSONL, helper work and dispatch.
            QFile specimen(f.root.filePath(u"specimen.png"_s));
            QVERIFY(specimen.open(QIODevice::WriteOnly));
            QCOMPARE(specimen.write(image.encoded), image.encoded.size());
            specimen.close();
            const ExtensionArtwork::Permit permit;
            const auto root = ExtensionArtwork::pinRoot(f.root.path(), permit);
            QVERIFY(root);
            wall.restart();
            const auto worker = ExtensionArtwork::verify(*root,
                {u"specimen.png"_s, image.mime, image.sha256, image.encoded.size()}, item->second, permit);
            const auto projectionNs = wall.nsecsElapsed();
            QVERIFY(worker.error.isEmpty());
            QVERIFY(worker.image.rgba == image.rgba);
            QVERIFY(::getrusage(RUSAGE_SELF, &usage) == 0);
            qInfo() << "Artwork boundary encoded / decoded bytes; native / checked projection ns:"
                    << image.encoded.size() << pixels << nativeNs << projectionNs
                    << "host peak KiB before / after second projection:" << nativePeak << usage.ru_maxrss;
        };
        measure(u"encoded-at"_s, 320 * 200 * 4, ExtensionArtwork::maxEncoded);
        measure(u"pixels-at"_s, ExtensionArtwork::maxPixelsBytes);
        measure(u"dimension-at"_s, ExtensionArtwork::maxDimension * 4);
        const auto bounded = descriptor(f, owner, u"ref-at"_s);
        QVERIFY(bounded && bounded->second.ref.toUtf8().size() == 512);
        ArtworkReplies exactRef;
        f.host().requestArtwork(owner, bounded->first, bounded->second, exactRef.receive());
        QVERIFY2(exactRef.ready() && exactRef.result(), qPrintable(exactRef.error()));
        Replies overRef;
        f.request(owner, ExtensionCatalogue::Search{u"art-ref-over"_s, {}}, overRef);
        QVERIFY(overRef.ready());
        QCOMPARE(overRef.error(), u"invalid_catalogue_reply"_s);
    }
};

QTEST_MAIN(ExtensionCatalogueTest)
#include "test_extension_catalogue.moc"
