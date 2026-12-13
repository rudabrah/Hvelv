#pragma once

#include "crypto.h"
#include "vaultstore.h"

#include <QDateTime>
#include <QHash>
#include <QSet>
#include <functional>
#include <memory>
#include <optional>

class QSqlDatabase;

namespace hvelv {

// Hvor en SQL Server-database ligger. Skrives som "sqlserver://<server>/<database>",
// f.eks. "sqlserver://localhost/HvelvPersonlig" eller "sqlserver://(localdb)\MSSQLLocalDB/Hvelv".
struct SqlLocation
{
    QString server;
    QString database;

    QString toString() const;
    static std::optional<SqlLocation> parse(const QString &text);
    static bool isSqlLocation(const QString &text);
    static bool isValidDatabaseName(const QString &name);

    // ODBC-tilkoblingsstreng med Windows-pålogging. Tom hvis ingen SQL Server-driver er installert.
    QString odbcConnectionString(const QString &databaseOverride = {}) const;
};

// Et medlems tilgang til en felles database. Lagres (med den private nøkkelen) kryptert i
// medlemmets personlige database.
struct SharedIdentity
{
    QString memberId;
    QByteArray secretKey; // X25519
    QByteArray publicKey;

    bool isValid() const;
};

// Et medlem slik det står i hv.Members.
struct Member
{
    QString id;
    QString login;       // SUSER_SNAME() ved registrering
    QString displayName;
    QByteArray publicKey;
    bool approved = false;
    bool active = true;
    QDateTime registeredAt;
    QString approvedBy;

    QString fingerprint() const;
};

// Hvelv i en SQL Server-database (skjema i sql/v1.sql). Hemmeligheter krypteres her før de
// sendes til databasen; metadata ligger i klartekst og er bundet til hemmelighetene som AD.
//
// To typer: personlig (databasenøkkelen er pakket inn med hovedpassordet) og felles
// (sql/shared.sql: nøkkelen er pakket inn til hvert medlems offentlige nøkkel).
//
// Hver operasjon åpner sin egen tilkobling, så objektet kan brukes fra én tråd om gangen,
// men ikke nødvendigvis den samme (åpning skjer i en arbeidstråd, lagring i GUI-tråden).
class SqlStore final : public VaultStore
{
public:
    static constexpr int SchemaVersion = 3;

    struct OpenResult
    {
        Result result;
        std::shared_ptr<SqlStore> store; // satt når result.ok()
        // Oppføringer/kontakter som ble avvist fordi de er endret utenom Hvelv (titler).
        QStringList rejected;
    };

    // Oppretter databasen (eller tar i bruk en tom eksisterende) og legger inn skjemaet.
    static OpenResult create(const SqlLocation &location, const QByteArray &masterPassword,
                             const crypto::KdfParams &params = {});
    static OpenResult open(const SqlLocation &location, const QByteArray &masterPassword);

    // Felles database. Den som oppretter, blir første (godkjente) medlem; identity fylles ut.
    static OpenResult createShared(const SqlLocation &location, const QString &displayName,
                                   SharedIdentity &identity);
    // Nytt medlem: lager nøkkelpar og registrerer det. Må godkjennes av et medlem før openShared.
    static Result registerMember(const SqlLocation &location, const QString &displayName,
                                 SharedIdentity &identity);
    // Error::NotApproved hvis medlemmet venter på godkjenning.
    static OpenResult openShared(const SqlLocation &location, const SharedIdentity &identity);

    ~SqlStore() override;

    Kind kind() const override { return Kind::SqlServer; }
    QString location() const override { return m_location.toString(); }
    const VaultData &data() const override { return m_data; }

    Result apply(const ChangeSet &changes) override;
    Result changePassword(const QByteArray &current, const QByteArray &next) override;
    bool hasSecrets(const QString &entryId) const override;

    // ---- Hemmeligheter ved behov (felles database) ----
    // I en felles database har listen bare klartekstkolonnene. Hemmelighetene (passord, TOTP,
    // notater, egne felt, historikk, vedlegg) hentes med hv.GetEntrySecrets, som logger hentingen.
    // fetchSecrets kan kjøres i en arbeidstråd; adoptSecrets kjøres i tråden som eier objektet.
    struct SecretFetch
    {
        Result result;
        QList<Entry> entries;
        QHash<QString, QByteArray> rowVer;
        QStringList rejected; // titler som ikke kunne dekrypteres (endret utenom Hvelv)
    };
    // entryId tom = alle. action havner i loggen («åpnet», «autotype», «eksportert», «helsesjekk» …).
    SecretFetch fetchSecrets(const QString &entryId, const QString &action, const QString &detail = {}) const;
    QStringList adoptSecrets(SecretFetch &&fetched); // id-ene som nå har hemmeligheter

