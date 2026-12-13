// VaultController: flere åpne databaser samtidig.
//
// Hoveddatabasen (nøkkel "main") låses opp med hovedpassordet. Tilleggsdatabaser står i
// hoveddatabasens innstillinger ("connections", med passord – kryptert sammen med resten) og
// åpnes automatisk når hoveddatabasen låses opp.
//
// Resten av kontrolleren ser én sammenslått VaultData (data()). Id-er fra hoveddatabasen er
// uendret; id-er fra tilleggsdatabaser får prefikset "<nøkkel>:", så like id-er i to databaser
// (f.eks. en kopi) ikke kolliderer. commit() oversetter tilbake og lagrer i riktig database.

#include "vaultcontroller.h"

#include "entryfiltermodel.h"
#include "entrymodel.h"
#include "crypto.h"
#include "sqlstore.h"
#include "storeopen.h"

#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QUuid>
#include <QtConcurrent>

using namespace hvelv;

namespace {

const QString ConnectionsKey = QStringLiteral("connections");

QString newUuid()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString localPath(const QUrl &url)
{
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

QString normalizedLocation(const QString &location)
{
    if (const auto loc = SqlLocation::parse(location))
        return loc->toString().toLower();
    return QDir::cleanPath(QFileInfo(location).absoluteFilePath()).toLower();
}

bool sameContact(const Contact &a, const Contact &b)
{
    if (!a.email.trimmed().isEmpty() || !b.email.trimmed().isEmpty())
        return a.email.trimmed().compare(b.email.trimmed(), Qt::CaseInsensitive) == 0;
    return a.name.trimmed().compare(b.name.trimmed(), Qt::CaseInsensitive) == 0;
}

} // namespace

const QString VaultController::MainKey = QStringLiteral("main");

// --- Id-er ---

QString VaultController::sourceKeyOf(const QString &id)
{
    const qsizetype colon = id.indexOf(QLatin1Char(':'));
    return colon > 0 ? id.left(colon) : MainKey;
}

QString VaultController::localIdOf(const QString &id)
{
    const qsizetype colon = id.indexOf(QLatin1Char(':'));
    return colon > 0 ? id.mid(colon + 1) : id;
}

QString VaultController::qualify(const QString &key, const QString &localId)
{
    return key == MainKey ? localId : key + QLatin1Char(':') + localId;
}

// --- Kilder ---

VaultController::Source *VaultController::source(const QString &key)
{
    for (auto &s : m_sources)
        if (s.key == key)
            return &s;
    return nullptr;
}

const VaultController::Source *VaultController::source(const QString &key) const
{
    for (const auto &s : m_sources)
        if (s.key == key)
            return &s;
    return nullptr;
}

QString VaultController::sourceName(const QString &key) const
{
    const Source *s = source(key);
    return s ? s->name : QString();
}

QVariantList VaultController::sources() const
{
    QVariantList out;
    for (const auto &s : m_sources) {
        out << QVariantMap{
            {QStringLiteral("key"), s.key},
            {QStringLiteral("name"), s.name},
            {QStringLiteral("location"), s.location},
            {QStringLiteral("displayLocation"), describeLocation(s.location)},
            {QStringLiteral("isMain"), s.key == MainKey},
            {QStringLiteral("isSql"), SqlLocation::isSqlLocation(s.location)},
            {QStringLiteral("open"), s.store != nullptr},
            {QStringLiteral("opening"), s.opening},
            {QStringLiteral("error"), s.error},
            {QStringLiteral("count"), s.store ? int(s.store->data().entries.size()) : 0},
            {QStringLiteral("shared"), s.shared},
            {QStringLiteral("pending"), s.pending},
            {QStringLiteral("fingerprint"), s.fingerprint},
            {QStringLiteral("syncError"), s.syncError},
            {QStringLiteral("lastSync"), s.lastSync},
        };
    }
    return out;
}

int VaultController::openSourceCount() const
{
    int n = 0;
    for (const auto &s : m_sources)
        if (s.store)
            ++n;
    return n;
}

const VaultData &VaultController::data() const
{
    return m_merged;
}

const VaultData *VaultController::localData(const QString &key) const
{
    const Source *s = source(key.isEmpty() ? MainKey : key);
    return s && s->store ? &s->store->data() : nullptr;
}

void VaultController::rebuildMerged()
{
    m_merged = {};
    for (const auto &s : std::as_const(m_sources)) {
        if (!s.store)
            continue;
        const VaultData &d = s.store->data();
        if (s.key == MainKey) {
            m_merged.entries += d.entries;
            m_merged.contacts += d.contacts;
            m_merged.settings = d.settings;
            continue;
        }
        for (Entry e : d.entries) {
            e.id = qualify(s.key, e.id);
            for (auto &cid : e.contactIds)
                cid = qualify(s.key, cid);
            m_merged.entries << e;
        }
        for (Contact c : d.contacts) {
            c.id = qualify(s.key, c.id);
            m_merged.contacts << c;
        }
    }
}

void VaultController::refreshModels()
{
    QHash<QString, QString> names;
    for (const auto &s : std::as_const(m_sources))
        names.insert(s.key, s.name);
    m_model->setSourceNames(names);
    m_model->setContacts(m_merged.contacts);
    m_model->setEntries(m_merged.entries);
    afterDataChange();
    emit sourcesChanged();
}

void VaultController::qualifyChanges(const QString &key, ChangeSet &changes)
{
    for (auto &e : changes.upsertEntries) {
        e.id = qualify(key, e.id);
        for (auto &cid : e.contactIds)
            cid = qualify(key, cid);
    }
    for (auto &id : changes.deleteEntryIds)
        id = qualify(key, id);
    for (auto &c : changes.upsertContacts)
        c.id = qualify(key, c.id);
    for (auto &id : changes.deleteContactIds)
        id = qualify(key, id);
}

bool VaultController::commit(const ChangeSet &changes)
{
    m_lastCommitError = VaultStore::Error::None;
    if (!isUnlocked())
        return false;
    if (m_busy) {
        setError(QStringLiteral("Vent til forrige operasjon er ferdig."));
        return false;
    }

    QSet<QString> keys;
    for (const auto &e : changes.upsertEntries)
        keys.insert(sourceKeyOf(e.id));
    for (const auto &id : changes.deleteEntryIds)
        keys.insert(sourceKeyOf(id));
    for (const auto &c : changes.upsertContacts)
        keys.insert(sourceKeyOf(c.id));
    for (const auto &id : changes.deleteContactIds)
        keys.insert(sourceKeyOf(id));
    if (changes.settings)
        keys.insert(MainKey);
    if (keys.isEmpty())
        return true;
    if (keys.size() > 1) {
        setError(QStringLiteral("Endringen gjelder flere databaser og kan ikke lagres samlet."));
        return false;
    }
    Source *src = source(*keys.cbegin());
    if (!src || !src->store) {
        setError(QStringLiteral("Databasen er ikke åpen."));
        return false;
    }

    // Tilbake til id-ene databasen selv bruker. Kontakter fra andre databaser kan ikke kobles.
    ChangeSet local;
    for (Entry e : changes.upsertEntries) {
        e.id = localIdOf(e.id);
        QStringList ids;
        for (const auto &cid : std::as_const(e.contactIds))
            if (sourceKeyOf(cid) == src->key)
                ids << localIdOf(cid);
        e.contactIds = ids;
        local.upsertEntries << e;
    }
    for (const auto &id : changes.deleteEntryIds)
        local.deleteEntryIds << localIdOf(id);
    for (Contact c : changes.upsertContacts) {
        c.id = localIdOf(c.id);
        local.upsertContacts << c;
    }
    for (const auto &id : changes.deleteContactIds)
        local.deleteContactIds << localIdOf(id);
    local.settings = changes.settings;

    const VaultStore::Result r = src->store->apply(local);
    if (!r.ok()) {
        m_lastCommitError = r.error;
        setError(src->key == MainKey ? QStringLiteral("Kunne ikke lagre hvelvet: %1").arg(r.message)
                                     : QStringLiteral("Kunne ikke lagre i «%1»: %2").arg(src->name, r.message));
        return false;
    }
    rebuildMerged();
    return true;
}

// --- Åpning ---

void VaultController::startMain(std::shared_ptr<VaultStore> store)
{
    ++m_generation;
    m_sources.clear();
    Source main;
    main.key = MainKey;
    main.name = QStringLiteral("Personlig");
    main.location = m_path;
    main.store = std::move(store);
    m_sources << main;
    rebuildMerged();
    refreshModels();

    // Tilleggsdatabaser fra innstillingene åpnes i bakgrunnen.
    for (const auto &v : m_merged.settings.value(ConnectionsKey).toArray()) {
        const QJsonObject c = v.toObject();
        Source s;
        s.key = c.value(QStringLiteral("id")).toString();
        s.name = c.value(QStringLiteral("name")).toString();
        s.location = c.value(QStringLiteral("location")).toString();
        if (s.key.isEmpty() || s.key.contains(QLatin1Char(':')) || source(s.key))
            continue;
        s.shared = c.value(QStringLiteral("kind")).toString() == QLatin1String("shared");
        m_sources << s;
        if (s.shared)
            openShared(s.key, identityOf(c), {});
        else
            openSource(s.key, c.value(QStringLiteral("password")).toString().toUtf8(), false, {});
    }
    emit sourcesChanged();
    m_syncTimer.start();
}

void VaultController::openSource(const QString &key, const QByteArray &password, bool create,
                                 const std::function<void(bool, const QString &)> &done)
{
    const Source *s = source(key);
    if (!s)
        return;
    const QString location = s->location;
    openSourceWith(key, [location, password, create] { return openStore(location, password, create); }, done);
}

void VaultController::openShared(const QString &key, const SharedIdentity &identity,
                                 const std::function<void(bool, const QString &)> &done)
{
    const Source *s = source(key);
    if (!s)
        return;
    const QString location = s->location;
    openSourceWith(key, [location, identity] { return openSharedStore(location, identity); }, done);
}

void VaultController::openSourceWith(const QString &key, std::function<OpenedStore()> opener,
                                     const std::function<void(bool, const QString &)> &done)
{
    Source *s = source(key);
    if (!s)
        return;
    s->opening = true;
    s->error.clear();
    const int generation = m_generation;

    auto *watcher = new QFutureWatcher<OpenedStore>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, key, generation, done] {
        OpenedStore r = watcher->result();
        watcher->deleteLater();
        Source *s = source(key);
        if (generation != m_generation || !s)
            return; // låst eller fjernet i mellomtiden
        s->opening = false;
        s->pending = r.result.error == VaultStore::Error::NotApproved;
        if (r.result.ok()) {
            s->store = std::move(r.store);
            s->error.clear();
            rebuildMerged();
            refreshModels();
            checkReminders();
            if (!r.rejected.isEmpty())
                emit toast(QStringLiteral("«%1»: %2 oppføring(er) ble ikke lastet fordi de er endret utenom Hvelv.")
                               .arg(s->name).arg(r.rejected.size()));
        } else {
            s->error = r.result.message;
            emit sourcesChanged();
        }
        if (done)
            done(r.result.ok(), r.result.message);
    });
    watcher->setFuture(QtConcurrent::run(std::move(opener)));
}

