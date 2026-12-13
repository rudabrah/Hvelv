#pragma once

#include "importexport.h"
#include "sqlstore.h"
#include "storeopen.h"
#include "vaultstore.h"

#include <QFutureWatcher>
#include <QObject>
#include <QSet>
#include <QSettings>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <QJsonArray>

#include <functional>
#include <memory>

class EntryModel;
class EntryFilterModel;
class QSystemTrayIcon;
class NetworkChecks;
class GlobalHotkeys;
class AutoTyper;

class VaultController : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Vault)
    QML_SINGLETON

    Q_PROPERTY(QString vaultPath READ vaultPath NOTIFY vaultPathChanged)
    Q_PROPERTY(bool vaultExists READ vaultExists NOTIFY vaultPathChanged)
    Q_PROPERTY(bool vaultIsSql READ vaultIsSql NOTIFY vaultPathChanged)
    // Første oppstart: ingen hvelv valgt ennå, så velkomstsiden vises.
    Q_PROPERTY(bool firstRun READ isFirstRun NOTIFY vaultPathChanged)
    // Brukeren har valgt i velkomstsiden, men ikke opprettet hvelvet ennå (kan gå tilbake).
    Q_PROPERTY(bool setupActive READ isSetupActive NOTIFY vaultPathChanged)
    // SQL Server-instanser på denne PC-en, som servernavn ("localhost", "localhost\\SQLEXPRESS").
    Q_PROPERTY(QStringList localSqlServers READ localSqlServers CONSTANT)
    Q_PROPERTY(QString vaultDisplayName READ vaultDisplayName NOTIFY vaultPathChanged)
    Q_PROPERTY(bool unlocked READ isUnlocked NOTIFY unlockedChanged)
    // Åpne databaser: [{key, name, location, displayLocation, isMain, isSql, open, opening, error, count}]
    Q_PROPERTY(QVariantList sources READ sources NOTIFY sourcesChanged)
    Q_PROPERTY(int openSourceCount READ openSourceCount NOTIFY sourcesChanged)
    Q_PROPERTY(bool busy READ isBusy NOTIFY busyChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(EntryFilterModel *entries READ entries CONSTANT)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY countsChanged)
    Q_PROPERTY(int expiringCount READ expiringCount NOTIFY countsChanged)
    Q_PROPERTY(int expiredCount READ expiredCount NOTIFY countsChanged)
    Q_PROPERTY(int autoLockMinutes READ autoLockMinutes WRITE setAutoLockMinutes NOTIFY settingsChanged)
    Q_PROPERTY(int clipboardSeconds READ clipboardSeconds WRITE setClipboardSeconds NOTIFY settingsChanged)

    // Data til skjemaer og filtre
    Q_PROPERTY(QVariantList contacts READ contacts NOTIFY dataChanged)
    Q_PROPERTY(QStringList customers READ customers NOTIFY dataChanged)
    Q_PROPERTY(QStringList systems READ systems NOTIFY dataChanged)
    Q_PROPERTY(QStringList owners READ owners NOTIFY dataChanged)
    Q_PROPERTY(QVariantList entryTypes READ entryTypes CONSTANT)
    Q_PROPERTY(QVariantList templates READ templates CONSTANT)
    Q_PROPERTY(bool networkBusy READ isNetworkBusy NOTIFY networkBusyChanged)

    // Auto-Type og hurtigsøk
    Q_PROPERTY(EntryFilterModel *quickEntries READ quickEntries CONSTANT)
    Q_PROPERTY(QString hotkeySearch READ hotkeySearch WRITE setHotkeySearch NOTIFY settingsChanged)
    Q_PROPERTY(QString hotkeyAutoType READ hotkeyAutoType WRITE setHotkeyAutoType NOTIFY settingsChanged)
    Q_PROPERTY(QString hotkeyStatus READ hotkeyStatus NOTIFY settingsChanged)
    Q_PROPERTY(QString autoTypeSequence READ autoTypeSequence WRITE setAutoTypeSequence NOTIFY settingsChanged)

