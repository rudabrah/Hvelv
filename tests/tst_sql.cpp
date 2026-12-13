// Tester SqlStore mot en ekte SQL Server. Kjører bare når HVELV_SQL_SERVER er satt
// (f.eks. "localhost"); ellers hoppes de over. Hver test lager sin egen database
// HvelvTest_<tilfeldig> og sletter den etterpå. Andre databaser røres ikke.
#include "crypto.h"
#include "sqlstore.h"

#include <QJsonObject>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUuid>
#include <QtTest>

using namespace hvelv;

namespace {

const crypto::KdfParams FastKdf{64, 1, 1};

// Rå SQL mot testdatabasen, for å se hva som faktisk ligger der og for å tukle med den.
class RawSql
{
public:
    explicit RawSql(const SqlLocation &loc)
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QODBC"), m_name);
        db.setDatabaseName(loc.odbcConnectionString());
        m_ok = db.open();
    }
    ~RawSql()
    {
        {
            QSqlDatabase db = QSqlDatabase::database(m_name, false);
            db.close();
        }
        QSqlDatabase::removeDatabase(m_name);
    }
    bool ok() const { return m_ok; }
    bool exec(const QString &sql)
    {
        QSqlQuery q(QSqlDatabase::database(m_name, false));
        const bool ok = q.exec(sql);
        if (!ok)
            qWarning() << q.lastError().text();
        return ok;
    }
    // Alle rader fra en spørring.
    QList<QVariantList> rows(const QString &sql)
    {
        QList<QVariantList> out;
        QSqlQuery q(QSqlDatabase::database(m_name, false));
        if (!q.exec(sql)) {
            qWarning() << q.lastError().text();
            return out;
        }
        while (q.next()) {
            QVariantList row;
            for (int i = 0; i < q.record().count(); ++i)
                row << q.value(i);
            out << row;
        }
        return out;
    }
    // Alle verdier i en tabell som tekst/bytes, for å lete etter klartekst.
    QByteArrayList allValues(const QString &table)
    {
        QByteArrayList out;
        QSqlQuery q(QSqlDatabase::database(m_name, false));
        if (!q.exec(QStringLiteral("SELECT * FROM %1").arg(table)))
            return out;
        while (q.next())
            for (int i = 0; i < q.record().count(); ++i) {
                const QVariant v = q.value(i);
                out << (v.typeId() == QMetaType::QByteArray ? v.toByteArray() : v.toString().toUtf8());
            }
        return out;
    }

private:
    QString m_name = QStringLiteral("raw-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    bool m_ok = false;
};

bool anyContains(const QByteArrayList &values, const QByteArray &needle)
{
    const QByteArray utf16(reinterpret_cast<const char *>(QString::fromUtf8(needle).utf16()), needle.size() * 2);
    for (const auto &v : values)
        if (v.contains(needle) || v.contains(utf16))
            return true;
    return false;
}

Entry sampleEntry(const QString &title)
{
    Entry e = Entry::createNew();
    e.title = title;
    e.type = QStringLiteral("api");
    e.customer = QStringLiteral("Kunde AS");
    e.system = QStringLiteral("Azure");
    e.environment = QStringLiteral("prod");
    e.owner = QStringLiteral("Ola");
    e.url = QStringLiteral("https://portal.example.com");
    e.username = QStringLiteral("app-id");
    e.password = QStringLiteral("SuperHemmelig-%1").arg(title);
    e.totpSecret = QStringLiteral("JBSWY3DPEHPK3PXP");
    e.tags = {QStringLiteral("a"), QStringLiteral("b")};
    e.expiresAt = QDate(2027, 3, 1);
    e.reminderDays = 30;
    e.reminderChannel = ReminderChannel::Both;
    e.notes = QStringLiteral("Notat æøå");
    e.renewalProcedure = QStringLiteral("Forny i portalen");
    e.customFields << CustomField{QStringLiteral("Tenant"), QStringLiteral("t-123"), true};
    e.fields.insert(QStringLiteral("clientId"), QStringLiteral("cid-1"));
    e.passwordHistory << PasswordHistoryItem{QStringLiteral("gammelt"), QDateTime::currentDateTimeUtc()};
    return e;
}

} // namespace

class TestSql : public QObject
{
    Q_OBJECT

    SqlLocation m_loc;

    SqlStore::OpenResult createStore(const QByteArray &pw = "pw")
    {
        return SqlStore::create(m_loc, pw, FastKdf);
    }

private slots:
    void locationParsing()
    {
        const auto loc = SqlLocation::parse(QStringLiteral("sqlserver://(localdb)\\MSSQLLocalDB/Hvelv_1"));
        QVERIFY(loc);
        QCOMPARE(loc->server, QStringLiteral("(localdb)\\MSSQLLocalDB"));
        QCOMPARE(loc->database, QStringLiteral("Hvelv_1"));
        QCOMPARE(loc->toString(), QStringLiteral("sqlserver://(localdb)\\MSSQLLocalDB/Hvelv_1"));
        QVERIFY(SqlLocation::isSqlLocation(QStringLiteral("SQLSERVER://x/y")));
        QVERIFY(!SqlLocation::isSqlLocation(QStringLiteral("C:/x.hvelv")));
        QVERIFY(!SqlLocation::parse(QStringLiteral("sqlserver://localhost/")));
        QVERIFY(!SqlLocation::parse(QStringLiteral("sqlserver:///db")));
        QVERIFY(!SqlLocation::parse(QStringLiteral("sqlserver://localhost/x];DROP DATABASE y;--")));
        QVERIFY(!SqlLocation::isValidDatabaseName(QStringLiteral("navn med mellomrom")));
        QVERIFY(SqlLocation::isValidDatabaseName(QStringLiteral("Hvelv-Personlig_2")));
    }

    void init()
    {
        const QString server = qEnvironmentVariable("HVELV_SQL_SERVER");
        if (server.isEmpty() && QString::fromLatin1(QTest::currentTestFunction()) != QLatin1String("locationParsing"))
            QSKIP("Sett HVELV_SQL_SERVER (f.eks. localhost) for å kjøre SQL-testene.");
        m_loc = {server, QStringLiteral("HvelvTest_") + QUuid::createUuid().toString(QUuid::Id128).left(12)};
    }

    void cleanup()
    {
        if (m_loc.server.isEmpty())
            return;
        // Slett testdatabasen (bare HvelvTest_-databaser).
        QVERIFY(m_loc.database.startsWith(QLatin1String("HvelvTest_")));
        SqlLocation master = m_loc;
        master.database = QStringLiteral("master");
        RawSql sql(master);
        sql.exec(QStringLiteral("IF DB_ID('%1') IS NOT NULL BEGIN "
                                "ALTER DATABASE [%1] SET SINGLE_USER WITH ROLLBACK IMMEDIATE; "
                                "DROP DATABASE [%1]; END").arg(m_loc.database));
    }

