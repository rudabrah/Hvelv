// VaultController: hemmeligheter ved behov og revisjonslogg (felles database, fase 2d-3).
//
// I en felles database har listen bare metadata (inkl. URL, brukernavn og tagger). Passord, TOTP,
// notater, egne felt, historikk og vedlegg hentes når oppføringen åpnes, og hentingen logges av
// databasen. I tillegg melder appen fra når en hemmelighet vises, kopieres eller brukes i
// Auto-Type. Personlige databaser har alt lastet og logger ingenting.

#include "vaultcontroller.h"

#include "entrymodel.h"
#include "sqlstore.h"

#include <QFutureWatcher>
#include <QtConcurrent>

using namespace hvelv;

std::shared_ptr<SqlStore> VaultController::sharedStore(const QString &key) const
{
    const Source *s = source(key);
    auto store = s ? std::dynamic_pointer_cast<SqlStore>(s->store) : nullptr;
    return store && store->isShared() ? store : nullptr;
}

bool VaultController::needsSecrets(const QString &id) const
{
    const Source *s = source(sourceKeyOf(id));
    return s && s->store && data().entry(id) && !s->store->hasSecrets(localIdOf(id));
}

bool VaultController::isSharedEntry(const QString &id) const
{
    return sharedStore(sourceKeyOf(id)) != nullptr;
}

// Etter at hemmeligheter er tatt i bruk: oppdater den sammenslåtte visningen og radene.
void VaultController::afterSecrets(const QString &key, const QStringList &localIds, bool many)
{
    rebuildMerged();
    if (many) {
        refreshModels();
        return;
    }
    for (const auto &local : localIds)
        if (const Entry *e = data().entry(qualify(key, local)))
            m_model->upsert(*e);
    emit healthChanged();
}

void VaultController::requestSecrets(const QString &id)
{
    const QString key = sourceKeyOf(id);
    const QString local = localIdOf(id);
    const auto store = sharedStore(key);
    if (!store || store->hasSecrets(local)) {
        emit secretsReady(id, true, {});
        return;
    }
    if (m_pendingSecrets.contains(id))
        return;
    m_pendingSecrets.insert(id);
    const int generation = m_generation;

    auto *watcher = new QFutureWatcher<SqlStore::SecretFetch>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, id, key, local, store, generation] {
        SqlStore::SecretFetch fetched = watcher->result();
        watcher->deleteLater();
        if (generation != m_generation)
            return; // låst i mellomtiden
        m_pendingSecrets.remove(id);
        const Source *s = source(key);
        if (!s || s->store != store)
            return;
        if (!fetched.result.ok()) {
            m_failedSecrets.insert(id);
            emit secretsReady(id, false, fetched.result.message);
            return;
        }
        const QStringList rejected = fetched.rejected;
        const QStringList ids = store->adoptSecrets(std::move(fetched));
        afterSecrets(key, ids, false);
        if (!ids.contains(local)) {
            m_failedSecrets.insert(id);
            const QString why = rejected.isEmpty()
                ? QStringLiteral("Oppføringen finnes ikke lenger. Synkroniser og prøv igjen.")
                : QStringLiteral("Oppføringen er endret utenom Hvelv og kan ikke vises.");
            emit secretsReady(id, false, why);
            return;
        }
        m_failedSecrets.remove(id);
        emit secretsReady(id, true, {});
        emit entryChanged(id);
    });
    watcher->setFuture(QtConcurrent::run([store, local] { return store->fetchSecrets(local, QStringLiteral("åpnet")); }));
}

bool VaultController::secretsFailed(const QString &id) const
{
    return m_failedSecrets.contains(id);
}