    // ---- Revisjonslogg (felles database; ingenting for personlige) ----
    Result logEvent(const QString &action, const QString &entryId, const QString &detail = {}) const;
    struct AuditRow
    {
        QDateTime at;
        QString login;
        QString memberId;
        QString displayName;
        QString action;
        QString entryId;
        QString title;
        QString detail;
    };
    QList<AuditRow> auditLog(const QString &entryId, int limit, Result *error = nullptr) const;

    // ---- Avgang (felles database) ----
    // Fjerner et godkjent medlem og bytter databasenøkkelen i én transaksjon: alt krypteres på nytt
    // og nøkkelen pakkes inn til de gjenværende. Kan kjøres i en arbeidstråd; adoptRotation i eiertråden.
    struct Rotation
    {
        Result result;
        QByteArray key;
        int keyGeneration = 0;
    };
    Rotation removeMemberAndRotate(const QString &memberId) const;
    void adoptRotation(Rotation &&rotation);
    // Avviser et medlem som venter på godkjenning (ingen nøkkel å bytte).
    Result rejectMember(const QString &memberId);
    // Oppføringer et (tidligere) medlem har brukt, fra revisjonsloggen, så de kan fornyes.
    struct AccessItem
    {
        QString entryId;
        QDateTime lastAccess;
        QStringList actions;
        bool viaBulk = false;  // bare via eksport/helsesjekk/nøkkelbytte (alt på en gang)
        bool renewed = false;  // merket «fornyet» etter siste bruk
    };
    QList<AccessItem> memberAccess(const QString &memberId, Result *error = nullptr) const;

    // ---- Synk ----
    // Det som er hentet fra databasen. fetchChanges kan kjøres i en arbeidstråd (leser bare
    // nøkkel og adresse); adopt kjøres i tråden som eier objektet.
    struct Snapshot
    {
        Result result;
        bool changed = false;        // innholdet er hentet på nytt (token endret)
        QByteArray token;
        VaultData data;
        QHash<QString, QByteArray> entryRowVer;
        QHash<QString, QByteArray> contactRowVer;
        QStringList rejected;
        std::optional<QList<Member>> members; // felles database
    };
    QByteArray changeToken() const { return m_token; }
    quint64 applyCount() const { return m_applyCount; }
    // knownToken: changeToken() lest i eiertråden. Tom token = databasen mangler hv.ChangeToken,
    // da hentes alt hver gang.
    Snapshot fetchChanges(const QByteArray &knownToken) const;
    // Tar i bruk det hentede, med mindre noe er lagret herfra siden (applyCount() != basedOn).
    struct Adopted
    {
        bool data = false;
        bool members = false;
    };
    Adopted adopt(Snapshot &&snapshot, quint64 basedOn);

    // Hvem som sist endret en oppføring (for konfliktdialogen).
    struct EntryChange
    {
        bool found = false;
        bool deleted = false;
        QString updatedBy;
        QDateTime updatedAt;
    };
    EntryChange entryChange(const QString &entryId) const;

    // Felles database
    bool isShared() const { return !m_memberId.isEmpty(); }
    QString memberId() const { return m_memberId; }
    const QList<Member> &members() const { return m_members; }
    Result refreshMembers();
    // Pakker inn databasenøkkelen til medlemmet. publicKey er nøkkelen brukeren har sammenlignet
    // fingeravtrykket for; er den byttet ut i databasen i mellomtiden, avvises godkjenningen.
    Result approveMember(const QString &memberId, const QByteArray &publicKey);

private:
    SqlStore() = default;
    // Oppretter databasen med skriptene; initKeys lagrer nøkkelinformasjonen i samme transaksjon
    // som Meta (etter at m_databaseId og m_key er satt).
    static OpenResult createDatabase(const SqlLocation &location, const char *kind, const QStringList &scripts,
                                     const std::function<Result(QSqlDatabase &, SqlStore &)> &initKeys);
    // Leser innstillinger, kontakter, koblinger, vedlegg og oppføringer med m_key.
    SecretFetch fetchSecretsWith(const QSqlDatabase &db, const QString &entryId, const QString &action,
                                 const QString &detail) const;
    Result loadContent(const QSqlDatabase &db, const QByteArray &settingsPayload, VaultData &data,
                       QHash<QString, QByteArray> &entryRowVer, QHash<QString, QByteArray> &contactRowVer,
                       QStringList &rejected) const;

    SqlLocation m_location;
    QByteArray m_databaseId;
    QByteArray m_key;
    int m_keyGeneration = 1;
    VaultData m_data;
    QHash<QString, QByteArray> m_entryRowVer;
    QHash<QString, QByteArray> m_contactRowVer;
    QString m_memberId;     // tom for personlig database
    QList<Member> m_members;
    QByteArray m_token;     // hv.ChangeToken da innholdet sist ble lest
    QSet<QString> m_secretsLoaded; // felles database: oppføringer med hentede hemmeligheter
    quint64 m_applyCount = 0;
};

} // namespace hvelv