    void createOpenRoundTrip()
    {
        auto created = createStore();
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        QCOMPARE(created.store->kind(), VaultStore::Kind::SqlServer);
        QCOMPARE(created.store->location(), m_loc.toString());
        QVERIFY(created.store->data().entries.isEmpty());

        Contact c = Contact::createNew();
        c.name = QStringLiteral("Kari Nordmann");
        c.email = QStringLiteral("kari@kunde.no");
        c.notes = QStringLiteral("Ring før 10");
        Entry e = sampleEntry(QStringLiteral("App-registrering"));
        e.contactIds = {c.id};
        Attachment a;
        a.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        a.name = QStringLiteral("cert.pfx");
        a.mimeType = QStringLiteral("application/x-pkcs12");
        a.data = QByteArray(200 * 1024, 'x') + QByteArray("slutt");
        a.addedAt = QDateTime::currentDateTimeUtc();
        e.attachments << a;
        Entry plain = Entry::createNew();
        plain.title = QStringLiteral("Uten noe");
        plain.type.clear(); // tom type normaliseres til login

        const auto r = created.store->apply({.upsertEntries = {e, plain}, .upsertContacts = {c}});
        QVERIFY2(r.ok(), qPrintable(r.message));
        QCOMPARE(int(created.store->data().entries.size()), 2);
        QCOMPARE(createStore().result.error, VaultStore::Error::Io); // finnes allerede
        created.store.reset();

        auto opened = SqlStore::open(m_loc, "pw");
        QVERIFY2(opened.result.ok(), qPrintable(opened.result.message));
        QVERIFY(opened.rejected.isEmpty());
        const VaultData &d = opened.store->data();
        QCOMPARE(int(d.entries.size()), 2);
        QCOMPARE(int(d.contacts.size()), 1);
        QCOMPARE(d.contacts.first().notes, c.notes);
        QCOMPARE(d.contacts.first().email, c.email);

        const Entry *got = d.entry(e.id);
        QVERIFY(got);
        QCOMPARE(got->title, e.title);
        QCOMPARE(got->type, e.type);
        QCOMPARE(got->customer, e.customer);
        QCOMPARE(got->system, e.system);
        QCOMPARE(got->environment, e.environment);
        QCOMPARE(got->owner, e.owner);
        QCOMPARE(got->url, e.url);
        QCOMPARE(got->username, e.username);
        QCOMPARE(got->password, e.password);
        QCOMPARE(got->totpSecret, e.totpSecret);
        QCOMPARE(got->tags, e.tags);
        QCOMPARE(got->expiresAt, e.expiresAt);
        QCOMPARE(got->reminderDays, 30);
        QCOMPARE(got->reminderChannel, ReminderChannel::Both);
        QCOMPARE(got->notes, e.notes);
        QCOMPARE(got->renewalProcedure, e.renewalProcedure);
        QCOMPARE(got->fields, e.fields);
        QCOMPARE(int(got->customFields.size()), 1);
        QCOMPARE(got->customFields.first().value, QStringLiteral("t-123"));
        QCOMPARE(int(got->passwordHistory.size()), 1);
        QCOMPARE(got->contactIds, QStringList{c.id});
        QCOMPARE(got->createdAt.toMSecsSinceEpoch(), e.createdAt.toMSecsSinceEpoch());
        QCOMPARE(got->createdAt.timeSpec(), Qt::UTC);
        QCOMPARE(int(got->attachments.size()), 1);
        QCOMPARE(got->attachments.first().data, a.data);
        QCOMPARE(got->attachments.first().name, a.name);
        QCOMPARE(d.entry(plain.id)->type, QStringLiteral("login"));

        QCOMPARE(SqlStore::open(m_loc, "feil").result.error, VaultStore::Error::WrongPassword);
    }

    void secretsAreNotInPlaintext()
    {
        auto created = createStore();
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        Contact c = Contact::createNew();
        c.name = QStringLiteral("Per");
        c.notes = QStringLiteral("HemmeligKontaktnotat");
        Entry e = sampleEntry(QStringLiteral("Synlig tittel"));
        QVERIFY(created.store->apply({.upsertEntries = {e}, .upsertContacts = {c}}).ok());

        RawSql sql(m_loc);
        QVERIFY(sql.ok());
        const QByteArrayList entries = sql.allValues(QStringLiteral("hv.Entries"));
        QVERIFY(anyContains(entries, "Synlig tittel")); // metadata er lesbart i SSMS
        QVERIFY(anyContains(entries, "Kunde AS"));
        QVERIFY(anyContains(entries, e.url.toUtf8()));      // URL, brukernavn og tagger er metadata (skjema 2)
        QVERIFY(anyContains(entries, e.username.toUtf8()));
        for (const QByteArray secret : {e.password.toUtf8(), e.totpSecret.toUtf8(), QByteArray("t-123"),
                                         QByteArray("gammelt"), e.notes.toUtf8(), e.renewalProcedure.toUtf8()})
            QVERIFY2(!anyContains(entries, secret), secret.constData());
        QVERIFY(!anyContains(sql.allValues(QStringLiteral("hv.Contacts")), "HemmeligKontaktnotat"));
    }

    void tamperingIsRejected()
    {
        auto created = createStore();
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        Entry a = sampleEntry(QStringLiteral("A"));
        Entry b = sampleEntry(QStringLiteral("B"));
        Entry c = sampleEntry(QStringLiteral("C"));
        QVERIFY(created.store->apply({.upsertEntries = {a, b, c}}).ok());

        RawSql sql(m_loc);
        // Endret tittel direkte i databasen
        QVERIFY(sql.exec(QStringLiteral("UPDATE hv.Entries SET Title = N'Falsk' WHERE EntryId = '%1'").arg(a.id)));
        // Byttet hemmeligheten til en annen oppføring inn
        QVERIFY(sql.exec(QStringLiteral("UPDATE hv.Entries SET Payload = (SELECT Payload FROM hv.Entries WHERE EntryId = '%1') "
                                        "WHERE EntryId = '%2'").arg(c.id, b.id)));

        auto opened = SqlStore::open(m_loc, "pw");
        QVERIFY(opened.result.ok());
        QStringList rejected = opened.rejected;
        rejected.sort();
        QCOMPARE(rejected, (QStringList{QStringLiteral("B"), QStringLiteral("Falsk")}));
        QCOMPARE(int(opened.store->data().entries.size()), 1);
        QCOMPARE(opened.store->data().entries.first().password, c.password);
    }