// Nøkkelparet til en felles database, slik det står i tilkoblingslisten.
SharedIdentity VaultController::identityOf(const QJsonObject &connection)
{
    SharedIdentity id;
    id.memberId = connection.value(QStringLiteral("memberId")).toString();
    id.secretKey = QByteArray::fromBase64(connection.value(QStringLiteral("secretKey")).toString().toLatin1());
    if (id.secretKey.size() == crypto::KeySize)
        id.publicKey = crypto::publicKeyOf(id.secretKey);
    return id;
}

// Lagrer tilkoblingslisten i hoveddatabasen. fn endrer listen.
bool VaultController::updateConnections(const std::function<void(QJsonArray &)> &fn)
{
    QJsonObject settings = m_merged.settings;
    QJsonArray list = settings.value(ConnectionsKey).toArray();
    fn(list);
    settings.insert(ConnectionsKey, list);
    ChangeSet changes;
    changes.settings = settings;
    return commit(changes);
}

void VaultController::addFileConnection(const QString &name, const QUrl &file, const QString &password, bool create)
{
    QString path = localPath(file);
    if (create && !path.endsWith(QLatin1String(".hvelv"), Qt::CaseInsensitive))
        path += QStringLiteral(".hvelv");
    addConnection(name, path, password, create);
}