// Hemmelighetene til én oppføring skal brukes (Auto-Type, kopi til annen database, konflikt …).
// Er de ikke hentet, hentes de nå med action i loggen; ellers logges action som en hendelse.
bool VaultController::useSecrets(const QString &id, const QString &action, const QString &detail)
{
    const QString key = sourceKeyOf(id);
    const QString local = localIdOf(id);
    const auto store = sharedStore(key);
    if (!store)
        return true;
    if (store->hasSecrets(local)) {
        store->logEvent(action, local, detail); // beste forsøk: selve hentingen er allerede logget
        return true;
    }
    auto fetched = store->fetchSecrets(local, action, detail);
    if (!fetched.result.ok()) {
        setError(QStringLiteral("Kunne ikke hente oppføringen fra «%1»: %2").arg(sourceName(key), fetched.result.message));
        return false;
    }
    const QStringList ids = store->adoptSecrets(std::move(fetched));
    afterSecrets(key, ids, false);
    if (!ids.contains(local)) {
        setError(QStringLiteral("Oppføringen er endret utenom Hvelv og kan ikke brukes."));
        return false;
    }
    return true;
}

// Alle hemmelighetene i en felles database (eksport, helsesjekk). Én loggrad.
bool VaultController::ensureAllSecrets(const QString &key, const QString &action, const QString &detail)
{
    const auto store = sharedStore(key.isEmpty() ? MainKey : key);
    if (!store)
        return true;
    auto fetched = store->fetchSecrets({}, action, detail);
    if (!fetched.result.ok()) {
        setError(QStringLiteral("Kunne ikke hente innholdet i «%1»: %2").arg(sourceName(key), fetched.result.message));
        return false;
    }
    const int rejected = int(fetched.rejected.size());
    store->adoptSecrets(std::move(fetched));
    afterSecrets(key, {}, true);
    if (rejected > 0)
        emit toast(QStringLiteral("%1 oppføring(er) i «%2» er endret utenom Hvelv og ble utelatt.").arg(rejected).arg(sourceName(key)));
    return true;
}

void VaultController::logReveal(const QString &id, const QString &field)
{
    const auto store = sharedStore(sourceKeyOf(id));
    if (store)
        store->logEvent(QStringLiteral("vist"), localIdOf(id), field);
}

void VaultController::logCopy(const QString &id, const QString &field)
{
    const auto store = sharedStore(sourceKeyOf(id));
    if (store)
        store->logEvent(QStringLiteral("kopiert"), localIdOf(id), field);
}

QVariantList VaultController::auditLog(const QString &key, const QString &entryId, int limit)
{
    QVariantList out;
    const auto store = sharedStore(key);
    if (!store)
        return out;
    VaultStore::Result error;
    const auto rows = store->auditLog(entryId.isEmpty() ? QString() : localIdOf(entryId), limit, &error);
    if (!error.ok()) {
        setError(QStringLiteral("Kunne ikke hente loggen: %1").arg(error.message));
        return out;
    }
    for (const auto &row : rows) {
        out << QVariantMap{
            {QStringLiteral("at"), row.at.toLocalTime()},
            {QStringLiteral("who"), row.displayName.isEmpty() ? row.login : row.displayName},
            {QStringLiteral("login"), row.login},
            {QStringLiteral("action"), row.action},
            {QStringLiteral("entryId"), row.entryId.isEmpty() ? QString() : qualify(key, row.entryId)},
            {QStringLiteral("title"), row.title},
            {QStringLiteral("detail"), row.detail},
        };
    }
    return out;
}

void VaultController::checkSharedHealth(const QString &key)
{
    if (ensureAllSecrets(key, QStringLiteral("helsesjekk")))
        emit toast(QStringLiteral("Hentet alt i «%1» for passordhelse. Hentingen er logget.").arg(sourceName(key)));
}

// Passordhelse: bare oppføringer der hemmelighetene er hentet (felles database utelates til
// «Sjekk fellesdatabasen» er brukt).
VaultData VaultController::healthData() const
{
    VaultData d = data();
    d.entries.removeIf([this](const Entry &e) { return needsSecrets(e.id); });
    return d;
}

QVariantList VaultController::sharedHealthPending() const
{
    QVariantList out;
    for (const auto &s : m_sources) {
        if (!sharedStore(s.key))
            continue;
        int missing = 0;
        for (const auto &e : s.store->data().entries)
            if (!s.store->hasSecrets(e.id))
                ++missing;
        if (missing > 0)
            out << QVariantMap{{QStringLiteral("key"), s.key}, {QStringLiteral("name"), s.name},
                               {QStringLiteral("count"), missing}};
    }
    return out;
}