    void conflictIsDetected()
    {
        auto created = createStore();
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        Entry e = sampleEntry(QStringLiteral("Delt"));
        QVERIFY(created.store->apply({.upsertEntries = {e}}).ok());

        auto other = SqlStore::open(m_loc, "pw");
        QVERIFY(other.result.ok());

        Entry first = e;
        first.password = QStringLiteral("fra-A");
        QVERIFY(created.store->apply({.upsertEntries = {first}}).ok());

        Entry second = e;
        second.password = QStringLiteral("fra-B");
        const auto r = other.store->apply({.upsertEntries = {second}});
        QCOMPARE(r.error, VaultStore::Error::Conflict);
        QVERIFY(!r.message.isEmpty());
        QCOMPARE(other.store->data().entry(e.id)->password, e.password); // uendret i minnet
        QCOMPARE(other.store->apply({.deleteEntryIds = {e.id}}).error, VaultStore::Error::Conflict);

        // Den som lagret først kan fortsette å lagre.
        first.notes = QStringLiteral("videre");
        QVERIFY(created.store->apply({.upsertEntries = {first}}).ok());
        QCOMPARE(SqlStore::open(m_loc, "pw").store->data().entry(e.id)->password, QStringLiteral("fra-A"));
    }

    void deletesAndLinks()
    {
        auto created = createStore();
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        auto &store = created.store;
        Contact c = Contact::createNew();
        c.name = QStringLiteral("Kontakt");
        Entry a = sampleEntry(QStringLiteral("A"));
        a.contactIds = {c.id};
        Attachment att;
        att.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        att.name = QStringLiteral("x.txt");
        att.data = "innhold";
        a.attachments << att;
        Entry b = sampleEntry(QStringLiteral("B"));
        QVERIFY(store->apply({.upsertEntries = {a, b}, .upsertContacts = {c}}).ok());

        a.attachments.clear();
        QVERIFY(store->apply({.upsertEntries = {a}}).ok());                 // fjerner vedlegget
        QVERIFY(store->apply({.deleteContactIds = {c.id}}).ok());           // fjerner koblingen
        QVERIFY(store->apply({.deleteEntryIds = {b.id}}).ok());
        QVERIFY(store->data().entry(a.id)->contactIds.isEmpty());

        auto opened = SqlStore::open(m_loc, "pw");
        QVERIFY(opened.result.ok());
        const VaultData &d = opened.store->data();
        QCOMPARE(int(d.entries.size()), 1);
        QVERIFY(d.entries.first().attachments.isEmpty());
        QVERIFY(d.entries.first().contactIds.isEmpty());
        QVERIFY(d.contacts.isEmpty());

        RawSql sql(m_loc);
        QVERIFY(!sql.allValues(QStringLiteral("hv.Entries")).contains("B")); // slettet rad er tømt
        QVERIFY(sql.allValues(QStringLiteral("hv.Attachments")).isEmpty());
    }

    void failedChangeSetRollsBack()
    {
        auto created = createStore();
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        Entry ok = sampleEntry(QStringLiteral("Ok"));
        Entry broken = sampleEntry(QStringLiteral("Brutt"));
        broken.contactIds = {QStringLiteral("finnes-ikke")}; // fremmednøkkel feiler
        const auto r = created.store->apply({.upsertEntries = {ok, broken}});
        QVERIFY(!r.ok());
        QVERIFY(created.store->data().entries.isEmpty());

        auto opened = SqlStore::open(m_loc, "pw");
        QVERIFY(opened.result.ok());
        QVERIFY(opened.store->data().entries.isEmpty()); // ingenting ble lagret
        QVERIFY(created.store->apply({.upsertEntries = {ok}}).ok()); // og lagring virker etterpå
    }

    void changePassword()
    {
        auto created = createStore("gammelt");
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        QVERIFY(created.store->apply({.upsertEntries = {sampleEntry(QStringLiteral("X"))}}).ok());
        QCOMPARE(created.store->changePassword("feil", "nytt").error, VaultStore::Error::WrongPassword);
        QVERIFY(created.store->changePassword("gammelt", "nytt").ok());
        QCOMPARE(SqlStore::open(m_loc, "gammelt").result.error, VaultStore::Error::WrongPassword);
        auto opened = SqlStore::open(m_loc, "nytt");
        QVERIFY2(opened.result.ok(), qPrintable(opened.result.message));
        QCOMPARE(int(opened.store->data().entries.size()), 1);
    }

    void openingOtherDatabasesFails()
    {
        SqlLocation master = m_loc;
        master.database = QStringLiteral("master");
        QCOMPARE(SqlStore::open(master, "pw").result.error, VaultStore::Error::BadFormat);
        // Databasen finnes ikke
        QCOMPARE(SqlStore::open(m_loc, "pw").result.error, VaultStore::Error::Io);
        SqlLocation badServer = m_loc;
        badServer.server = QStringLiteral("finnes-ikke.invalid");
        QCOMPARE(SqlStore::open(badServer, "pw").result.error, VaultStore::Error::Io);
    }

    // ---- Synk ---------------------------------------------------------------------------------

    // To åpne kopier av samme database (som to PC-er): endringer fra den ene hentes av den andre.
    void syncPicksUpChanges()
    {
        auto a = createStore();
        QVERIFY2(a.result.ok(), qPrintable(a.result.message));
        auto b = SqlStore::open(m_loc, "pw");
        QVERIFY(b.result.ok());
        QVERIFY(!b.store->changeToken().isEmpty());

        // Ingenting nytt
        auto s = b.store->fetchChanges(b.store->changeToken());
        QVERIFY(s.result.ok());
        QVERIFY(!s.changed);

        const Entry e = sampleEntry(QStringLiteral("Ny fra A"));
        QVERIFY(a.store->apply({.upsertEntries = {e}}).ok());
        s = b.store->fetchChanges(b.store->changeToken());
        QVERIFY2(s.result.ok(), qPrintable(s.result.message));
        QVERIFY(s.changed);
        QVERIFY(b.store->adopt(std::move(s), b.store->applyCount()).data);
        QCOMPARE(int(b.store->data().entries.size()), 1);
        QCOMPARE(b.store->data().entries.first().password, e.password);
        QVERIFY(!b.store->fetchChanges(b.store->changeToken()).changed);

        // Sletting og innstillinger oppdages også.
        QVERIFY(a.store->apply({.deleteEntryIds = {e.id}}).ok());
        s = b.store->fetchChanges(b.store->changeToken());
        QVERIFY(s.changed);
        b.store->adopt(std::move(s), b.store->applyCount());
        QVERIFY(b.store->data().entries.isEmpty());
        ChangeSet settings;
        settings.settings = QJsonObject{{"x", 1}};
        QVERIFY(a.store->apply(settings).ok());
        QVERIFY(b.store->fetchChanges(b.store->changeToken()).changed);

        // Lagret lokalt mens vi hentet: det hentede forkastes.
        s = b.store->fetchChanges(b.store->changeToken());
        const quint64 before = b.store->applyCount();
        QVERIFY(b.store->apply({.upsertEntries = {sampleEntry(QStringLiteral("Fra B"))}}).ok());
        QVERIFY(!b.store->adopt(std::move(s), before).data);
        QCOMPARE(int(b.store->data().entries.size()), 1);
    }