void VaultController::addSqlConnection(const QString &name, const QString &server, const QString &database,
                                       const QString &password, bool create)
{
    const SqlLocation loc{server.trimmed(), database.trimmed()};
    if (loc.server.isEmpty() || !SqlLocation::isValidDatabaseName(loc.database)) {
        emit connectionFinished(false, QStringLiteral("Oppgi server og et gyldig databasenavn (bokstaver, tall, _ og -)."));
        return;
    }
    addConnection(name, loc.toString(), password, create);
}

void VaultController::addConnection(const QString &name, const QString &location, const QString &password, bool create)
{
    if (!isUnlocked())
        return;
    if (password.isEmpty()) {
        emit connectionFinished(false, QStringLiteral("Oppgi passordet til databasen."));
        return;
    }
    if (create && password.size() < 10) {
        emit connectionFinished(false, QStringLiteral("Passordet til en ny database må ha minst 10 tegn."));
        return;
    }
    const QString normalized = normalizedLocation(location);
    for (const auto &s : std::as_const(m_sources)) {
        if (normalizedLocation(s.location) == normalized) {
            emit connectionFinished(false, QStringLiteral("«%1» er allerede åpen.").arg(s.name));
            return;
        }
    }

    Source s;
    s.key = newUuid();
    s.name = name.trimmed();
    if (s.name.isEmpty()) {
        const auto sql = SqlLocation::parse(location);
        s.name = sql ? sql->database : QFileInfo(location).completeBaseName();
    }
    if (s.name.isEmpty())
        s.name = QStringLiteral("Database");
    s.location = location;
    m_sources << s;
    emit sourcesChanged();

    const QString key = s.key;
    openSource(key, password.toUtf8(), create, [this, key, password](bool ok, const QString &message) {
        Source *src = source(key);
        if (!src)
            return;
        if (ok) {
            const QString n = src->name;
            const QString loc = src->location;
            if (updateConnections([&](QJsonArray &list) {
                    list.append(QJsonObject{{"id", key}, {"name", n}, {"location", loc}, {"password", password}});
                })) {
                emit connectionFinished(true, QStringLiteral("«%1» er lagt til.").arg(n));
                return;
            }
        }
        const QString why = ok ? m_error : message;
        m_sources.removeIf([&](const Source &x) { return x.key == key; });
        rebuildMerged();
        refreshModels();
        emit connectionFinished(false, why);
    });
}

