#include "RuntimeFixture.h"
#include "db/Database.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <algorithm>
#include <array>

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

    bool start()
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
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Synthetic Catalogue"_s}, {u"version"_s, u"1"_s},
            {u"executable"_s, executable.fileName()}, {u"args"_s, QJsonArray{id}}, {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s}}, {u"optional_capabilities"_s, QJsonArray{capability}},
        };
        const auto bytes = QJsonDocument(manifest).toJson();
        QFile file(QDir(manifests).filePath(id + u".extension.json"_s));
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) return false;
        file.close();
        qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
        return runtime.start() && QTest::qWaitFor([this] {
            return statusJson().value(u"storage_ready"_s).toBool();
        });
    }
    ExtensionHost &host() { return *runtime.core().extensionHost(); }
    ExtensionStatus status()
    {
        for (const auto &extension : host().extensions())
            if (extension.id == id) return extension;
        return {};
    }
    QJsonObject statusJson() { return host().handleIpc(u"extensions-status"_s, {}); }
    std::optional<ExtensionConnectionRef> connection()
    {
        for (const auto &connection : status().connections)
            if (connection.connected && !connection.retired) return connection.ref;
        return {};
    }
    bool ready()
    {
        const auto active = connection();
        return active && std::ranges::any_of(status().readiness, [&](const auto &ready) {
            return ready.capability == capability && ready.connection == active
                && ready.state == ExtensionReadiness::State::Ready;
        });
    }
    bool connectHelper(bool grant = true)
    {
        if (!host().setEnabled(id, true, false, grant ? QStringList{capability} : QStringList{})) return false;
        return host().handleIpc(u"extensions-connect"_s, {{u"id"_s, id}}).value(u"ok"_s).toBool()
            && QTest::qWaitFor([&] { return grant ? ready() : connection().has_value(); });
    }
    Async::RequestId request(QObject &owner, Query query, Replies &done)
    {
        return host().requestCatalogue(owner, id, connection().value_or(ExtensionConnectionRef{}), std::move(query), done.receive());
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
        return !log.contains("sentinel") && !QJsonDocument(statusJson()).toJson().contains("sentinel");
    }
};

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
};

QTEST_MAIN(ExtensionCatalogueTest)
#include "test_extension_catalogue.moc"