    void conflictThenSyncAndRetry()
    {
        auto a = createStore();
        QVERIFY2(a.result.ok(), qPrintable(a.result.message));
        Entry e = sampleEntry(QStringLiteral("Delt"));
        QVERIFY(a.store->apply({.upsertEntries = {e}}).ok());
        auto b = SqlStore::open(m_loc, "pw");
        QVERIFY(b.result.ok());

        Entry fromA = e;
        fromA.password = QStringLiteral("endret-av-A");
        QVERIFY(a.store->apply({.upsertEntries = {fromA}}).ok());

        Entry fromB = e;
        fromB.password = QStringLiteral("endret-av-B");
        QCOMPARE(b.store->apply({.upsertEntries = {fromB}}).error, VaultStore::Error::Conflict);

        const auto change = b.store->entryChange(e.id);
        QVERIFY(change.found);
        QVERIFY(!change.deleted);
        QVERIFY(!change.updatedBy.isEmpty());

        // Etter synk ser B As versjon, og kan velge å lagre sin egen over den.
        auto s = b.store->fetchChanges(b.store->changeToken());
        b.store->adopt(std::move(s), b.store->applyCount());
        QCOMPARE(b.store->data().entry(e.id)->password, QStringLiteral("endret-av-A"));
        QVERIFY(b.store->apply({.upsertEntries = {fromB}}).ok());
        QVERIFY(SqlStore::open(m_loc, "pw").store->data().entry(e.id)->password == QStringLiteral("endret-av-B"));

        // Slettet av A: B får konflikt, og entryChange sier at den er slettet.
        auto s2 = a.store->fetchChanges(a.store->changeToken());
        a.store->adopt(std::move(s2), a.store->applyCount());
        QVERIFY(a.store->apply({.deleteEntryIds = {e.id}}).ok());
        QCOMPARE(b.store->apply({.upsertEntries = {fromB}}).error, VaultStore::Error::Conflict);
        QVERIFY(b.store->entryChange(e.id).deleted);
    }

    // Databaser laget før 2d-2 får synk-prosedyrene når eieren åpner dem.
    void olderDatabaseGetsSyncProcedures()
    {
        auto a = createStore();
        QVERIFY2(a.result.ok(), qPrintable(a.result.message));
        {
            RawSql sql(m_loc);
            QVERIFY(sql.exec(QStringLiteral("DROP PROCEDURE hv.ChangeToken")));
            QVERIFY(sql.exec(QStringLiteral("DROP PROCEDURE hv.EntryInfo")));
        }
        QVERIFY(a.store->fetchChanges({}).changed); // uten token: alt hentes
        auto b = SqlStore::open(m_loc, "pw");
        QVERIFY(b.result.ok());
        QVERIFY(!b.store->changeToken().isEmpty());
    }

    // ---- Felles database ----------------------------------------------------------------------

    // To medlemmer (to nøkkelpar, samme Windows-pålogging): registrering, godkjenning og deling.
    void sharedMembersShareEntries()
    {
        SharedIdentity anne;
        auto created = SqlStore::createShared(m_loc, QStringLiteral("Anne"), anne);
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        QVERIFY(anne.isValid());
        QVERIFY(created.store->isShared());
        QCOMPARE(created.store->members().size(), 1);
        QVERIFY(created.store->members().first().approved);
        const Entry shared = sampleEntry(QStringLiteral("Felles"));
        QVERIFY(created.store->apply({.upsertEntries = {shared}}).ok());

        // Bjørn registrerer seg og venter.
        SharedIdentity bjorn;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Bjørn"), bjorn).ok());
        QVERIFY(bjorn.isValid());
        QVERIFY(bjorn.memberId != anne.memberId);
        const auto pending = SqlStore::openShared(m_loc, bjorn);
        QCOMPARE(pending.result.error, VaultStore::Error::NotApproved);
        QVERIFY(pending.result.message.contains(crypto::fingerprint(bjorn.publicKey)));

        // Anne ser Bjørn og godkjenner etter å ha sammenlignet fingeravtrykket.
        auto anneStore = SqlStore::openShared(m_loc, anne);
        QVERIFY2(anneStore.result.ok(), qPrintable(anneStore.result.message));
        QCOMPARE(anneStore.store->members().size(), 2);
        const Member waiting = anneStore.store->members().at(1);
        QVERIFY(!waiting.approved);
        QCOMPARE(waiting.displayName, QStringLiteral("Bjørn"));
        QCOMPARE(waiting.fingerprint(), crypto::fingerprint(bjorn.publicKey));
        QVERIFY(anneStore.store->approveMember(waiting.id, waiting.publicKey).ok());
        QVERIFY(anneStore.store->members().at(1).approved);
        // Allerede godkjent
        QCOMPARE(anneStore.store->approveMember(waiting.id, waiting.publicKey).error, VaultStore::Error::Conflict);

        // Bjørn åpner og ser Annes oppføring, og lagrer en egen.
        auto bjornStore = SqlStore::openShared(m_loc, bjorn);
        QVERIFY2(bjornStore.result.ok(), qPrintable(bjornStore.result.message));
        QCOMPARE(int(bjornStore.store->data().entries.size()), 1);
        QVERIFY(bjornStore.store->data().entries.first().password.isEmpty()); // hentes ved behov
        auto fetched = bjornStore.store->fetchSecrets(shared.id, QStringLiteral("åpnet"));
        QVERIFY2(fetched.result.ok(), qPrintable(fetched.result.message));
        QCOMPARE(bjornStore.store->adoptSecrets(std::move(fetched)), QStringList{shared.id});
        QCOMPARE(bjornStore.store->data().entries.first().password, shared.password);
        QVERIFY(bjornStore.store->apply({.upsertEntries = {sampleEntry(QStringLiteral("Fra Bjørn"))}}).ok());
        QCOMPARE(int(SqlStore::openShared(m_loc, anne).store->data().entries.size()), 2);

        // Felles database kan ikke åpnes med passord, og har ikke eget passord.
        QCOMPARE(SqlStore::open(m_loc, "pw").result.error, VaultStore::Error::UnsupportedVersion);
        QVERIFY(!bjornStore.store->changePassword("a", "b").ok());

        // Ingen hemmeligheter eller private nøkler i klartekst.
        RawSql sql(m_loc);
        QVERIFY(sql.ok());
        for (const QString table : {QStringLiteral("hv.Entries"), QStringLiteral("hv.Members"), QStringLiteral("hv.AuditLog")}) {
            const QByteArrayList values = sql.allValues(table);
            QVERIFY(!anyContains(values, shared.password.toUtf8()));
            QVERIFY(!anyContains(values, anne.secretKey));
            QVERIFY(!anyContains(values, bjorn.secretKey));
        }
        // Åpninger og godkjenningen er logget.
        const QByteArrayList log = sql.allValues(QStringLiteral("hv.AuditLog"));
        QVERIFY(anyContains(log, "godkjent"));
        QVERIFY(anyContains(log, QStringLiteral("åpnet").toUtf8()));
    }