void VaultController::unlockConnection(const QString &key, const QString &password)
{
    Source *s = source(key);
    if (!s || key == MainKey || s->store || s->opening)
        return;
    if (s->shared) {
        retryConnection(key);
        return;
    }
    openSource(key, password.toUtf8(), false, [this, key, password](bool ok, const QString &message) {
        if (!ok) {
            emit connectionFinished(false, message);
            return;
        }
        // Passordet er byttet et annet sted: husk det nye.
        updateConnections([&](QJsonArray &list) {
            for (int i = 0; i < list.size(); ++i) {
                QJsonObject c = list.at(i).toObject();
                if (c.value(QStringLiteral("id")).toString() == key) {
                    c.insert(QStringLiteral("password"), password);
                    list.replace(i, c);
                }
            }
        });
        emit connectionFinished(true, QStringLiteral("«%1» er låst opp.").arg(sourceName(key)));
    });
}

void VaultController::addSharedConnection(const QString &name, const QString &server, const QString &database,
                                          const QString &displayName, bool create)
{
    if (!isUnlocked())
        return;
    const SqlLocation loc{server.trimmed(), database.trimmed()};
    if (loc.server.isEmpty() || !SqlLocation::isValidDatabaseName(loc.database)) {
        emit connectionFinished(false, QStringLiteral("Oppgi server og et gyldig databasenavn (bokstaver, tall, _ og -)."));
        return;
    }
    const QString location = loc.toString();
    const QString normalized = normalizedLocation(location);
    for (const auto &s : std::as_const(m_sources)) {
        if (normalizedLocation(s.location) == normalized) {
            emit connectionFinished(false, QStringLiteral("«%1» er allerede i listen.").arg(s.name));
            return;
        }
    }

    Source s;
    s.key = newUuid();
    s.name = name.trimmed().isEmpty() ? loc.database : name.trimmed();
    s.location = location;
    s.shared = true;
    s.opening = true;
    m_sources << s;
    emit sourcesChanged();

    // Opprett/registrer i en arbeidstråd; nøkkelparet kommer tilbake sammen med resultatet.
    struct Outcome
    {
        OpenedStore opened;
        SharedIdentity identity;
    };
    const QString key = s.key;
    const int generation = m_generation;
    auto *watcher = new QFutureWatcher<Outcome>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, key, generation, create] {
        Outcome o = watcher->result();
        watcher->deleteLater();
        Source *src = source(key);
        if (generation != m_generation || !src)
            return;
        src->opening = false;
        const bool registered = o.opened.result.ok() || o.opened.result.error == VaultStore::Error::NotApproved;
        if (registered) {
            const QString n = src->name;
            const QString loc = src->location;
            const QJsonObject entry{{"id", key},
                                    {"name", n},
                                    {"location", loc},
                                    {"kind", "shared"},
                                    {"memberId", o.identity.memberId},
                                    {"secretKey", QString::fromLatin1(o.identity.secretKey.toBase64())}};
            crypto::wipe(o.identity.secretKey);
            if (updateConnections([&](QJsonArray &list) { list.append(entry); })) {
                src = source(key);
                src->fingerprint = crypto::fingerprint(o.identity.publicKey);
                if (o.opened.result.ok()) {
                    src->store = std::move(o.opened.store);
                    rebuildMerged();
                    refreshModels();
                    emit connectionFinished(true, create ? QStringLiteral("Felles database «%1» er opprettet.").arg(n)
                                                         : QStringLiteral("«%1» er lagt til.").arg(n));
                } else {
                    src->pending = true;
                    src->error = o.opened.result.message;
                    emit sourcesChanged();
                    emit connectionFinished(true, QStringLiteral("Du er registrert i «%1». Be et medlem godkjenne deg "
                                                                 "og sammenlign fingeravtrykket %2.")
                                                      .arg(n, src->fingerprint));
                }
                return;
            }
        }
        const QString why = registered ? m_error : o.opened.result.message;
        m_sources.removeIf([&](const Source &x) { return x.key == key; });
        rebuildMerged();
        refreshModels();
        emit connectionFinished(false, why);
    });
    const QString who = displayName;
    watcher->setFuture(QtConcurrent::run([loc, who, create]() -> Outcome {
        Outcome o;
        if (create) {
            auto r = SqlStore::createShared(loc, who, o.identity);
            o.opened.result = r.result;
            o.opened.store = std::move(r.store);
            o.opened.rejected = r.rejected;
            return o;
        }
        o.opened.result = SqlStore::registerMember(loc, who, o.identity);
        if (o.opened.result.ok())
            o.opened = openSharedStore(loc.toString(), o.identity); // NotApproved forventet
        return o;
    }));
}