public:
    explicit VaultController(QObject *parent = nullptr);
    ~VaultController() override;

    void setTrayIcon(QSystemTrayIcon *tray);
    // Fra kommandolinjen: brukes for denne økten, lagres ikke som standard.
    void useVaultPathForSession(const QString &path);

    QString vaultPath() const { return m_path; }
    bool vaultExists() const;
    bool vaultIsSql() const;
    bool isFirstRun() const;
    bool isSetupActive() const;
    QStringList localSqlServers() const;
    QString vaultDisplayName() const;
    bool isUnlocked() const { return !m_sources.isEmpty() && m_sources.first().store; }
    QVariantList sources() const;
    int openSourceCount() const;
    bool isBusy() const { return m_busy; }
    QString errorMessage() const { return m_error; }
    EntryFilterModel *entries() const { return m_filter; }
    int totalCount() const { return int(data().entries.size()); }
    int expiringCount() const { return m_expiring; }
    int expiredCount() const { return m_expired; }
    int autoLockMinutes() const;
    void setAutoLockMinutes(int minutes);
    int clipboardSeconds() const;
    void setClipboardSeconds(int seconds);

    QVariantList contacts() const;
    QStringList customers() const;
    QStringList systems() const;
    QStringList owners() const;
    QVariantList entryTypes() const;
    QVariantList templates() const;
    bool isNetworkBusy() const;
    EntryFilterModel *quickEntries() const { return m_quickFilter; }
    QString hotkeySearch() const;
    void setHotkeySearch(const QString &keys);
    QString hotkeyAutoType() const;
    void setHotkeyAutoType(const QString &keys);
    QString hotkeyStatus() const { return m_hotkeyStatus; }
    QString autoTypeSequence() const;
    void setAutoTypeSequence(const QString &sequence);

    // Hvelvfil
    Q_INVOKABLE void selectVaultFile(const QUrl &url);
    Q_INVOKABLE void createVault(const QString &masterPassword); // på vaultPath
    // SQL Server: velger databasen (create = opprettes ved createVault i stedet for å åpnes).
    Q_INVOKABLE void selectSqlDatabase(const QString &server, const QString &database, bool create);
    Q_INVOKABLE QVariantMap sqlLocation() const; // {server, database} for gjeldende eller forslag
    Q_INVOKABLE bool isValidDatabaseName(const QString &name) const;
    Q_INVOKABLE void unlock(const QString &masterPassword);
    Q_INVOKABLE void lock();
    Q_INVOKABLE void changeMasterPassword(const QString &current, const QString &next);
    Q_INVOKABLE QUrl defaultVaultUrl() const;
    // Velkomstsiden: "sql" (ny database HvelvPersonlig på server) eller "file" (standard hvelvfil).
    // Valget lagres først når hvelvet er opprettet.
    Q_INVOKABLE void startSetup(const QString &kind, const QString &server = {});
    Q_INVOKABLE void restartSetup();

    // Oppføringer
    // sourceKey: databasen oppføringen skal lagres i (tom = hoveddatabasen)
    Q_INVOKABLE QVariantMap newEntry(int templateIndex = -1, const QString &sourceKey = {}) const;
    Q_INVOKABLE QVariantMap entryType(const QString &key) const;
    Q_INVOKABLE QVariantMap entry(const QString &id) const;
    Q_INVOKABLE QString saveEntry(const QVariantMap &map); // returnerer id, eller tom streng ved feil
    Q_INVOKABLE bool deleteEntry(const QString &id);

    // Kontakter
    Q_INVOKABLE QVariantMap contact(const QString &id) const;
    Q_INVOKABLE QString saveContact(const QVariantMap &map); // returnerer id
    Q_INVOKABLE bool deleteContact(const QString &id);       // fjernes også fra oppføringene

    // Vedlegg (kun på lagrede oppføringer). Data sendes aldri til QML.
    Q_INVOKABLE bool addAttachment(const QString &entryId, const QUrl &file);
    Q_INVOKABLE bool saveAttachment(const QString &entryId, const QString &attachmentId, const QUrl &target);
    Q_INVOKABLE bool removeAttachment(const QString &entryId, const QString &attachmentId);

    // Import: forhåndsvis først, så commitImport(). Hvelv-filer krever passord (asynkront).
    Q_INVOKABLE QVariantMap previewImport(const QUrl &file);
    Q_INVOKABLE void previewVaultImport(const QUrl &file, const QString &password); // -> importPreviewReady
    Q_INVOKABLE QVariantMap commitImport(bool skipDuplicates, const QString &customer, const QString &tag,
                                         const QString &targetKey = {});
    Q_INVOKABLE void cancelImport();

    // Kalender (.ics). Uten hemmeligheter.
    Q_INVOKABLE bool exportCalendar(const QUrl &target, bool includeExpired = false);
    Q_INVOKABLE bool openInCalendar(const QString &entryId); // åpner .ics i standard kalenderapp

    // Eksport
    Q_INVOKABLE bool exportCsv(const QUrl &target, const QString &sourceKey = {});
    Q_INVOKABLE void exportVault(const QUrl &target, const QString &password, const QString &sourceKey = {}); // -> exportFinished
    // Ny SQL Server-database med alt innhold, låst med password. -> exportFinished
    Q_INVOKABLE void exportToSql(const QString &server, const QString &database, const QString &password,
                                 const QString &sourceKey = {});

    // Tilleggsdatabaser. Resultat -> connectionFinished. Passordet lagres kryptert i hoveddatabasen.
    Q_INVOKABLE void addFileConnection(const QString &name, const QUrl &file, const QString &password, bool create);
    Q_INVOKABLE void addSqlConnection(const QString &name, const QString &server, const QString &database,
                                      const QString &password, bool create);
    Q_INVOKABLE void unlockConnection(const QString &key, const QString &password);
    // Felles database: opprett (du blir første medlem) eller bli med (registrer deg og vent på
    // godkjenning). Nøkkelparet lagres kryptert i hoveddatabasen. Resultat -> connectionFinished.
    Q_INVOKABLE void addSharedConnection(const QString &name, const QString &server, const QString &database,
                                         const QString &displayName, bool create);
    Q_INVOKABLE void retryConnection(const QString &key); // f.eks. etter at du er godkjent
    Q_INVOKABLE void refreshMembers(const QString &key);
    // Henter endringer fra alle SQL-databaser nå (ellers hvert 20. sekund).
    Q_INVOKABLE void syncNow() { syncAll(true); }
    // Etter entryConflict: keepMine lagrer din versjon over deres (eller som ny oppføring hvis
    // den er slettet). Returnerer id-en som ble lagret, tom ellers.
    Q_INVOKABLE QString resolveConflict(const QVariantMap &mine, bool keepMine);
    // Medlemmer i en åpen felles database: [{id, displayName, login, fingerprint, approved, isMe, registeredAt}]
    Q_INVOKABLE QVariantList members(const QString &key);
    // Felles database: hemmeligheter hentes ved behov (og logges). requestSecrets -> secretsReady.
    Q_INVOKABLE bool needsSecrets(const QString &id) const;
    Q_INVOKABLE bool secretsFailed(const QString &id) const;
    Q_INVOKABLE bool isSharedEntry(const QString &id) const;
    Q_INVOKABLE void requestSecrets(const QString &id);
    Q_INVOKABLE void logReveal(const QString &id, const QString &field); // «vist» i loggen
    // Revisjonslogg for en felles database: [{at, who, login, action, entryId, title, detail}], nyeste først.
    Q_INVOKABLE QVariantList auditLog(const QString &key, const QString &entryId = {}, int limit = 500);
    Q_INVOKABLE void checkSharedHealth(const QString &key); // henter alt (logges som «helsesjekk»)
    // Avgang: fjerner medlemmet (godkjent: med nøkkelbytte) -> memberRemoved.
    Q_INVOKABLE void removeMember(const QString &key, const QString &memberId);
    // Det et tidligere medlem har brukt: [{entryId, title, customer, system, lastAccess, actions, viaBulk, renewed}]
    Q_INVOKABLE QVariantList renewalList(const QString &key, const QString &memberId);
    Q_INVOKABLE bool markRenewed(const QString &key, const QString &entryId, const QString &memberId);
    Q_INVOKABLE void showEntry(const QString &id); // -> showEntryRequested (lukker dialoger, velger oppføringen)
    // Godkjenner bare hvis fingeravtrykket fortsatt er det brukeren har sammenlignet.
    Q_INVOKABLE bool approveMember(const QString &key, const QString &memberId, const QString &fingerprint);
    Q_INVOKABLE bool removeConnection(const QString &key); // sletter ikke selve databasen
    Q_INVOKABLE QString displayPath(const QUrl &file) const;
    // Kopierer (eller flytter) en oppføring til en annen åpen database. Returnerer ny id.
    Q_INVOKABLE QString copyEntryTo(const QString &id, const QString &targetKey, bool move);

    // Auto-Type: målvinduet huskes når hurtigtasten trykkes.
    Q_INVOKABLE void requestQuickSearch();
    Q_INVOKABLE void requestAutoType();
    Q_INVOKABLE bool autoType(const QString &entryId, bool rememberWindow = false);
    Q_INVOKABLE QString validateSequence(const QString &sequence) const; // tom = gyldig

    // QR-kode for TOTP: fra skjermen (asynkront, Hvelv skjules et øyeblikk), utklippstavlen eller fil.
    // Resultat: { ok, otpauth, error }
    Q_INVOKABLE void scanQrFromScreen();                 // -> qrScanned
    Q_INVOKABLE QVariantMap scanQrFromClipboard() const;
    Q_INVOKABLE QVariantMap scanQrFromFile(const QUrl &file) const;

    // Passordhelse
    Q_INVOKABLE QVariantMap healthReport() const;
    Q_INVOKABLE int passwordBits(const QString &password) const;
    Q_INVOKABLE void checkBreaches();                 // HIBP, k-anonymitet -> breachCheckFinished
    Q_INVOKABLE QStringList tlsTargets() const;       // unike https-verter fra oppføringene
    Q_INVOKABLE void checkTls(const QString &target); // URL eller vert[:port] -> tlsChecked

    // Leser .cer/.crt/.pem/.der/.pfx/.p12 og returnerer felt for sertifikat-typen.
    Q_INVOKABLE QVariantMap readCertificate(const QUrl &file, const QString &pfxPassword = {}) const;

    // Verktøy
    Q_INVOKABLE void copyToClipboard(const QString &text, bool sensitive = true);
    Q_INVOKABLE void copyField(const QString &id, const QString &field);
    // field: "fields.<nøkkel>", "custom.<indeks>" eller "history.<indeks>" i tillegg til de vanlige

    Q_INVOKABLE QVariantMap totp(const QString &id) const;
    Q_INVOKABLE bool isValidTotp(const QString &secret) const;
    Q_INVOKABLE QString generatePassword(int length, bool lower, bool upper, bool digits,
                                         bool symbols, bool avoidAmbiguous) const;
    Q_INVOKABLE void openUrl(const QString &url) const;
    Q_INVOKABLE void clearError();