    // Felles database: listen har bare metadata, hemmeligheter hentes med logging, og loggen
    // kan ikke skrives for et annet (eller ikke godkjent) medlem.
    void sharedSecretsOnDemandAndAudit()
    {
        SharedIdentity anne;
        auto created = SqlStore::createShared(m_loc, QStringLiteral("Anne"), anne);
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        Entry a = sampleEntry(QStringLiteral("Med vedlegg"));
        Attachment att;
        att.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        att.name = QStringLiteral("hemmelig.pfx");
        att.data = "pfx-innhold";
        a.attachments << att;
        const Entry b = sampleEntry(QStringLiteral("Annen"));
        QVERIFY(created.store->apply({.upsertEntries = {a, b}}).ok());
        QVERIFY(created.store->hasSecrets(a.id)); // det Anne selv har lagret

        SharedIdentity bjorn;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Bjørn"), bjorn).ok());
        QVERIFY(created.store->refreshMembers().ok());
        const Member waiting = created.store->members().at(1);
        QVERIFY(created.store->approveMember(waiting.id, waiting.publicKey).ok());
        auto bj = SqlStore::openShared(m_loc, bjorn);
        QVERIFY2(bj.result.ok(), qPrintable(bj.result.message));
        SqlStore &store = *bj.store;

        // Listen: metadata, URL, brukernavn og tagger – ingen hemmeligheter.
        const Entry *listed = store.data().entry(a.id);
        QVERIFY(listed);
        QCOMPARE(listed->title, a.title);
        QCOMPARE(listed->url, a.url);
        QCOMPARE(listed->username, a.username);
        QCOMPARE(listed->tags, a.tags);
        QVERIFY(listed->password.isEmpty());
        QVERIFY(listed->totpSecret.isEmpty());
        QVERIFY(listed->notes.isEmpty());
        QVERIFY(listed->attachments.isEmpty());
        QVERIFY(!store.hasSecrets(a.id));
        // Prosedyrene gir heller ikke ut hemmeligheter uten henting.
        RawSql sql(m_loc);
        for (const auto &row : sql.rows(QStringLiteral("EXEC hv.ListEntries")))
            QVERIFY(row.at(11).isNull());
        QVERIFY(sql.rows(QStringLiteral("EXEC hv.ListAttachments")).isEmpty());

        // Kan ikke lagres før den er hentet (ville tømt hemmelighetene).
        Entry edited = *listed;
        edited.notes = QStringLiteral("endret uten å hente");
        QVERIFY(!store.apply({.upsertEntries = {edited}}).ok());

        // Henting av én oppføring: med vedlegg, og logget.
        auto one = store.fetchSecrets(a.id, QStringLiteral("åpnet"));
        QVERIFY2(one.result.ok(), qPrintable(one.result.message));
        QVERIFY(one.rejected.isEmpty());
        QCOMPARE(store.adoptSecrets(std::move(one)), QStringList{a.id});
        QVERIFY(store.hasSecrets(a.id));
        QVERIFY(!store.hasSecrets(b.id));
        const Entry *full = store.data().entry(a.id);
        QCOMPARE(full->password, a.password);
        QCOMPARE(full->totpSecret, a.totpSecret);
        QCOMPARE(full->notes, a.notes);
        QCOMPARE(int(full->attachments.size()), 1);
        QCOMPARE(full->attachments.first().data, att.data);
        QVERIFY(store.logEvent(QStringLiteral("kopiert"), a.id, QStringLiteral("passord")).ok());

        // Nå kan den lagres, og endringen logges.
        Entry change = *full;
        change.notes = QStringLiteral("Bjørns notat");
        QVERIFY(store.apply({.upsertEntries = {change}}).ok());
        QVERIFY(store.hasSecrets(a.id));

        // Synk: Anne endrer den andre oppføringen – Bjørns hentede hemmeligheter beholdes.
        auto anne2 = SqlStore::openShared(m_loc, anne);
        QVERIFY(anne2.result.ok());
        auto fb = anne2.store->fetchSecrets(b.id, QStringLiteral("åpnet"));
        anne2.store->adoptSecrets(std::move(fb));
        Entry bChanged = *anne2.store->data().entry(b.id);
        bChanged.title = QStringLiteral("Annen (endret)");
        QVERIFY(anne2.store->apply({.upsertEntries = {bChanged}}).ok());
        QVERIFY(store.adopt(store.fetchChanges(store.changeToken()), store.applyCount()).data);
        QCOMPARE(store.data().entry(b.id)->title, QStringLiteral("Annen (endret)"));
        QVERIFY(store.hasSecrets(a.id));
        QCOMPARE(store.data().entry(a.id)->password, a.password);
        // … men ikke når oppføringen selv er endret av andre.
        auto fa = anne2.store->fetchSecrets(a.id, QStringLiteral("åpnet"));
        anne2.store->adoptSecrets(std::move(fa));
        Entry aChanged = *anne2.store->data().entry(a.id);
        aChanged.password = QStringLiteral("nytt-passord");
        QVERIFY(anne2.store->apply({.upsertEntries = {aChanged}}).ok());
        QVERIFY(store.adopt(store.fetchChanges(store.changeToken()), store.applyCount()).data);
        QVERIFY(!store.hasSecrets(a.id));
        QVERIFY(store.data().entry(a.id)->password.isEmpty());

        // Alt på én gang (helsesjekk): én loggrad.
        auto all = store.fetchSecrets({}, QStringLiteral("helsesjekk"));
        QVERIFY(all.result.ok());
        QCOMPARE(int(all.entries.size()), 2);
        QCOMPARE(store.adoptSecrets(std::move(all)).size(), 2);
        QCOMPARE(store.data().entry(a.id)->password, QStringLiteral("nytt-passord"));

        // Loggen: hvem, hva og hvilken oppføring – nyeste først.
        VaultStore::Result error;
        const auto log = store.auditLog({}, 100, &error);
        QVERIFY2(error.ok(), qPrintable(error.message));
        QStringList actions;
        for (const auto &row : log)
            actions << row.action;
        for (const char *expected : {"opprettet", "koblet til", "godkjent", "åpnet", "kopiert", "endret", "helsesjekk"})
            QVERIFY2(actions.contains(QString::fromUtf8(expected)), expected);
        const auto copied = std::find_if(log.begin(), log.end(), [](const auto &row) { return row.action == QStringLiteral("kopiert"); });
        QCOMPARE(copied->displayName, QStringLiteral("Bjørn"));
        QCOMPARE(copied->entryId, a.id);
        QCOMPARE(copied->title, a.title);
        QCOMPARE(copied->detail, QStringLiteral("passord"));
        QVERIFY(!copied->login.isEmpty());
        const auto health = std::find_if(log.begin(), log.end(), [](const auto &row) { return row.action == QStringLiteral("helsesjekk"); });
        QCOMPARE(health->detail, QStringLiteral("2 oppføringer"));
        for (const auto &row : store.auditLog(a.id, 100))
            QCOMPARE(row.entryId, a.id);
        const auto approved = std::find_if(log.begin(), log.end(), [](const auto &row) { return row.action == QStringLiteral("godkjent"); });
        QCOMPARE(approved->detail, QStringLiteral("Bjørn")); // navnet, ikke medlems-id-en

        // Ikke godkjent eller ukjent medlem: ingen henting og ingen logging.
        SharedIdentity carl;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Carl"), carl).ok());
        for (const QString &member : {carl.memberId, QStringLiteral("finnes-ikke")}) {
            QVERIFY(!sql.exec(QStringLiteral("EXEC hv.GetEntrySecrets @MemberId = '%1', @Action = N'åpnet'").arg(member)));
            QVERIFY(!sql.exec(QStringLiteral("EXEC hv.LogEvent @MemberId = '%1', @Action = N'falsk', @EntryId = NULL").arg(member)));
        }
        for (const auto &row : store.auditLog({}, 500))
            QVERIFY(row.action != QStringLiteral("falsk"));
    }