void VaultController::retryConnection(const QString &key)
{
    Source *s = source(key);
    if (!s || key == MainKey || s->store || s->opening)
        return;
    if (!s->shared) {
        emit sourcesChanged();
        return;
    }
    SharedIdentity identity;
    for (const auto &v : m_merged.settings.value(ConnectionsKey).toArray())
        if (v.toObject().value(QStringLiteral("id")).toString() == key)
            identity = identityOf(v.toObject());
    emit sourcesChanged();
    openShared(key, identity, [this, key](bool ok, const QString &message) {
        emit connectionFinished(ok, ok ? QStringLiteral("«%1» er åpnet.").arg(sourceName(key)) : message);
    });
}

QVariantList VaultController::members(const QString &key)
{
    QVariantList out;
    const Source *s = source(key);
    const auto *store = s ? dynamic_cast<SqlStore *>(s->store.get()) : nullptr;
    if (!store || !store->isShared())
        return out;
    for (const Member &m : store->members()) {
        out << QVariantMap{
            {QStringLiteral("active"), m.active},
            {QStringLiteral("id"), m.id},
            {QStringLiteral("displayName"), m.displayName},
            {QStringLiteral("login"), m.login},
            {QStringLiteral("fingerprint"), m.fingerprint()},
            {QStringLiteral("approved"), m.approved},
            {QStringLiteral("isMe"), m.id == store->memberId()},
            {QStringLiteral("registeredAt"), m.registeredAt.toLocalTime()},
            {QStringLiteral("approvedBy"), m.approvedBy},
        };
    }
    return out;
}