signals:
    void vaultPathChanged();
    void unlockedChanged();
    void busyChanged();
    void errorMessageChanged();
    void countsChanged();
    void settingsChanged();
    void masterPasswordChanged();
    void dataChanged();                     // oppføringer eller kontakter er endret
    void entryChanged(const QString &id);   // f.eks. nytt vedlegg
    // Noen andre har endret eller slettet oppføringen du prøvde å lagre. info: {id, title,
    // mine (kartet du prøvde å lagre), theirs (nåværende, tom hvis slettet), deleted,
    // updatedBy, updatedAt, fields (navn på felt som er forskjellige)}.
    void entryConflict(const QVariantMap &info);
    void secretsReady(const QString &id, bool ok, const QString &message);
    void memberRemoved(const QString &key, const QString &memberId, bool ok, const QString &message);
    void showEntryRequested(const QString &id);
    void synced(const QString &key, bool changed); // etter hver henting fra en SQL-database
    void importPreviewReady(const QVariantMap &preview);
    void exportFinished(bool ok, const QString &message);
    void sourcesChanged();
    void connectionFinished(bool ok, const QString &message);
    void healthChanged();
    void breachCheckFinished(bool ok, const QString &message);
    void tlsChecked(const QString &target, const QVariantMap &result);
    void networkBusyChanged();
    void quickSearchRequested(const QString &windowTitle, bool forAutoType);
    void qrScanned(const QVariantMap &result);
    void toast(const QString &message);
    void setupFinished(); // første hvelv er opprettet fra velkomstsiden
    void showAttentionRequested(); // fra varsel i systemkurven

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void setBusy(bool busy);
    void setError(const QString &message);
    void setPath(const QString &path, bool remember = true);
    // En åpen (eller ventende) database. m_sources[0] er hoveddatabasen.
    struct Source
    {
        QString key;      // MainKey eller tilkoblingens id
        QString name;
        QString location; // filsti eller sqlserver://…
        std::shared_ptr<hvelv::VaultStore> store; // null = ikke åpnet (se error)
        QString error;
        bool opening = false;
        bool shared = false;   // felles database (åpnes med nøkkelpar, ikke passord)
        bool pending = false;  // felles: venter på godkjenning
        QString fingerprint;   // felles: fingeravtrykket til din nøkkel
        bool syncing = false;  // henter endringer i bakgrunnen
        QString syncError;     // siste synkfeil (vises under «Databaser…»)
        QDateTime lastSync;
    };
    static const QString MainKey;
    static QString sourceKeyOf(const QString &id);
    static QString localIdOf(const QString &id);
    static QString qualify(const QString &key, const QString &localId);
    static void qualifyChanges(const QString &key, hvelv::ChangeSet &changes);

    // Lagrer endringer (id-er som i data()) i databasen de hører til. Setter feilmelding ved feil.
    bool commit(const hvelv::ChangeSet &changes);
    const hvelv::VaultData &data() const;   // alle åpne databaser; tomt når låst
    const hvelv::VaultData *localData(const QString &key) const; // én database med egne id-er
    Source *source(const QString &key);
    const Source *source(const QString &key) const;
    QString sourceName(const QString &key) const;
    void startMain(std::shared_ptr<hvelv::VaultStore> store);
    void openSource(const QString &key, const QByteArray &password, bool create,
                    const std::function<void(bool, const QString &)> &done);
    void openShared(const QString &key, const hvelv::SharedIdentity &identity,
                    const std::function<void(bool, const QString &)> &done);
    static hvelv::SharedIdentity identityOf(const QJsonObject &connection);
    void syncAll(bool manual);
    void syncSource(const QString &key, bool manual);
    bool syncSourceNow(const QString &key); // i GUI-tråden, ved konflikt
    std::shared_ptr<hvelv::SqlStore> sharedStore(const QString &key) const; // null hvis ikke felles
    bool useSecrets(const QString &id, const QString &action, const QString &detail = {});
    bool ensureAllSecrets(const QString &key, const QString &action, const QString &detail = {});
    void afterSecrets(const QString &key, const QStringList &localIds, bool many);
    void logCopy(const QString &id, const QString &field);
    hvelv::VaultData healthData() const;
    QVariantList sharedHealthPending() const;
    void afterSync(const QString &key, bool dataChanged, bool membersChanged);
    void reportConflict(const QVariantMap &mine, const QString &id);
    // Åpner med opener i en arbeidstråd (passord eller nøkkelpar).
    void openSourceWith(const QString &key, std::function<hvelv::OpenedStore()> opener,
                        const std::function<void(bool, const QString &)> &done);
    void addConnection(const QString &name, const QString &location, const QString &password, bool create);
    bool updateConnections(const std::function<void(QJsonArray &)> &fn);
    void rebuildMerged();
    void refreshModels();
    void afterDataChange();            // oppdaterer modell-kontakter, tellere og signaler
    NetworkChecks *net();
    void initAutoType();
    void applyHotkeys();
    void recount();
    void checkReminders();
    void dailyRefresh();

    QSettings m_settings;
    QString m_path;
    bool m_sessionOnlyPath = false;
    bool m_sqlCreate = false; // valgt SQL-database skal opprettes, ikke åpnes
    bool m_setupActive = false;
    QList<Source> m_sources;  // tom = låst
    hvelv::VaultData m_merged;
    int m_generation = 0;     // økes ved låsing, så svar fra bakgrunnsåpning kan forkastes
    EntryModel *m_model;
    EntryFilterModel *m_filter;
    bool m_busy = false;
    QString m_error;
    int m_expiring = 0;
    int m_expired = 0;

    QTimer m_idleTimer;
    QTimer m_clipboardTimer;
    QTimer m_refreshTimer;
    QTimer m_syncTimer;
    static constexpr int SyncIntervalMs = 20 * 1000;
    hvelv::VaultStore::Error m_lastCommitError = hvelv::VaultStore::Error::None;
    QString m_lastClipboard;
    QDate m_lastRefreshDate;
    QSet<QString> m_notified; // "id|yyyy-MM-dd"
    QSet<QString> m_pendingSecrets; // id-er som hentes nå
    QSet<QString> m_failedSecrets;  // henting feilet; prøves bare på nytt når brukeren ber om det
    QSystemTrayIcon *m_tray = nullptr;
    hvelv::importexport::ImportResult m_pendingImport;
    NetworkChecks *m_net = nullptr;
    QHash<QString, int> m_breachCounts; // SHA-1 -> treff i HIBP; tømmes ved låsing
    bool m_breachesChecked = false;
    EntryFilterModel *m_quickFilter = nullptr;
    GlobalHotkeys *m_hotkeys = nullptr;
    AutoTyper *m_typer = nullptr;
    quintptr m_autoTypeTarget = 0;
    QString m_autoTypeTitle;
    QString m_hotkeyStatus;
};
