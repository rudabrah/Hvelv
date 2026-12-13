// VaultController: oppføringer, kontakter, vedlegg, maler og sertifikater.
// (Hvelvets livssyklus, utklippstavle og påminnelser ligger i vaultcontroller.cpp.)

#include "vaultcontroller.h"

#include "certificateinfo.h"
#include "entryfiltermodel.h"
#include "entrymodel.h"
#include "entrytypes.h"
#include "totp.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QMimeDatabase>
#include <QSaveFile>
#include <QUuid>

#include <climits>

using namespace hvelv;

namespace {

constexpr qint64 MaxAttachmentBytes = 10 * 1024 * 1024;

QString localPath(const QUrl &url)
{
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

QStringList distinctSorted(const QList<Entry> &entries, QString Entry::*member)
{
    QMap<QString, QString> byLower; // dedup uten hensyn til store/små bokstaver
    for (const auto &e : entries) {
        const QString v = (e.*member).trimmed();
        if (!v.isEmpty() && !byLower.contains(v.toLower()))
            byLower.insert(v.toLower(), v);
    }
    QStringList out = byLower.values();
    std::sort(out.begin(), out.end(), [](const QString &a, const QString &b) {
        return QString::localeAwareCompare(a, b) < 0;
    });
    return out;
}

QVariantMap contactToMap(const Contact &c, int usage)
{
    QVariantMap m = c.toJson().toVariantMap();
    m[QStringLiteral("usage")] = usage;
    return m;
}

} // namespace

// --- Lister til skjemaer/filtre ---

QVariantList VaultController::contacts() const
{
    QList<Contact> sorted = data().contacts;
    std::sort(sorted.begin(), sorted.end(), [](const Contact &a, const Contact &b) {
        return QString::localeAwareCompare(a.name, b.name) < 0;
    });
    QVariantList out;
    for (const auto &c : sorted) {
        QVariantMap m = contactToMap(c, data().contactUsage(c.id));
        m[QStringLiteral("source")] = sourceKeyOf(c.id);
        m[QStringLiteral("sourceName")] = sourceName(sourceKeyOf(c.id));
        out << m;
    }
    return out;
}

QStringList VaultController::customers() const { return distinctSorted(data().entries, &Entry::customer); }
QStringList VaultController::systems() const { return distinctSorted(data().entries, &Entry::system); }
QStringList VaultController::owners() const { return distinctSorted(data().entries, &Entry::owner); }
QVariantList VaultController::entryTypes() const { return entrytypes::types().toVariantList(); }
QVariantList VaultController::templates() const { return entrytypes::templates().toVariantList(); }

QVariantMap VaultController::entryType(const QString &key) const
{
    return entrytypes::type(key).toVariantMap();
}

// --- Oppføringer ---

QVariantMap VaultController::newEntry(int templateIndex, const QString &sourceKey) const
{
    Entry e = Entry::createNew();
    const QJsonArray all = entrytypes::templates();
    if (templateIndex >= 0 && templateIndex < all.size()) {
        const QJsonObject t = all.at(templateIndex).toObject();
        const QJsonObject p = t[QStringLiteral("preset")].toObject();
        e.type = t[QStringLiteral("type")].toString();
        e.system = p[QStringLiteral("system")].toString();
        e.url = p[QStringLiteral("url")].toString();
        e.twoFactorPlatform = p[QStringLiteral("twoFactorPlatform")].toString();
        e.renewalProcedure = p[QStringLiteral("renewalProcedure")].toString();
        e.reminderDays = p[QStringLiteral("reminderDays")].toInt(e.reminderDays);
        e.fields = p[QStringLiteral("fields")].toObject();
        for (const auto &tag : p[QStringLiteral("tags")].toArray())
            e.tags << tag.toString();
    }
    QVariantMap m = e.toJson().toVariantMap();
    const QString key = sourceKey.isEmpty() ? MainKey : sourceKey;
    m[QStringLiteral("source")] = key;
    m[QStringLiteral("sourceName")] = sourceName(key);
    return m;
}

QVariantMap VaultController::entry(const QString &id) const
{
    const Entry *e = data().entry(id);
    if (!e)
        return {};
    QVariantMap m = e->toJson(false).toVariantMap(); // vedleggsdata holdes i C++
    const int days = e->daysUntilExpiry();
    m[QStringLiteral("daysLeft")] = days == INT_MIN ? QVariant() : QVariant(days);
    m[QStringLiteral("expiryStatus")] = expiryStatusString(e->expiryStatus());
    QVariantList contacts;
    for (const auto &cid : e->contactIds)
        if (const Contact *c = data().contact(cid))
            contacts << contactToMap(*c, data().contactUsage(c->id));
    m[QStringLiteral("contacts")] = contacts;
    m[QStringLiteral("typeLabel")] = entrytypes::type(e->type)[QStringLiteral("label")].toString();
    m[QStringLiteral("source")] = sourceKeyOf(e->id);
    m[QStringLiteral("sourceName")] = sourceName(sourceKeyOf(e->id));
    m[QStringLiteral("stored")] = true; // lagret fra før: updatedAt er versjonen redigeringen bygger på
    m[QStringLiteral("shared")] = isSharedEntry(e->id);
    m[QStringLiteral("secretsLoaded")] = !needsSecrets(e->id);
    return m;
}

QString VaultController::saveEntry(const QVariantMap &map)
{
    if (!isUnlocked())
        return {};

    QVariantMap clean = map;
    for (const char *k : {"daysLeft", "expiryStatus", "contacts", "typeLabel", "attachments", "passwordHistory", "stored",
                          "shared", "secretsLoaded"})
        clean.remove(QString::fromLatin1(k));
    Entry e = Entry::fromJson(QJsonObject::fromVariantMap(clean));
    const bool wasStored = map.value(QStringLiteral("stored")).toBool();
    const QDateTime base = e.updatedAt; // versjonen redigeringen startet fra

    e.title = e.title.trimmed();
    if (e.title.isEmpty()) {
        setError(QStringLiteral("Oppføringen må ha et navn."));
        return {};
    }
    const QString expiresRaw = map.value(QStringLiteral("expiresAt")).toString().trimmed();
    if (!expiresRaw.isEmpty() && !e.expiresAt.isValid()) {
        setError(QStringLiteral("Utløpsdatoen må ha formatet ÅÅÅÅ-MM-DD."));
        return {};
    }
    if (!e.totpSecret.trimmed().isEmpty() && !totp::parse(e.totpSecret)) {
        setError(QStringLiteral("TOTP-hemmeligheten er ikke gyldig base32 eller otpauth://-lenke."));
        return {};
    }
    e.reminderDays = qBound(0, e.reminderDays, 365);
    for (auto &t : e.tags)
        t = t.trimmed();
    e.tags.removeAll(QString());
    for (const auto &key : e.fields.keys())
        if (e.fields.value(key).toString().trimmed().isEmpty())
            e.fields.remove(key);
    e.customFields.removeIf([](const CustomField &f) { return f.name.trimmed().isEmpty() && f.value.isEmpty(); });
    for (auto &f : e.customFields)
        f.name = f.name.trimmed();
    // Ny oppføring i en tilleggsdatabase: id-en får databasens prefiks.
    const QString requested = map.value(QStringLiteral("source")).toString();
    if (!e.id.contains(QLatin1Char(':')) && !requested.isEmpty() && requested != MainKey)
        e.id = qualify(requested, e.id);
    const QString key = sourceKeyOf(e.id);
    const Source *target = source(key);
    if (!target || !target->store) {
        setError(QStringLiteral("Databasen oppføringen skal lagres i, er ikke åpen."));
        return {};
    }
    e.contactIds.removeIf([this, &key](const QString &cid) { return !data().contact(cid) || sourceKeyOf(cid) != key; });
    e.contactIds.removeDuplicates();

    // Endret eller slettet (f.eks. av en kollega, hentet ved synk) siden redigeringen startet.
    if (wasStored) {
        const Entry *current = data().entry(e.id);
        if (!current || Entry::fromJson(current->toJson(false)).updatedAt != base) {
            reportConflict(map, e.id);
            return {};
        }
    }

    // Felles database: historikk og vedlegg trengs for å lagre riktig.
    if (needsSecrets(e.id) && !useSecrets(e.id, QStringLiteral("åpnet")))
        return {};
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (const Entry *existing = data().entry(e.id)) {
        e.attachments = existing->attachments; // endres bare via add/removeAttachment
        e.recordPasswordChange(*existing, now);
        e.createdAt = existing->createdAt;
        e.updatedAt = now;
    } else {
        e.attachments.clear();
        e.passwordHistory.clear();
        e.passwordChangedAt = e.password.isEmpty() ? QDateTime() : now;
        e.createdAt = now;
        e.updatedAt = now;
    }

    if (!commit({.upsertEntries = {e}})) {
        // Lagret av noen andre siden siste synk: hent nå og la brukeren velge.
        if (m_lastCommitError == VaultStore::Error::Conflict && wasStored && syncSourceNow(key))
            reportConflict(map, e.id);
        return {};
    }
    clearError();
    m_model->upsert(e);
    afterDataChange();
    return e.id;
}

bool VaultController::deleteEntry(const QString &id)
{
    if (!isUnlocked())
        return false;
    if (!data().entry(id) || !commit({.deleteEntryIds = {id}}))
        return false;
    m_model->remove(id);
    afterDataChange();
    emit toast(QStringLiteral("Oppføringen er slettet."));
    return true;
}

void VaultController::afterDataChange()
{
    recount();
    emit dataChanged();
    emit healthChanged();
}

// --- Kontakter ---

QVariantMap VaultController::contact(const QString &id) const
{
    const Contact *c = data().contact(id);
    return c ? contactToMap(*c, data().contactUsage(id)) : QVariantMap{};
}

QString VaultController::saveContact(const QVariantMap &map)
{
    if (!isUnlocked())
        return {};
    QVariantMap clean = map;
    clean.remove(QStringLiteral("usage"));
    clean.remove(QStringLiteral("source"));
    clean.remove(QStringLiteral("sourceName"));
    Contact c = Contact::fromJson(QJsonObject::fromVariantMap(clean));
    c.name = c.name.trimmed();
    c.email = c.email.trimmed();
    const QString requested = map.value(QStringLiteral("source")).toString();
    if (!c.id.contains(QLatin1Char(':')) && !requested.isEmpty() && requested != MainKey)
        c.id = qualify(requested, c.id);
    if (c.name.isEmpty() && c.email.isEmpty()) {
        setError(QStringLiteral("Kontakten må ha navn eller e-post."));
        return {};
    }

    if (!commit({.upsertContacts = {c}}))
        return {};
    clearError();
    m_model->setContacts(data().contacts);
    afterDataChange();
    return c.id;
}

bool VaultController::deleteContact(const QString &id)
{
    if (!isUnlocked())
        return false;
    // Lagringen fjerner også kontakten fra oppføringene som bruker den.
    if (!data().contact(id) || !commit({.deleteContactIds = {id}}))
        return false;
    m_model->setContacts(data().contacts);
    m_model->setEntries(data().entries);
    afterDataChange();
    emit toast(QStringLiteral("Kontakten er slettet."));
    return true;
}

// --- Vedlegg ---

bool VaultController::addAttachment(const QString &entryId, const QUrl &file)
{
    const Entry *current = data().entry(entryId);
    if (!current)
        return false;
    QFile f(localPath(file));
    if (!f.open(QIODevice::ReadOnly)) {
        setError(QStringLiteral("Kunne ikke lese filen."));
        return false;
    }
    if (f.size() > MaxAttachmentBytes) {
        setError(QStringLiteral("Vedlegg kan være maks 10 MB."));
        return false;
    }
    Attachment a;
    a.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    a.name = QFileInfo(f).fileName();
    a.mimeType = QMimeDatabase().mimeTypeForFile(QFileInfo(f)).name();
    a.data = f.readAll();
    a.addedAt = QDateTime::currentDateTimeUtc();

    Entry e = *current;
    e.attachments << a;
    e.updatedAt = a.addedAt;
    if (!commit({.upsertEntries = {e}}))
        return false;
    clearError();
    m_model->upsert(e);
    emit entryChanged(entryId);
    emit toast(QStringLiteral("«%1» er lagt til.").arg(a.name));
    return true;
}

bool VaultController::saveAttachment(const QString &entryId, const QString &attachmentId, const QUrl &target)
{
    const Entry *e = data().entry(entryId);
    if (!e)
        return false;
    for (const auto &a : e->attachments) {
        if (a.id != attachmentId)
            continue;
        QSaveFile out(localPath(target));
        if (!out.open(QIODevice::WriteOnly) || out.write(a.data) != a.data.size() || !out.commit()) {
            setError(QStringLiteral("Kunne ikke lagre filen: %1").arg(out.errorString()));
            return false;
        }
        emit toast(QStringLiteral("Lagret «%1» (ukryptert) på disk.").arg(QFileInfo(out.fileName()).fileName()));
        return true;
    }
    return false;
}

bool VaultController::removeAttachment(const QString &entryId, const QString &attachmentId)
{
    const Entry *current = data().entry(entryId);
    if (!current)
        return false;
    Entry e = *current;
    if (e.attachments.removeIf([&](const Attachment &a) { return a.id == attachmentId; }) == 0)
        return false;
    e.updatedAt = QDateTime::currentDateTimeUtc();
    if (!commit({.upsertEntries = {e}}))
        return false;
    m_model->upsert(e);
    emit entryChanged(entryId);
    return true;
}

// --- Sertifikater ---

QVariantMap VaultController::readCertificate(const QUrl &file, const QString &pfxPassword) const
{
    QFile f(localPath(file));
    if (!f.open(QIODevice::ReadOnly) || f.size() > MaxAttachmentBytes)
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("Kunne ikke lese filen.")}};
    const CertificateInfo info = ::readCertificate(f.readAll(), pfxPassword);
    if (!info.ok)
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), info.error}};
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("subject"), info.subject},
        {QStringLiteral("issuer"), info.issuer},
        {QStringLiteral("thumbprint"), info.thumbprint},
        {QStringLiteral("serialNumber"), info.serialNumber},
        {QStringLiteral("validFrom"), info.validFrom.toLocalTime().date().toString(Qt::ISODate)},
        {QStringLiteral("expiresAt"), info.validTo.toLocalTime().date().toString(Qt::ISODate)},
    };
}