void VaultController::refreshMembers(const QString &key)
{
    Source *s = source(key);
    auto *store = s ? dynamic_cast<SqlStore *>(s->store.get()) : nullptr;
    if (!store || !store->isShared())
        return;
    if (const auto r = store->refreshMembers(); !r.ok())
        setError(QStringLiteral("Kunne ikke hente medlemmer: %1").arg(r.message));
    emit sourcesChanged();
}

bool VaultController::approveMember(const QString &key, const QString &memberId, const QString &fingerprint)
{
    Source *s = source(key);
    auto *store = s ? dynamic_cast<SqlStore *>(s->store.get()) : nullptr;
    if (!store || !store->isShared())
        return false;
    QByteArray publicKey;
    for (const Member &m : store->members())
        if (m.id == memberId)
            publicKey = m.publicKey;
    // Godkjenn bare nøkkelen brukeren faktisk har sett fingeravtrykket til.
    if (publicKey.isEmpty() || crypto::fingerprint(publicKey) != fingerprint) {
        setError(QStringLiteral("Fingeravtrykket stemmer ikke lenger. Oppdater listen og sammenlign på nytt."));
        return false;
    }
    const auto r = store->approveMember(memberId, publicKey);
    if (!r.ok()) {
        setError(QStringLiteral("Kunne ikke godkjenne: %1").arg(r.message));
        refreshMembers(key);
        return false;
    }
    emit sourcesChanged();
    emit toast(QStringLiteral("Medlemmet er godkjent."));
    return true;
}

bool VaultController::removeConnection(const QString &key)
{
    if (key == MainKey || !source(key))
        return false;
    const QString name = sourceName(key);
    if (!updateConnections([&](QJsonArray &list) {
            for (int i = int(list.size()) - 1; i >= 0; --i)
                if (list.at(i).toObject().value(QStringLiteral("id")).toString() == key)
                    list.removeAt(i);
        }))
        return false;
    m_sources.removeIf([&](const Source &s) { return s.key == key; });
    if (m_filter->sourceFilter() == key)
        m_filter->setSourceFilter({});
    rebuildMerged();
    refreshModels();
    emit toast(QStringLiteral("«%1» er fjernet fra listen. Selve databasen er ikke slettet.").arg(name));
    return true;
}

QString VaultController::displayPath(const QUrl &file) const
{
    return QDir::toNativeSeparators(localPath(file));
}

// --- Synk ---
//
// Hvert 20. sekund (og på «Synkroniser nå») spør hver SQL-database om noe er endret
// (hv.ChangeToken). I så fall hentes innholdet på nytt i en arbeidstråd og byttes inn her.
// Lagring bruker radversjoner, så en endring basert på gammel versjon gir konflikt i stedet for
// å overskrive. Konflikten vises med entryConflict, og brukeren velger.

void VaultController::syncAll(bool manual)
{
    if (!isUnlocked())
        return;
    int count = 0;
    for (const auto &s : std::as_const(m_sources))
        if (std::dynamic_pointer_cast<SqlStore>(s.store)) {
            syncSource(s.key, manual);
            ++count;
        }
    if (manual && count == 0)
        emit toast(QStringLiteral("Ingen SQL-databaser å synkronisere."));
}

void VaultController::syncSource(const QString &key, bool manual)
{
    Source *s = source(key);
    const auto store = s ? std::dynamic_pointer_cast<SqlStore>(s->store) : nullptr;
    if (!store || s->syncing || s->opening)
        return;
    s->syncing = true;
    const QByteArray token = store->changeToken();
    const quint64 basedOn = store->applyCount();
    const int generation = m_generation;

    auto *watcher = new QFutureWatcher<SqlStore::Snapshot>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, key, generation, store, basedOn, manual] {
        SqlStore::Snapshot snap = watcher->result();
        watcher->deleteLater();
        Source *s = source(key);
        if (generation != m_generation || !s || s->store != store)
            return;
        s->syncing = false;
        if (!snap.result.ok()) {
            const bool changed = s->syncError != snap.result.message;
            s->syncError = snap.result.message;
            if (changed)
                emit sourcesChanged();
            if (manual)
                emit toast(QStringLiteral("Kunne ikke synkronisere «%1»: %2").arg(s->name, snap.result.message));
            emit synced(key, false);
            return;
        }
        const bool hadError = !s->syncError.isEmpty();
        s->syncError.clear();
        s->lastSync = QDateTime::currentDateTime();
        const auto adopted = store->adopt(std::move(snap), basedOn);
        afterSync(key, adopted.data, adopted.members || hadError);
        if (manual)
            emit toast(adopted.data ? QStringLiteral("«%1»: nye endringer er hentet.").arg(sourceName(key))
                                    : QStringLiteral("«%1» er oppdatert.").arg(sourceName(key)));
        emit synced(key, adopted.data);
    });
    watcher->setFuture(QtConcurrent::run([store, token] { return store->fetchChanges(token); }));
}