    // En database i skjema 1 (laget av en eldre versjon av Hvelv) oppgraderes når den åpnes:
    // URL, brukernavn og tagger flyttes ut av det krypterte innholdet til egne kolonner.
    void upgradeFromSchemaV1()
    {
        // Bygg en versjon 1-database for hånd, med formatet slik det var.
        {
            SqlLocation master = m_loc;
            master.database = QStringLiteral("master");
            RawSql sql(master);
            QVERIFY(sql.exec(QStringLiteral("CREATE DATABASE [%1]").arg(m_loc.database)));
        }
        RawSql sql(m_loc);
        QVERIFY(sql.ok());
        for (const QString script : {QStringLiteral(":/sql/v1.sql"), QStringLiteral(":/sql/sync.sql")}) {
            QFile f(script);
            QVERIFY(f.open(QIODevice::ReadOnly));
            static const QRegularExpression go(QStringLiteral("^\\s*GO\\s*$"),
                                               QRegularExpression::MultilineOption | QRegularExpression::CaseInsensitiveOption);
            for (const QString &batch : QString::fromUtf8(f.readAll()).split(go))
                if (!batch.trimmed().isEmpty())
                    QVERIFY(sql.exec(batch));
        }
        const QByteArray dbId = "db-v1-test";
        const QByteArray key = crypto::randomBytes(crypto::KeySize);
        const QByteArray salt = crypto::randomBytes(crypto::SaltSize);
        const QByteArray kek = crypto::deriveKey("pw", salt, FastKdf);
        const auto pack = [](const crypto::Sealed &s) { return s.nonce + s.mac + s.cipherText; };
        const QByteArray keyAd = QByteArray("hvelv-sql-key-v1\n") + dbId + "\nargon2id:m=64,t=1,p=1\n" + salt;
        const QList<std::pair<QString, QString>> meta{
            {"SchemaVersion", "1"}, {"Kind", "personal"}, {"DatabaseId", QString::fromLatin1(dbId)},
            {"KeyGeneration", "1"}, {"KdfAlgorithm", "argon2id"}, {"KdfMemoryKiB", "64"}, {"KdfPasses", "1"},
            {"KdfLanes", "1"}, {"KdfSalt", QString::fromLatin1(salt.toBase64())},
            {"WrappedKey", QString::fromLatin1(pack(crypto::seal(kek, keyAd, key)).toBase64())}};
        for (const auto &[name, value] : meta)
            QVERIFY(sql.exec(QStringLiteral("INSERT hv.Meta (Name, Value) VALUES (N'%1', N'%2')").arg(name, value)));

        // Format 1: URL, brukernavn og tagger lå i det krypterte innholdet.
        const auto insertV1 = [&](const Entry &e, const QString &storedTitle) {
            const QJsonObject metaV1{{"id", e.id}, {"type", e.type}, {"title", e.title}, {"customer", e.customer},
                                     {"system", e.system}, {"environment", e.environment}, {"owner", e.owner},
                                     {"expiresAt", e.expiresAt.toString(Qt::ISODate)}, {"reminderDays", e.reminderDays},
                                     {"reminderChannel", reminderChannelToString(e.reminderChannel)}};
            QJsonObject secret = e.toJson(false);
            for (const char *k : {"id", "type", "title", "customer", "system", "environment", "owner", "expiresAt",
                                  "reminderDays", "reminderChannel", "contactIds", "attachments", "createdAt", "updatedAt"})
                secret.remove(QLatin1String(k));
            const QByteArray ad = QByteArray("hvelv-entry-v1\n") + dbId + "\n1\n" + QJsonDocument(metaV1).toJson(QJsonDocument::Compact);
            const QByteArray payload = pack(crypto::seal(key, ad, QJsonDocument(secret).toJson(QJsonDocument::Compact)));
            return sql.exec(QStringLiteral(
                "INSERT hv.Entries (EntryId, EntryType, Title, Customer, SystemName, Environment, Owner, ExpiresAt, "
                "ReminderDays, ReminderChannel, KeyGeneration, Payload, CreatedAt, UpdatedAt) VALUES "
                "(N'%1', N'%2', N'%3', N'%4', N'%5', N'%6', N'%7', '%8', %9, N'%10', 1, 0x%11, SYSUTCDATETIME(), SYSUTCDATETIME())")
                .arg(e.id, e.type, storedTitle, e.customer, e.system, e.environment, e.owner,
                     e.expiresAt.toString(Qt::ISODate))
                .arg(e.reminderDays)
                .arg(reminderChannelToString(e.reminderChannel), QString::fromLatin1(payload.toHex())));
        };
        const Entry good = sampleEntry(QStringLiteral("Gammel"));
        const Entry tampered = sampleEntry(QStringLiteral("Original"));
        QVERIFY(insertV1(good, good.title));
        QVERIFY(insertV1(tampered, QStringLiteral("Tuklet"))); // tittelen stemmer ikke med AD

        auto opened = SqlStore::open(m_loc, "pw");
        QVERIFY2(opened.result.ok(), qPrintable(opened.result.message));
        QCOMPARE(opened.rejected, QStringList{QStringLiteral("Tuklet")});
        const Entry *e = opened.store->data().entry(good.id);
        QVERIFY(e);
        QCOMPARE(e->password, good.password);
        QCOMPARE(e->url, good.url);
        QCOMPARE(e->username, good.username);
        QCOMPARE(e->tags, good.tags);
        QCOMPARE(e->notes, good.notes);

        const auto cols = sql.rows(QStringLiteral("SELECT Url, Username, Tags, PayloadVersion FROM hv.Entries WHERE EntryId = N'%1'").arg(good.id));
        QCOMPARE(cols.size(), 1);
        QCOMPARE(cols.first().at(0).toString(), good.url);
        QCOMPARE(cols.first().at(1).toString(), good.username);
        QCOMPARE(cols.first().at(2).toString(), QStringLiteral("[\"a\",\"b\"]"));
        QCOMPARE(cols.first().at(3).toInt(), 2);
        QCOMPARE(sql.rows(QStringLiteral("SELECT Value FROM hv.Meta WHERE Name = N'SchemaVersion'")).first().first().toString(),
                 QString::number(SqlStore::SchemaVersion));

        // Lagring og ny åpning virker i det nye formatet.
        Entry changed = *e;
        changed.notes = QStringLiteral("etter oppgradering");
        QVERIFY(opened.store->apply({.upsertEntries = {changed}}).ok());
        auto again = SqlStore::open(m_loc, "pw");
        QVERIFY(again.result.ok());
        QCOMPARE(again.store->data().entry(good.id)->notes, QStringLiteral("etter oppgradering"));
    }