// --- Avgang ---
//
// Et godkjent medlem fjernes sammen med et nøkkelbytte (alt krypteres på nytt i én transaksjon i en
// arbeidstråd). Etterpå kan man se hva medlemmet har brukt, ifølge revisjonsloggen (til informasjon).

void VaultController::removeMember(const QString &key, const QString &memberId)
{
    const auto store = sharedStore(key);
    Source *s = source(key);
    if (!store || !s || m_busy)
        return;
    QString name;
    bool approved = false;
    for (const Member &m : store->members())
        if (m.id == memberId) {
            name = m.displayName;
            approved = m.approved;
        }
    clearError();

    if (!approved) { // venter på godkjenning: avvises uten nøkkelbytte
        const auto r = store->rejectMember(memberId);
        if (!r.ok())
            setError(QStringLiteral("Kunne ikke avvise: %1").arg(r.message));
        emit sourcesChanged();
        emit memberRemoved(key, memberId, r.ok(), r.ok() ? QStringLiteral("«%1» er avvist.").arg(name) : r.message);
        return;
    }

    setBusy(true);
    s->syncing = true; // ingen synk mens nøkkelen byttes
    const int generation = m_generation;
    auto *watcher = new QFutureWatcher<SqlStore::Rotation>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, key, memberId, name, store, generation] {
        SqlStore::Rotation rotation = watcher->result();
        watcher->deleteLater();
        setBusy(false);
        Source *s = source(key);
        if (s)
            s->syncing = false;
        if (generation != m_generation || !s || s->store != store)
            return;
        if (!rotation.result.ok()) {
            setError(QStringLiteral("Kunne ikke fjerne «%1»: %2").arg(name, rotation.result.message));
            emit memberRemoved(key, memberId, false, rotation.result.message);
            return;
        }
        store->adoptRotation(std::move(rotation));
        s->syncError.clear();
        store->refreshMembers();
        syncSourceNow(key); // nye radversjoner og chiffer
        emit sourcesChanged();
        emit memberRemoved(key, memberId, true,
                           QStringLiteral("«%1» er fjernet, og databasenøkkelen er byttet.").arg(name));
    });
    watcher->setFuture(QtConcurrent::run([store, memberId] { return store->removeMemberAndRotate(memberId); }));
}

QVariantList VaultController::renewalList(const QString &key, const QString &memberId)
{
    QVariantList out;
    const auto store = sharedStore(key);
    if (!store)
        return out;
    VaultStore::Result error;
    const auto items = store->memberAccess(memberId, &error);
    if (!error.ok()) {
        setError(QStringLiteral("Kunne ikke hente oversikten: %1").arg(error.message));
        return out;
    }
    for (const auto &item : items) {
        const QString id = qualify(key, item.entryId);
        const Entry *e = data().entry(id);
        if (!e)
            continue;
        out << QVariantMap{
            {QStringLiteral("entryId"), id},
            {QStringLiteral("title"), e->title},
            {QStringLiteral("customer"), e->customer},
            {QStringLiteral("system"), e->system},
            {QStringLiteral("lastAccess"), item.lastAccess.toLocalTime()},
            {QStringLiteral("actions"), item.actions.join(QStringLiteral(", "))},
            {QStringLiteral("viaBulk"), item.viaBulk},
            {QStringLiteral("renewed"), item.renewed},
        };
    }
    std::sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        const QVariantMap x = a.toMap(), y = b.toMap();
        if (x.value("renewed").toBool() != y.value("renewed").toBool())
            return !x.value("renewed").toBool(); // det som gjenstår, først
        return QString::localeAwareCompare(x.value("title").toString(), y.value("title").toString()) < 0;
    });
    return out;
}

bool VaultController::markRenewed(const QString &key, const QString &entryId, const QString &memberId)
{
    const auto store = sharedStore(key);
    if (!store)
        return false;
    const auto r = store->logEvent(QStringLiteral("fornyet"), localIdOf(entryId), memberId);
    if (!r.ok())
        setError(QStringLiteral("Kunne ikke merke som fornyet: %1").arg(r.message));
    return r.ok();
}

void VaultController::showEntry(const QString &id)
{
    emit showEntryRequested(id);
}