bool VaultController::syncSourceNow(const QString &key)
{
    Source *s = source(key);
    const auto store = s ? std::dynamic_pointer_cast<SqlStore>(s->store) : nullptr;
    if (!store)
        return false;
    SqlStore::Snapshot snap = store->fetchChanges(store->changeToken());
    if (!snap.result.ok())
        return false;
    const auto adopted = store->adopt(std::move(snap), store->applyCount());
    afterSync(key, adopted.data, adopted.members);
    return true;
}

void VaultController::afterSync(const QString &key, bool dataChanged, bool membersChanged)
{
    Q_UNUSED(key)
    if (dataChanged) {
        m_failedSecrets.clear(); // endret innhold: prøv å hente på nytt
        rebuildMerged();
        refreshModels(); // sender også sourcesChanged
        checkReminders();
    } else if (membersChanged) {
        emit sourcesChanged();
    }
}

namespace {

QString fieldLabel(const QString &key)
{
    static const QHash<QString, QString> labels{
        {"title", "Navn"}, {"type", "Type"}, {"url", "URL"}, {"customer", "Kunde"}, {"system", "System"},
        {"environment", "Miljø"}, {"tags", "Tagger"}, {"username", "Brukernavn"}, {"password", "Passord"},
        {"fields", "Typefelt"}, {"customFields", "Egne felt"}, {"twoFactorPlatform", "2FA-plattform"},
        {"totpSecret", "TOTP"}, {"contactIds", "Kontakter"}, {"owner", "Ansvarlig"}, {"expiresAt", "Utløper"},
        {"reminderDays", "Påminnelse"}, {"reminderChannel", "Varslingskanal"},
        {"renewalProcedure", "Fornyelse"}, {"notes", "Notater"}};
    return labels.value(key, key);
}

} // namespace

void VaultController::reportConflict(const QVariantMap &mine, const QString &id)
{
    // Deres versjon må hentes (felles database) for å kunne sammenlignes og lagres over.
    if (needsSecrets(id))
        useSecrets(id, QStringLiteral("konflikt"));
    const Entry *theirs = data().entry(id);
    QVariantMap info{{"id", id},
                     {"title", mine.value(QStringLiteral("title")).toString()},
                     {"mine", mine},
                     {"theirs", theirs ? entry(id) : QVariantMap{}},
                     {"deleted", theirs == nullptr}};
    QString who;
    const Source *s = source(sourceKeyOf(id));
    if (const auto store = s ? std::dynamic_pointer_cast<SqlStore>(s->store) : nullptr) {
        const auto change = store->entryChange(localIdOf(id));
        if (change.found) {
            who = change.updatedBy;
            info.insert(QStringLiteral("updatedBy"), change.updatedBy);
            info.insert(QStringLiteral("updatedAt"), change.updatedAt.toLocalTime());
            if (change.deleted)
                info.insert(QStringLiteral("deleted"), true);
        }
    }

    // Felt som er forskjellige i din og deres versjon (verdiene vises ikke – de kan være hemmelige).
    QStringList fields;
    if (theirs) {
        QVariantMap clean = mine;
        for (const char *k : {"daysLeft", "expiryStatus", "contacts", "typeLabel", "source", "sourceName", "stored",
                              "shared", "secretsLoaded"})
            clean.remove(QString::fromLatin1(k));
        const QJsonObject a = Entry::fromJson(QJsonObject::fromVariantMap(clean)).toJson(false);
        const QJsonObject b = theirs->toJson(false);
        static const QSet<QString> ignored{"id", "createdAt", "updatedAt", "passwordChangedAt", "passwordHistory",
                                           "attachments"};
        QSet<QString> keys;
        for (const auto &k : a.keys())
            keys.insert(k);
        for (const auto &k : b.keys())
            keys.insert(k);
        for (const auto &k : std::as_const(keys))
            if (!ignored.contains(k) && a.value(k) != b.value(k))
                fields << fieldLabel(k);
        fields.sort(Qt::CaseInsensitive);
    }
    info.insert(QStringLiteral("fields"), fields);

    const bool deleted = info.value(QStringLiteral("deleted")).toBool();
    const QString by = who.isEmpty() ? QStringLiteral("noen andre") : who;
    setError(deleted ? QStringLiteral("«%1» er slettet av %2 mens du redigerte.").arg(info.value("title").toString(), by)
                     : QStringLiteral("«%1» er endret av %2 mens du redigerte.").arg(info.value("title").toString(), by));
    emit entryConflict(info);
}