    // Avgang: et medlem fjernes, databasenøkkelen byttes og alt krypteres på nytt. Det fjernede
    // medlemmet mister tilgangen; de andre leser alt som før; fornyelseslisten viser det medlemmet brukte.
    void sharedRemoveMemberRotatesKey()
    {
        SharedIdentity anne;
        auto created = SqlStore::createShared(m_loc, QStringLiteral("Anne"), anne);
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        Contact c = Contact::createNew();
        c.name = QStringLiteral("Kontakt");
        c.notes = QStringLiteral("Kontaktnotat");
        Entry a = sampleEntry(QStringLiteral("Brukt av Bjørn"));
        a.contactIds = {c.id};
        Attachment att;
        att.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        att.name = QStringLiteral("x.pfx");
        att.data = "vedlegg";
        a.attachments << att;
        const Entry b = sampleEntry(QStringLiteral("Ikke brukt"));
        QVERIFY(created.store->apply({.upsertEntries = {a, b}, .upsertContacts = {c},
                                      .settings = QJsonObject{{"x", 1}}}).ok());

        // Bjørn og Carl er godkjent, Dora venter.
        SharedIdentity bjorn, carl, dora;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Bjørn"), bjorn).ok());
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Carl"), carl).ok());
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Dora"), dora).ok());
        QVERIFY(created.store->refreshMembers().ok());
        for (const Member &m : created.store->members())
            if (m.id == bjorn.memberId || m.id == carl.memberId)
                QVERIFY(created.store->approveMember(m.id, m.publicKey).ok());

        // Bjørn bruker oppføring a.
        auto bj = SqlStore::openShared(m_loc, bjorn);
        QVERIFY(bj.result.ok());
        bj.store->adoptSecrets(bj.store->fetchSecrets(a.id, QStringLiteral("åpnet")));
        QVERIFY(bj.store->logEvent(QStringLiteral("kopiert"), a.id, QStringLiteral("passord")).ok());
        auto carlBefore = SqlStore::openShared(m_loc, carl); // har den gamle nøkkelen
        QVERIFY(carlBefore.result.ok());

        // Kan ikke fjerne seg selv, eller et medlem som venter (det avvises).
        QVERIFY(!created.store->removeMemberAndRotate(anne.memberId).result.ok());
        QVERIFY(!created.store->removeMemberAndRotate(dora.memberId).result.ok());

        // Anne fjerner Bjørn.
        auto rotation = created.store->removeMemberAndRotate(bjorn.memberId);
        QVERIFY2(rotation.result.ok(), qPrintable(rotation.result.message));
        QCOMPARE(rotation.keyGeneration, 2);
        created.store->adoptRotation(std::move(rotation));
        QVERIFY(created.store->adopt(created.store->fetchChanges(created.store->changeToken()), created.store->applyCount()).data);
        QVERIFY(created.store->refreshMembers().ok());

        RawSql sql(m_loc);
        QCOMPARE(sql.rows(QStringLiteral("SELECT Value FROM hv.Meta WHERE Name = N'KeyGeneration'")).first().first().toString(),
                 QStringLiteral("2"));
        for (const QString table : {QStringLiteral("hv.Entries"), QStringLiteral("hv.Contacts"), QStringLiteral("hv.Attachments")})
            QVERIFY(sql.rows(QStringLiteral("SELECT 1 FROM %1 WHERE KeyGeneration <> 2 AND Payload IS NOT NULL").arg(table)).isEmpty());
        const auto bjornRow = sql.rows(QStringLiteral("SELECT IsActive, WrappedKey FROM hv.Members WHERE MemberId = N'%1'").arg(bjorn.memberId));
        QCOMPARE(bjornRow.first().at(0).toInt(), 0);
        QVERIFY(bjornRow.first().at(1).isNull());

        // Bjørn er ute: verken synk eller ny åpning virker.
        QVERIFY(!bj.store->fetchChanges(bj.store->changeToken()).result.ok());
        QVERIFY(!SqlStore::openShared(m_loc, bjorn).result.ok());
        // Carls app med gammel nøkkel kan verken lese det nye eller lagre (det ville vært kryptert med en
        // nøkkel Bjørn kjenner). Databasen avviser lagring med gammel nøkkelgenerasjon.
        auto staleRead = carlBefore.store->fetchSecrets(b.id, QStringLiteral("åpnet"));
        QVERIFY(staleRead.entries.isEmpty());
        QCOMPARE(carlBefore.store->apply({.upsertEntries = {sampleEntry(QStringLiteral("Med gammel nøkkel"))}}).error,
                 VaultStore::Error::NotApproved);

        // Carl åpner på nytt og leser alt; Anne kan fortsatt lagre.
        auto carlAfter = SqlStore::openShared(m_loc, carl);
        QVERIFY2(carlAfter.result.ok(), qPrintable(carlAfter.result.message));
        carlAfter.store->adoptSecrets(carlAfter.store->fetchSecrets({}, QStringLiteral("åpnet")));
        const Entry *readA = carlAfter.store->data().entry(a.id);
        QCOMPARE(readA->password, a.password);
        QCOMPARE(readA->attachments.first().data, att.data);
        QCOMPARE(carlAfter.store->data().contacts.first().notes, c.notes);
        QCOMPARE(carlAfter.store->data().settings.value("x").toInt(), 1);
        created.store->adoptSecrets(created.store->fetchSecrets(b.id, QStringLiteral("åpnet")));
        Entry bNew = *created.store->data().entry(b.id);
        bNew.notes = QStringLiteral("etter nøkkelbytte");
        QVERIFY2(created.store->apply({.upsertEntries = {bNew}}).ok(), "Anne skal kunne lagre med ny nøkkel");

        // Dora godkjennes etter nøkkelbyttet og får den nye nøkkelen.
        for (const Member &m : created.store->members())
            if (m.id == dora.memberId)
                QVERIFY(created.store->approveMember(m.id, m.publicKey).ok());
        QVERIFY(SqlStore::openShared(m_loc, dora).result.ok());

        // Fornyelseslisten: a er brukt av Bjørn, b ikke.
        VaultStore::Result error;
        auto access = created.store->memberAccess(bjorn.memberId, &error);
        QVERIFY2(error.ok(), qPrintable(error.message));
        QCOMPARE(access.size(), 1);
        QCOMPARE(access.first().entryId, a.id);
        QVERIFY(access.first().actions.contains(QStringLiteral("åpnet")));
        QVERIFY(access.first().actions.contains(QStringLiteral("kopiert")));
        QVERIFY(!access.first().renewed);
        QVERIFY(created.store->logEvent(QStringLiteral("fornyet"), a.id, bjorn.memberId).ok());
        QVERIFY(created.store->memberAccess(bjorn.memberId).first().renewed);
        // Den som byttet nøkkel, har hentet alt (vises som «nøkkelbytte» for alle oppføringene).
        const auto annes = created.store->memberAccess(anne.memberId);
        QCOMPARE(annes.size(), 2);

        // Loggen: fjernet og nøkkelbytte, med navnet på den som ble fjernet.
        QStringList fjernet;
        for (const auto &row : created.store->auditLog({}, 200))
            if (row.action == QStringLiteral("fjernet") || row.action == QStringLiteral("nøkkelbytte"))
                fjernet << row.action + QLatin1Char(':') + row.detail;
        QVERIFY(fjernet.contains(QStringLiteral("fjernet:Bjørn")));
        QVERIFY(fjernet.contains(QStringLiteral("nøkkelbytte:Bjørn")));
    }