QString VaultController::resolveConflict(const QVariantMap &mine, bool keepMine)
{
    clearError();
    const QString id = mine.value(QStringLiteral("id")).toString();
    if (!keepMine)
        return data().entry(id) ? id : QString();
    QVariantMap m = mine;
    if (const Entry *theirs = data().entry(id)) {
        // Lagre over deres versjon: din versjon bygger nå på den.
        m.insert(QStringLiteral("updatedAt"), theirs->toJson(false).value(QStringLiteral("updatedAt")).toString());
        m.insert(QStringLiteral("stored"), true);
    } else {
        // Slettet: lagres som ny oppføring (en slettet id kan ikke gjenbrukes i SQL).
        m.insert(QStringLiteral("id"), newUuid());
        m.insert(QStringLiteral("source"), sourceKeyOf(id));
        m.remove(QStringLiteral("stored"));
    }
    return saveEntry(m);
}

// --- Flytt og kopier mellom databaser ---

QString VaultController::copyEntryTo(const QString &id, const QString &targetKey, bool move)
{
    const Source *target = source(targetKey);
    const QString fromKey = sourceKeyOf(id);
    if (!data().entry(id) || !target || !target->store || fromKey == targetKey)
        return {};
    // Fra en felles database: hemmelighetene hentes (og logges) før de kopieres ut.
    if (!useSecrets(id, move ? QStringLiteral("flyttet ut") : QStringLiteral("kopiert ut"), target->name))
        return {};
    const Entry *found = data().entry(id);
    const Entry original = *found;

    Entry copy = original;
    const QString wanted = qualify(targetKey, localIdOf(id));
    copy.id = data().entry(wanted) ? qualify(targetKey, newUuid()) : wanted;
    copy.updatedAt = QDateTime::currentDateTimeUtc();

    // Kontaktene: bruk en tilsvarende kontakt i måldatabasen, ellers kopier den.
    ChangeSet changes;
    QStringList contactIds;
    for (const auto &cid : original.contactIds) {
        const Contact *c = data().contact(cid);
        if (!c)
            continue;
        QString match;
        for (const auto &t : data().contacts)
            if (sourceKeyOf(t.id) == targetKey && sameContact(t, *c))
                match = t.id;
        for (const auto &t : std::as_const(changes.upsertContacts))
            if (match.isEmpty() && sameContact(t, *c))
                match = t.id;
        if (match.isEmpty()) {
            Contact nc = *c;
            nc.id = qualify(targetKey, newUuid());
            changes.upsertContacts << nc;
            match = nc.id;
        }
        contactIds << match;
    }
    copy.contactIds = contactIds;
    changes.upsertEntries << copy;
    if (!commit(changes))
        return {};

    const QString targetName = target->name;
    if (move) {
        ChangeSet removal;
        removal.deleteEntryIds << id;
        if (!commit(removal)) {
            refreshModels();
            setError(QStringLiteral("Oppføringen er kopiert til «%1», men kunne ikke fjernes fra «%2»: %3")
                         .arg(targetName, sourceName(fromKey), m_error));
            return copy.id;
        }
    }
    clearError();
    refreshModels();
    emit toast(move ? QStringLiteral("Flyttet til «%1».").arg(targetName)
                    : QStringLiteral("Kopiert til «%1».").arg(targetName));
    return copy.id;
}