    // Et medlem som venter på godkjenning, kan avvises uten nøkkelbytte.
    void sharedRejectPendingMember()
    {
        SharedIdentity anne, eve;
        auto created = SqlStore::createShared(m_loc, QStringLiteral("Anne"), anne);
        QVERIFY(created.result.ok());
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Eve"), eve).ok());
        QVERIFY(created.store->rejectMember(eve.memberId).ok());
        for (const Member &m : created.store->members())
            if (m.id == eve.memberId)
                QVERIFY(!m.active);
        QVERIFY(!SqlStore::openShared(m_loc, eve).result.ok());
        RawSql sql(m_loc);
        QCOMPARE(sql.rows(QStringLiteral("SELECT Value FROM hv.Meta WHERE Name = N'KeyGeneration'")).first().first().toString(),
                 QStringLiteral("1"));
        // Et godkjent medlem kan ikke fjernes uten nøkkelbytte (utenfor transaksjon).
        SharedIdentity frank;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Frank"), frank).ok());
        QVERIFY(created.store->refreshMembers().ok());
        for (const Member &m : created.store->members())
            if (m.id == frank.memberId)
                QVERIFY(created.store->approveMember(m.id, m.publicKey).ok());
        QVERIFY(!created.store->rejectMember(frank.memberId).ok());
    }

    void sharedApprovalRejectsSwappedKey()
    {
        SharedIdentity anne;
        auto created = SqlStore::createShared(m_loc, QStringLiteral("Anne"), anne);
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        SharedIdentity bjorn;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Bjørn"), bjorn).ok());

        // Anne har sett Bjørns fingeravtrykk, men noen bytter nøkkelen i databasen før godkjenning.
        QVERIFY(created.store->refreshMembers().ok());
        const Member seen = created.store->members().at(1);
        const crypto::KeyPair mallory = crypto::generateKeyPair();
        RawSql sql(m_loc);
        QVERIFY(sql.exec(QStringLiteral("UPDATE hv.Members SET PublicKey = 0x%1 WHERE MemberId = '%2'")
                             .arg(QString::fromLatin1(mallory.publicKey.toHex()), bjorn.memberId)));
        QCOMPARE(created.store->approveMember(seen.id, seen.publicKey).error, VaultStore::Error::Conflict);
        // Bjørn oppdager også at nøkkelen hans er endret.
        QCOMPARE(SqlStore::openShared(m_loc, bjorn).result.error, VaultStore::Error::Corrupt);
    }

    void sharedTamperingAndMembership()
    {
        SharedIdentity anne;
        auto created = SqlStore::createShared(m_loc, QStringLiteral("Anne"), anne);
        QVERIFY2(created.result.ok(), qPrintable(created.result.message));
        QVERIFY(created.store->apply({.upsertEntries = {sampleEntry(QStringLiteral("A"))}}).ok());

        // Ukjent nøkkelpar er ikke medlem.
        SharedIdentity stranger{QUuid::createUuid().toString(QUuid::WithoutBraces), {}, {}};
        const crypto::KeyPair kp = crypto::generateKeyPair();
        stranger.secretKey = kp.secretKey;
        stranger.publicKey = kp.publicKey;
        QCOMPARE(SqlStore::openShared(m_loc, stranger).result.error, VaultStore::Error::WrongPassword);

        // Et medlem som ikke er godkjent, kan ikke godkjenne andre (sjekkes i databasen).
        SharedIdentity bjorn, carl;
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Bjørn"), bjorn).ok());
        QVERIFY(SqlStore::registerMember(m_loc, QStringLiteral("Carl"), carl).ok());
        RawSql sql(m_loc);
        QVERIFY(!sql.exec(QStringLiteral("EXEC hv.ApproveMember @MemberId = '%1', @WrappedKey = 0x00, "
                                         "@KeyGeneration = 1, @Attestation = 0x00, @ApproverMemberId = '%2'")
                              .arg(carl.memberId, bjorn.memberId)));

        // Endret innpakket nøkkel avvises.
        QVERIFY(sql.exec(QStringLiteral("UPDATE hv.Members SET WrappedKey = WrappedKey + 0x00 WHERE MemberId = '%1'")
                             .arg(anne.memberId)));
        QCOMPARE(SqlStore::openShared(m_loc, anne).result.error, VaultStore::Error::Corrupt);
        // En personlig database kan ikke åpnes som felles.
        cleanup();
        auto personal = createStore();
        QVERIFY(personal.result.ok());
        QCOMPARE(SqlStore::openShared(m_loc, anne).result.error, VaultStore::Error::UnsupportedVersion);
    }
};

QTEST_GUILESS_MAIN(TestSql)
#include "tst_sql.moc"
