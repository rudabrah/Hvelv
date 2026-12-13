#include "sqlstore.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSysInfo>
#include <QTimeZone>
#include <QUuid>

namespace hvelv {

namespace {

const QString Prefix = QStringLiteral("sqlserver://");
constexpr char KindPersonal[] = "personal";
constexpr char KindShared[] = "shared";

// Samme grenser som for filer: en manipulert database skal ikke kunne kreve gigabytes minne.
constexpr quint32 MaxMemoryKiB = 1024 * 1024;
constexpr quint32 MaxPasses = 64;
constexpr quint32 MaxLanes = 16;

using Result = VaultStore::Result;
using Error = VaultStore::Error;

QString odbcDriver()
{
#ifdef Q_OS_WIN
    const QSettings drivers(QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\ODBC\\ODBCINST.INI\\ODBC Drivers"),
                            QSettings::NativeFormat);
    for (const char *name : {"ODBC Driver 18 for SQL Server", "ODBC Driver 17 for SQL Server"})
        if (drivers.contains(QLatin1String(name)))
            return QLatin1String(name);
    return {};
#else
    return QStringLiteral("ODBC Driver 18 for SQL Server");
#endif
}

bool isLocalServer(const QString &server)
{
    const QString s = server.trimmed().toLower();
    const QString host = s.section(QLatin1Char('\\'), 0, 0).section(QLatin1Char(','), 0, 0);
    return host == QLatin1String("localhost") || host == QLatin1String(".") || host == QLatin1String("(local)")
        || host == QLatin1String("127.0.0.1") || s.startsWith(QLatin1String("(localdb)"))
        || host == QSysInfo::machineHostName().toLower();
}

// ---- Tilkobling og spørringer ----------------------------------------------------------------

// Egen ODBC-tilkobling for én operasjon. Fjernes når objektet går ut av skop, så den aldri
// deles mellom tråder.
class Connection
{
public:
    explicit Connection(const QString &connectionString)
        : m_name(QStringLiteral("hvelv-") + QUuid::createUuid().toString(QUuid::WithoutBraces))
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QODBC"), m_name);
        db.setDatabaseName(connectionString);
        db.setConnectOptions(QStringLiteral("SQL_ATTR_LOGIN_TIMEOUT=10"));
        if (!db.open())
            m_error = db.lastError();
    }
    ~Connection()
    {
        {
            QSqlDatabase db = QSqlDatabase::database(m_name, false);
            if (db.isOpen())
                db.close();
        }
        QSqlDatabase::removeDatabase(m_name);
    }
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    bool isOpen() const { return !m_error.isValid(); }
    QSqlDatabase db() const { return QSqlDatabase::database(m_name, false); }
    QSqlError error() const { return m_error; }

private:
    QString m_name;
    QSqlError m_error;
};

// Fjerner ODBC-prefiksene ("[Microsoft][ODBC Driver 17 for SQL Server][SQL Server]").
QString cleanMessage(const QSqlError &e)
{
    QString text = e.databaseText().isEmpty() ? e.text() : e.databaseText();
    static const QRegularExpression prefix(QStringLiteral("^(\\[[^\\]]*\\]\\s*)+"));
    return text.remove(prefix).trimmed();
}

Result sqlFailure(const QSqlError &e, const QString &context = {})
{
    Result r;
    const QString code = e.nativeErrorCode();
    r.error = code.contains(QLatin1String("50001"))   ? Error::Conflict
              : code.contains(QLatin1String("50005")) ? Error::NotApproved // nøkkelen er byttet
                                                      : Error::Io;
    r.message = context.isEmpty() ? cleanMessage(e) : QStringLiteral("%1: %2").arg(context, cleanMessage(e));
    return r;
}

Result connectFailure(const Connection &c, const SqlLocation &loc)
{
    return {Error::Io, QStringLiteral("Kunne ikke koble til %1 på %2: %3")
                           .arg(loc.database, loc.server, cleanMessage(c.error()))};
}

QVariant nullable(const QByteArray &b)
{
    return b.isEmpty() ? QVariant(QMetaType::fromType<QByteArray>()) : QVariant(b);
}

QVariant nullable(const QDate &d)
{
    return d.isValid() ? QVariant(d) : QVariant(QMetaType::fromType<QDate>());
}

QDateTime utc(const QVariant &v)
{
    const QDateTime dt = v.toDateTime();
    return dt.isValid() ? QDateTime(dt.date(), dt.time(), QTimeZone::UTC) : QDateTime();
}

// Kjører EXEC/SQL med posisjonsparametre. Returnerer feil, eller ok.
Result run(QSqlQuery &q, const QString &sql, const QVariantList &args = {})
{
    q.setForwardOnly(true);
    if (!q.prepare(sql))
        return sqlFailure(q.lastError());
    for (const auto &a : args) {
        // En tom QString uten innhold blir NULL i SQL; tekstkolonnene skal ha tom tekst.
        // En eksplisitt null-verdi (QVariant(QMetaType::fromType<QString>())) blir NULL.
        if (a.typeId() == QMetaType::QString && !a.isNull() && a.toString().isNull())
            q.addBindValue(QStringLiteral(""));
        else
            q.addBindValue(a);
    }
    if (!q.exec())
        return sqlFailure(q.lastError());
    return {};
}

// ---- Kryptering -----------------------------------------------------------------------------

QByteArray pack(const crypto::Sealed &s)
{
    return s.nonce + s.mac + s.cipherText;
}

std::optional<QByteArray> unpackOpen(const QByteArray &key, const QByteArray &ad, const QByteArray &payload)
{
    constexpr int header = crypto::NonceSize + crypto::MacSize;
    if (payload.size() < header)
        return std::nullopt;
    return crypto::open(key, ad, payload.left(crypto::NonceSize), payload.mid(crypto::NonceSize, crypto::MacSize),
                        payload.mid(header));
}

QByteArray adPrefix(const char *purpose, const QByteArray &databaseId, int keyGeneration)
{
    return QByteArray(purpose) + '\n' + databaseId + '\n' + QByteArray::number(keyGeneration) + '\n';
}

QByteArray keyAd(const QByteArray &databaseId, const crypto::KdfParams &p, const QByteArray &salt)
{
    return QByteArray("hvelv-sql-key-v1\n") + databaseId + '\n'
        + QStringLiteral("argon2id:m=%1,t=%2,p=%3").arg(p.memoryKiB).arg(p.passes).arg(p.lanes).toLatin1() + '\n'
        + salt;
}

QByteArray compact(const QJsonObject &o)
{
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

// Klartekstkolonnene til en oppføring i fast form (QJsonObject sorterer nøklene).
// Versjon 1 (skjema 1): uten URL, brukernavn og tagger.
QJsonObject entryMetaV1(const Entry &e)
{
    return {{"id", e.id},
            {"type", e.type},
            {"title", e.title},
            {"customer", e.customer},
            {"system", e.system},
            {"environment", e.environment},
            {"owner", e.owner},
            {"expiresAt", e.expiresAt.isValid() ? e.expiresAt.toString(Qt::ISODate) : QString()},
            {"reminderDays", e.reminderDays},
            {"reminderChannel", reminderChannelToString(e.reminderChannel)}};
}

QJsonObject entryMeta(const Entry &e)
{
    QJsonObject o = entryMetaV1(e);
    o.insert(QStringLiteral("url"), e.url);
    o.insert(QStringLiteral("username"), e.username);
    o.insert(QStringLiteral("tags"), QJsonArray::fromStringList(e.tags));
    return o;
}

QByteArray entryAdV1(const QByteArray &dbId, int gen, const Entry &e)
{
    return adPrefix("hvelv-entry-v1", dbId, gen) + compact(entryMetaV1(e));
}

QByteArray entryAd(const QByteArray &dbId, int gen, const Entry &e)
{
    return adPrefix("hvelv-entry-v2", dbId, gen) + compact(entryMeta(e));
}

QByteArray contactAd(const QByteArray &dbId, int gen, const Contact &c)
{
    return adPrefix("hvelv-contact-v1", dbId, gen)
        + compact({{"id", c.id}, {"name", c.name}, {"company", c.company}, {"role", c.role},
                   {"email", c.email}, {"phone", c.phone}});
}

QByteArray attachmentAd(const QByteArray &dbId, int gen, const QString &attachmentId, const QString &entryId)
{
    return adPrefix("hvelv-attachment-v1", dbId, gen) + attachmentId.toUtf8() + '\n' + entryId.toUtf8();
}

QByteArray settingsAd(const QByteArray &dbId, int gen)
{
    return adPrefix("hvelv-settings-v1", dbId, gen);
}

// Alt i oppføringen som ikke har egen kolonne/tabell.
QJsonObject entrySecretPart(const Entry &e)
{
    QJsonObject o = e.toJson(false);
    for (const char *key : {"id", "type", "title", "customer", "system", "environment", "owner", "expiresAt",
                            "reminderDays", "reminderChannel", "contactIds", "attachments", "createdAt", "updatedAt",
                            "url", "username", "tags"})
        o.remove(QLatin1String(key));
    return o;
}

// En oppføring slik den blir etter en runde gjennom JSON (f.eks. tom type -> "login"),
// så AD-en som lagres er den samme som beregnes ved lesing.
Entry normalized(const Entry &e)
{
    Entry n = Entry::fromJson(e.toJson(true));
    n.createdAt = e.createdAt;
    n.updatedAt = e.updatedAt;
    return n;
}

// ---- Meta ---------------------------------------------------------------------------------

struct Meta
{
    int schemaVersion = 0;
    QString kind;
    QByteArray databaseId;
    crypto::KdfParams params;
    QByteArray salt;
    int keyGeneration = 1;
    QByteArray wrappedKey;
    QByteArray settings;
};

Result readMeta(const QSqlDatabase &db, Meta &m)
{
    QSqlQuery q(db);
    if (Result r = run(q, QStringLiteral("EXEC hv.GetMeta")); !r.ok())
        return {Error::BadFormat, QStringLiteral("Databasen er ikke et Hvelv (%1).").arg(r.message)};
    QHash<QString, QString> v;
    while (q.next())
        v.insert(q.value(0).toString(), q.value(1).toString());

    bool ok = true;
    auto num = [&](const char *key) {
        bool good = false;
        const qint64 n = v.value(QLatin1String(key)).toLongLong(&good);
        ok = ok && good && n >= 0 && n <= UINT32_MAX;
        return quint32(n);
    };
    m.schemaVersion = int(num("SchemaVersion"));
    m.kind = v.value(QStringLiteral("Kind"));
    m.databaseId = v.value(QStringLiteral("DatabaseId")).toLatin1();
    m.params.memoryKiB = num("KdfMemoryKiB");
    m.params.passes = num("KdfPasses");
    m.params.lanes = num("KdfLanes");
    m.salt = QByteArray::fromBase64(v.value(QStringLiteral("KdfSalt")).toLatin1());
    m.keyGeneration = int(num("KeyGeneration"));
    m.wrappedKey = QByteArray::fromBase64(v.value(QStringLiteral("WrappedKey")).toLatin1());
    m.settings = QByteArray::fromBase64(v.value(QStringLiteral("Settings")).toLatin1());
    const bool shared = m.kind == QLatin1String(KindShared);
    if (shared)
        ok = true; // felles database har ingen KDF-parametre (num() over feiler på dem)
    m.schemaVersion = v.value(QStringLiteral("SchemaVersion")).toInt();
    m.keyGeneration = v.value(QStringLiteral("KeyGeneration")).toInt();
    if (m.schemaVersion < 1 || m.keyGeneration < 1 || m.databaseId.isEmpty())
        return {Error::BadFormat, QStringLiteral("Hvelv-oppsettet i databasen er ufullstendig eller skadet.")};
    if (m.schemaVersion > SqlStore::SchemaVersion)
        return {Error::UnsupportedVersion,
                QStringLiteral("Databasen er laget av en nyere versjon av Hvelv (skjema %1).").arg(m.schemaVersion)};
    if (shared)
        return {};
    if (m.kind != QLatin1String(KindPersonal))
        return {Error::UnsupportedVersion, QStringLiteral("Databasetypen «%1» støttes ikke.").arg(m.kind)};
    if (!ok || m.salt.size() != crypto::SaltSize || v.value(QStringLiteral("KdfAlgorithm")) != QLatin1String("argon2id"))
        return {Error::BadFormat, QStringLiteral("Hvelv-oppsettet i databasen er ufullstendig eller skadet.")};
    if (m.params.memoryKiB < 8 || m.params.memoryKiB > MaxMemoryKiB || m.params.passes < 1
        || m.params.passes > MaxPasses || m.params.lanes < 1 || m.params.lanes > MaxLanes)
        return {Error::BadFormat, QStringLiteral("Ugyldige nøkkelparametre i databasen.")};
    return {};
}

Result setMeta(const QSqlDatabase &db, const QString &name, const QString &value)
{
    QSqlQuery q(db);
    return run(q, QStringLiteral("EXEC hv.SetMeta @Name = ?, @Value = ?"), {name, value});
}

// Nye nøkkelparametre: lagrer salt, parametre og innpakket nøkkel (i en åpen transaksjon).
Result writeKeyMeta(const QSqlDatabase &db, const QByteArray &databaseId, const QByteArray &key,
                    const QByteArray &password, const crypto::KdfParams &params)
{
    const QByteArray salt = crypto::randomBytes(crypto::SaltSize);
    QByteArray kek = crypto::deriveKey(password, salt, params);
    const QByteArray wrapped = pack(crypto::seal(kek, keyAd(databaseId, params, salt), key));
    crypto::wipe(kek);
    const QList<std::pair<QString, QString>> values{
        {QStringLiteral("KdfAlgorithm"), QStringLiteral("argon2id")},
        {QStringLiteral("KdfMemoryKiB"), QString::number(params.memoryKiB)},
        {QStringLiteral("KdfPasses"), QString::number(params.passes)},
        {QStringLiteral("KdfLanes"), QString::number(params.lanes)},
        {QStringLiteral("KdfSalt"), QString::fromLatin1(salt.toBase64())},
        {QStringLiteral("WrappedKey"), QString::fromLatin1(wrapped.toBase64())},
    };
    for (const auto &[name, value] : values)
        if (Result r = setMeta(db, name, value); !r.ok())
            return r;
    return {};
}

std::optional<QByteArray> unwrapKey(const Meta &m, const QByteArray &password)
{
    QByteArray kek = crypto::deriveKey(password, m.salt, m.params);
    auto key = unpackOpen(kek, keyAd(m.databaseId, m.params, m.salt), m.wrappedKey);
    crypto::wipe(kek);
    if (key && key->size() != crypto::KeySize)
        return std::nullopt;
    return key;
}

QStringList scriptBatches(const QString &resource)
{
    QFile f(resource);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    static const QRegularExpression go(QStringLiteral("^\\s*GO\\s*$"),
                                       QRegularExpression::MultilineOption | QRegularExpression::CaseInsensitiveOption);
    QStringList batches = QString::fromUtf8(f.readAll()).split(go);
    for (auto &b : batches)
        b = b.trimmed();
    batches.removeAll(QString());
    return batches;
}

void dropDatabase(const SqlLocation &loc)
{
    Connection master(loc.odbcConnectionString(QStringLiteral("master")));
    if (!master.isOpen())
        return;
    QSqlQuery q(master.db());
    const QString name = QStringLiteral("[%1]").arg(loc.database);
    q.exec(QStringLiteral("ALTER DATABASE %1 SET SINGLE_USER WITH ROLLBACK IMMEDIATE").arg(name));
    q.exec(QStringLiteral("DROP DATABASE %1").arg(name));
}

// Legger inn sync.sql i databaser laget før 2d-2. Krever ALTER-rettighet (eieren); for andre
// mislykkes det stille, og synk henter da alt hver gang.
void ensureSyncProcedures(const QSqlDatabase &db)
{
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT OBJECT_ID(N'hv.ChangeToken', N'P')")) || !q.next() || !q.value(0).isNull())
        return;
    q.finish();
    for (const QString &batch : scriptBatches(QStringLiteral(":/sql/sync.sql"))) {
        QSqlQuery b(db);
        if (!b.exec(batch))
            return;
    }
}

// Tom hvis prosedyren mangler.
QByteArray readChangeToken(const QSqlDatabase &db)
{
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("EXEC hv.ChangeToken")) || !q.next())
        return {};
    // Prefiks så en database uten rader ikke gir tom token.
    return QByteArray("t1|") + q.value(0).toByteArray().toHex() + '|' + q.value(1).toByteArray().toHex() + '|'
           + q.value(2).toByteArray().toHex();
}

// Klartekstkolonnene fra hv.ListEntries / hv.GetEntrySecrets som JSON (samme nøkler som Entry).
QJsonObject entryColumns(const QSqlQuery &q)
{
    return {{"id", q.value(0).toString()},
            {"type", q.value(1).toString()},
            {"title", q.value(2).toString()},
            {"customer", q.value(3).toString()},
            {"system", q.value(4).toString()},
            {"environment", q.value(5).toString()},
            {"owner", q.value(6).toString()},
            {"expiresAt", q.value(7).isNull() ? QString() : q.value(7).toDate().toString(Qt::ISODate)},
            {"reminderDays", q.value(8).toInt()},
            {"reminderChannel", q.value(9).toString()},
            {"url", q.value(15).toString()},
            {"username", q.value(16).toString()},
            {"tags", QJsonDocument::fromJson(q.value(17).toString().toUtf8()).array()}};
}

// Oppføring fra kolonnene og det dekrypterte innholdet.
Entry entryFrom(const QJsonObject &cols, const QByteArray &plain)
{
    QJsonObject o = QJsonDocument::fromJson(plain).object();
    for (auto it = cols.constBegin(); it != cols.constEnd(); ++it)
        o.insert(it.key(), it.value());
    return Entry::fromJson(o);
}

QString tagsJson(const QStringList &tags)
{
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(tags)).toJson(QJsonDocument::Compact));
}

QVariant nullText(const QString &s)
{
    return s.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(s);
}

Result writeAudit(const QSqlDatabase &db, const QString &memberId, const QString &action,
                  const QString &entryId = {}, const QString &detail = {})
{
    QSqlQuery q(db);
    return run(q, QStringLiteral("EXEC hv.LogEvent @MemberId = ?, @Action = ?, @EntryId = ?, @Detail = ?"),
               {memberId, action, nullText(entryId), nullText(detail.left(200))});
}

// Skjema 1 -> 2: nye kolonner og prosedyrer, og URL/brukernavn/tagger flyttes ut av det krypterte
// innholdet (nytt AD). Skjema 2 -> 3: kontroll av nøkkelgenerasjon og avgang. Alt i én transaksjon.
// Krever eierrettigheter til databasen.
Result upgradeSchema(const QSqlDatabase &conn, Meta &meta, const QByteArray &key, bool shared)
{
    if (meta.schemaVersion >= SqlStore::SchemaVersion)
        return {};
    QStringList batches;
    if (meta.schemaVersion < 2) {
        batches += scriptBatches(QStringLiteral(":/sql/v2.sql"));
        if (shared)
            batches += scriptBatches(QStringLiteral(":/sql/shared_v2.sql"));
    }
    batches += scriptBatches(QStringLiteral(":/sql/v3.sql"));
    if (shared)
        batches += scriptBatches(QStringLiteral(":/sql/shared_v3.sql"));
    if (batches.isEmpty())
        return {Error::Io, QStringLiteral("Fant ikke databaseskjemaet i programmet.")};

    QSqlDatabase db = conn;
    if (!db.transaction())
        return sqlFailure(db.lastError());
    const auto fail = [&](const Result &r) {
        db.rollback();
        return r;
    };
    for (const QString &batch : std::as_const(batches)) {
        QSqlQuery b(db);
        if (!b.exec(batch))
            return fail({Error::UnsupportedVersion,
                         QStringLiteral("Databasen må oppgraderes til den nye versjonen av Hvelv, men du har ikke "
                                        "rettighet til det (%1). Be den som eier databasen om å åpne den i den nye "
                                        "versjonen først.").arg(cleanMessage(b.lastError()))});
    }

    struct Row
    {
        QJsonObject cols;
        int gen = 0;
        QByteArray payload;
    };
    QList<Row> rows;
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral(
                "SELECT EntryId, EntryType, Title, Customer, SystemName, Environment, Owner, ExpiresAt, "
                "ReminderDays, ReminderChannel, KeyGeneration, Payload FROM hv.Entries "
                "WHERE IsDeleted = 0 AND PayloadVersion = 1"));
            !r.ok())
            return fail(r);
        while (q.next()) {
            Row row;
            row.cols = {{"id", q.value(0).toString()},
                        {"type", q.value(1).toString()},
                        {"title", q.value(2).toString()},
                        {"customer", q.value(3).toString()},
                        {"system", q.value(4).toString()},
                        {"environment", q.value(5).toString()},
                        {"owner", q.value(6).toString()},
                        {"expiresAt", q.value(7).isNull() ? QString() : q.value(7).toDate().toString(Qt::ISODate)},
                        {"reminderDays", q.value(8).toInt()},
                        {"reminderChannel", q.value(9).toString()}};
            row.gen = q.value(10).toInt();
            row.payload = q.value(11).toByteArray();
            rows << row;
        }
    }
    for (const Row &row : std::as_const(rows)) {
        const Entry columnsOnly = Entry::fromJson(row.cols);
        const auto plain = unpackOpen(key, entryAdV1(meta.databaseId, row.gen, columnsOnly), row.payload);
        if (!plain)
            continue; // endret utenom Hvelv: blir stående som versjon 1 og avvises ved lesing
        const Entry full = entryFrom(row.cols, *plain);
        const QByteArray payload =
            pack(crypto::seal(key, entryAd(meta.databaseId, row.gen, full), compact(entrySecretPart(full))));
        QSqlQuery u(db);
        if (Result r = run(u, QStringLiteral("UPDATE hv.Entries SET Url = ?, Username = ?, Tags = ?, Payload = ?, "
                                             "PayloadVersion = 2 WHERE EntryId = ?"),
                           {full.url, full.username, tagsJson(full.tags), payload, full.id});
            !r.ok())
            return fail(r);
    }
    if (Result r = setMeta(db, QStringLiteral("SchemaVersion"), QString::number(SqlStore::SchemaVersion)); !r.ok())
        return fail(r);
    if (!db.commit())
        return fail(sqlFailure(db.lastError()));
    meta.schemaVersion = SqlStore::SchemaVersion;
    return {};
}
} // namespace

// ---- SqlLocation ----------------------------------------------------------------------------

QString SqlLocation::toString() const
{
    return Prefix + server + QLatin1Char('/') + database;
}

std::optional<SqlLocation> SqlLocation::parse(const QString &text)
{
    if (!isSqlLocation(text))
        return std::nullopt;
    const QString rest = text.mid(Prefix.size());
    const qsizetype slash = rest.lastIndexOf(QLatin1Char('/'));
    if (slash <= 0)
        return std::nullopt;
    SqlLocation loc{rest.left(slash).trimmed(), rest.mid(slash + 1).trimmed()};
    if (loc.server.isEmpty() || !isValidDatabaseName(loc.database))
        return std::nullopt;
    return loc;
}

bool SqlLocation::isSqlLocation(const QString &text)
{
    return text.startsWith(Prefix, Qt::CaseInsensitive);
}

bool SqlLocation::isValidDatabaseName(const QString &name)
{
    // Strengere enn SQL Server krever, så navnet trygt kan settes inn i CREATE DATABASE [..].
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9_\\-]{0,99}$"));
    return re.match(name).hasMatch();
}

QString SqlLocation::odbcConnectionString(const QString &databaseOverride) const
{
    const QString driver = odbcDriver();
    if (driver.isEmpty())
        return {};
    QString s = QStringLiteral("DRIVER={%1};SERVER=%2;DATABASE=%3;Trusted_Connection=yes;APP=Hvelv;")
                    .arg(driver, server, databaseOverride.isEmpty() ? database : databaseOverride);
    // Driver 18 krever kryptert forbindelse. Lokale servere har som regel selvsignert sertifikat.
    if (driver.contains(QLatin1String("18")))
        s += isLocalServer(server) ? QStringLiteral("Encrypt=yes;TrustServerCertificate=yes;")
                                   : QStringLiteral("Encrypt=yes;");
    return s;
}

// ---- SqlStore -------------------------------------------------------------------------------

SqlStore::~SqlStore()
{
    crypto::wipe(m_key);
}

SqlStore::OpenResult SqlStore::create(const SqlLocation &location, const QByteArray &masterPassword,
                                      const crypto::KdfParams &params)
{
    return createDatabase(location, KindPersonal,
                          {QStringLiteral(":/sql/v1.sql"), QStringLiteral(":/sql/sync.sql"), QStringLiteral(":/sql/v2.sql"),
                           QStringLiteral(":/sql/v3.sql")},
                          [&](QSqlDatabase &db, SqlStore &store) {
                              return writeKeyMeta(db, store.m_databaseId, store.m_key, masterPassword, params);
                          });
}

SqlStore::OpenResult SqlStore::createDatabase(const SqlLocation &location, const char *kind,
                                              const QStringList &scripts,
                                              const std::function<Result(QSqlDatabase &, SqlStore &)> &initKeys)
{
    OpenResult out;
    if (!SqlLocation::isValidDatabaseName(location.database)) {
        out.result = {Error::BadFormat, QStringLiteral("Ugyldig databasenavn. Bruk bokstaver, tall, _ og -.")};
        return out;
    }
    if (location.odbcConnectionString().isEmpty()) {
        out.result = {Error::Io, QStringLiteral("Fant ingen ODBC-driver for SQL Server. "
                                                "Installer «ODBC Driver 18 for SQL Server» fra Microsoft.")};
        return out;
    }
    QStringList batches;
    for (const QString &script : scripts) {
        const QStringList b = scriptBatches(script);
        if (b.isEmpty()) {
            batches.clear();
            break;
        }
        batches += b;
    }
    if (batches.isEmpty()) {
        out.result = {Error::Io, QStringLiteral("Fant ikke databaseskjemaet i programmet.")};
        return out;
    }

    bool created = false;
    {
        Connection master(location.odbcConnectionString(QStringLiteral("master")));
        if (!master.isOpen()) {
            out.result = connectFailure(master, location);
            return out;
        }
        QSqlQuery q(master.db());
        if (Result r = run(q, QStringLiteral("SELECT DB_ID(?)"), {location.database}); !r.ok()) {
            out.result = r;
            return out;
        }
        const bool exists = q.next() && !q.value(0).isNull();
        q.finish();
        if (!exists) {
            QSqlQuery c(master.db());
            if (!c.exec(QStringLiteral("CREATE DATABASE [%1]").arg(location.database))) {
                out.result = sqlFailure(c.lastError(), QStringLiteral("Kunne ikke opprette databasen"));
                return out;
            }
            created = true;
        }
    }

    auto store = std::shared_ptr<SqlStore>(new SqlStore);
    store->m_location = location;
    store->m_databaseId = QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
    store->m_key = crypto::randomBytes(crypto::KeySize);

    Result result;
    {
        Connection conn(location.odbcConnectionString());
        if (!conn.isOpen()) {
            result = connectFailure(conn, location);
        } else {
            QSqlDatabase db = conn.db();
            QSqlQuery q(db);
            if (Result r = run(q, QStringLiteral("SELECT COUNT(*) FROM sys.schemas WHERE name = 'hv'")); !r.ok())
                result = r;
            else if (q.next() && q.value(0).toInt() > 0)
                result = {Error::Io, QStringLiteral("Databasen inneholder allerede et Hvelv. Velg «Åpne» i stedet.")};
            q.finish();

            for (qsizetype i = 0; result.ok() && i < batches.size(); ++i) {
                QSqlQuery b(db);
                if (!b.exec(batches.at(i)))
                    result = sqlFailure(b.lastError(), QStringLiteral("Feil i databaseskjemaet"));
            }
            if (result.ok()) {
                db.transaction();
                const QList<std::pair<QString, QString>> values{
                    {QStringLiteral("SchemaVersion"), QString::number(SchemaVersion)},
                    {QStringLiteral("Kind"), QLatin1String(kind)},
                    {QStringLiteral("DatabaseId"), QString::fromLatin1(store->m_databaseId)},
                    {QStringLiteral("KeyGeneration"), QString::number(store->m_keyGeneration)},
                };
                for (const auto &[name, value] : values)
                    if (result.ok())
                        result = setMeta(db, name, value);
                if (result.ok())
                    result = initKeys(db, *store);
                if (result.ok() && !db.commit())
                    result = sqlFailure(db.lastError());
                if (!result.ok())
                    db.rollback();
            }
        }
    }

    if (!result.ok()) {
        if (created)
            dropDatabase(location);
        out.result = result;
        return out;
    }
    out.store = std::move(store);
    return out;
}

SqlStore::OpenResult SqlStore::open(const SqlLocation &location, const QByteArray &masterPassword)
{
    OpenResult out;
    if (location.odbcConnectionString().isEmpty()) {
        out.result = {Error::Io, QStringLiteral("Fant ingen ODBC-driver for SQL Server. "
                                                "Installer «ODBC Driver 18 for SQL Server» fra Microsoft.")};
        return out;
    }
    Connection conn(location.odbcConnectionString());
    if (!conn.isOpen()) {
        out.result = connectFailure(conn, location);
        return out;
    }
    const QSqlDatabase db = conn.db();

    Meta meta;
    if (Result r = readMeta(db, meta); !r.ok()) {
        out.result = r;
        return out;
    }
    if (meta.kind == QLatin1String(KindShared)) {
        out.result = {Error::UnsupportedVersion,
                      QStringLiteral("Dette er en felles database. Legg den til under «Databaser…» som felles database.")};
        return out;
    }
    const auto key = unwrapKey(meta, masterPassword);
    if (!key) {
        out.result = {Error::WrongPassword, QStringLiteral("Feil hovedpassord.")};
        return out;
    }

    auto store = std::shared_ptr<SqlStore>(new SqlStore);
    store->m_location = location;
    store->m_databaseId = meta.databaseId;
    store->m_key = *key;
    store->m_keyGeneration = meta.keyGeneration;
    ensureSyncProcedures(db);
    if (Result r = upgradeSchema(db, meta, store->m_key, false); !r.ok()) {
        out.result = r;
        return out;
    }
    store->m_token = readChangeToken(db);
    if (Result r = store->loadContent(db, meta.settings, store->m_data, store->m_entryRowVer,
                                      store->m_contactRowVer, out.rejected);
        !r.ok()) {
        out.result = r;
        return out;
    }
    out.store = std::move(store);
    return out;
}

VaultStore::Result SqlStore::loadContent(const QSqlDatabase &db, const QByteArray &settingsPayload, VaultData &data,
                                         QHash<QString, QByteArray> &entryRowVer,
                                         QHash<QString, QByteArray> &contactRowVer, QStringList &rejected) const
{
    const QByteArray &k = m_key;
    const QByteArray &dbId = m_databaseId;

    if (!settingsPayload.isEmpty()) {
        const auto plain = unpackOpen(k, settingsAd(dbId, m_keyGeneration), settingsPayload);
        if (plain)
            data.settings = QJsonDocument::fromJson(*plain).object();
        else
            rejected << QStringLiteral("Innstillinger");
    }

    // Kontakter
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.ListContacts")); !r.ok()) {
            return r;
        }
        while (q.next()) {
            Contact c;
            c.id = q.value(0).toString();
            c.name = q.value(1).toString();
            c.company = q.value(2).toString();
            c.role = q.value(3).toString();
            c.email = q.value(4).toString();
            c.phone = q.value(5).toString();
            const int gen = q.value(6).toInt();
            const QByteArray payload = q.value(7).toByteArray();
            const auto plain = gen == m_keyGeneration ? unpackOpen(k, contactAd(dbId, gen, c), payload) : std::nullopt;
            if (!plain) {
                rejected << QStringLiteral("Kontakt: %1").arg(c.name.isEmpty() ? c.email : c.name);
                continue;
            }
            c.notes = QJsonDocument::fromJson(*plain).object().value(QLatin1String("notes")).toString();
            data.contacts << c;
            contactRowVer.insert(c.id, q.value(8).toByteArray());
        }
    }

    // Koblinger og vedlegg (leses før oppføringene, som de hører til)
    QHash<QString, QStringList> links;
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.ListEntryContacts")); !r.ok()) {
            return r;
        }
        while (q.next())
            links[q.value(0).toString()] << q.value(1).toString();
    }
    QHash<QString, QList<Attachment>> attachments;
    QSet<QString> badAttachments;
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.ListAttachments")); !r.ok()) {
            return r;
        }
        while (q.next()) {
            const QString id = q.value(0).toString();
            const QString entryId = q.value(1).toString();
            const int gen = q.value(2).toInt();
            const auto plain = gen == m_keyGeneration
                ? unpackOpen(k, attachmentAd(dbId, gen, id, entryId), q.value(3).toByteArray())
                : std::nullopt;
            Attachment a = plain ? Attachment::fromJson(QJsonDocument::fromJson(*plain).object()) : Attachment{};
            if (!plain || a.id != id) {
                badAttachments.insert(entryId);
                continue;
            }
            attachments[entryId] << a;
        }
    }

    // Oppføringer
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.ListEntries")); !r.ok()) {
            return r;
        }
        const bool shared = isShared();
        while (q.next()) {
            const QJsonObject cols = entryColumns(q);
            const int gen = q.value(10).toInt();
            const Entry columnsOnly = Entry::fromJson(cols);
            if (shared) {
                // Hemmelighetene hentes ved behov (fetchSecrets), og loggføres da.
                Entry e = columnsOnly;
                e.createdAt = utc(q.value(12));
                e.updatedAt = utc(q.value(13));
                e.contactIds = links.value(e.id);
                data.entries << e;
                entryRowVer.insert(e.id, q.value(14).toByteArray());
                continue;
            }
            const auto plain = gen == m_keyGeneration && q.value(18).toInt() == 2
                ? unpackOpen(k, entryAd(dbId, gen, columnsOnly), q.value(11).toByteArray())
                : std::nullopt;
            if (!plain || badAttachments.contains(columnsOnly.id)) {
                rejected << columnsOnly.title;
                continue;
            }
            Entry e = entryFrom(cols, *plain);
            e.createdAt = utc(q.value(12));
            e.updatedAt = utc(q.value(13));
            e.contactIds = links.value(e.id);
            e.attachments = attachments.value(e.id);
            data.entries << e;
            entryRowVer.insert(e.id, q.value(14).toByteArray());
        }
    }

    return {};
}
VaultStore::Result SqlStore::apply(const ChangeSet &changes)
{
    if (changes.isEmpty())
        return {};
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, m_location);
    QSqlDatabase db = conn.db();
    if (!db.transaction())
        return sqlFailure(db.lastError());

    QHash<QString, QByteArray> entryVers;
    QHash<QString, QByteArray> contactVers;
    const auto fail = [&](const Result &r) {
        db.rollback();
        return r;
    };

    for (const Contact &c : changes.upsertContacts) {
        const QByteArray notes = compact({{"notes", c.notes}});
        QSqlQuery q(db);
        const Result r = run(q,
            QStringLiteral("EXEC hv.SaveContact @ContactId = ?, @Name = ?, @Company = ?, @Role = ?, @Email = ?, "
                           "@Phone = ?, @KeyGeneration = ?, @Payload = ?, @ExpectedRowVer = ?"),
            {c.id, c.name, c.company, c.role, c.email, c.phone, m_keyGeneration,
             pack(crypto::seal(m_key, contactAd(m_databaseId, m_keyGeneration, c), notes)),
             nullable(m_contactRowVer.value(c.id))});
        if (!r.ok())
            return fail(r);
        if (q.next())
            contactVers.insert(c.id, q.value(0).toByteArray());
    }

    // Felles database: en oppføring kan bare lagres når hemmelighetene er hentet, ellers ville
    // lagringen tømme dem.
    if (isShared())
        for (const Entry &e : changes.upsertEntries)
            if (m_entryRowVer.contains(e.id) && !m_secretsLoaded.contains(e.id))
                return fail({Error::Io, QStringLiteral("Oppføringen må åpnes før den kan endres.")});

    for (const Entry &original : changes.upsertEntries) {
        const Entry e = normalized(original);
        const QByteArray secret = compact(entrySecretPart(e));
        const bool isNew = !m_entryRowVer.contains(e.id);
        {
            QSqlQuery q(db);
            const Result r = run(q,
                QStringLiteral("EXEC hv.SaveEntry @EntryId = ?, @EntryType = ?, @Title = ?, @Customer = ?, "
                               "@SystemName = ?, @Environment = ?, @Owner = ?, @ExpiresAt = ?, @ReminderDays = ?, "
                               "@ReminderChannel = ?, @KeyGeneration = ?, @Payload = ?, @CreatedAt = ?, "
                               "@UpdatedAt = ?, @ExpectedRowVer = ?, @Url = ?, @Username = ?, @Tags = ?"),
                {e.id, e.type, e.title, e.customer, e.system, e.environment, e.owner, nullable(e.expiresAt),
                 e.reminderDays, reminderChannelToString(e.reminderChannel), m_keyGeneration,
                 pack(crypto::seal(m_key, entryAd(m_databaseId, m_keyGeneration, e), secret)),
                 (e.createdAt.isValid() ? e.createdAt : QDateTime::currentDateTimeUtc()).toUTC(),
                 (e.updatedAt.isValid() ? e.updatedAt : QDateTime::currentDateTimeUtc()).toUTC(),
                 nullable(m_entryRowVer.value(e.id)), e.url, e.username, tagsJson(e.tags)});
            if (!r.ok())
                return fail(r);
            if (q.next())
                entryVers.insert(e.id, q.value(0).toByteArray());
        }
        if (isShared())
            if (Result r = writeAudit(db, m_memberId, isNew ? QStringLiteral("opprettet") : QStringLiteral("endret"), e.id);
                !r.ok())
                return fail(r);
        {
            QSqlQuery q(db);
            const QString ids = QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(e.contactIds)).toJson(QJsonDocument::Compact));
            if (Result r = run(q, QStringLiteral("EXEC hv.SetEntryContacts @EntryId = ?, @ContactIds = ?"), {e.id, ids}); !r.ok())
                return fail(r);
        }
        // Vedlegg endres ikke, så det holder å legge til nye og fjerne de som er borte.
        QSet<QString> before;
        if (const Entry *old = m_data.entry(e.id))
            for (const auto &a : old->attachments)
                before.insert(a.id);
        QSet<QString> after;
        for (const auto &a : e.attachments) {
            after.insert(a.id);
            if (before.contains(a.id))
                continue;
            QSqlQuery q(db);
            const QByteArray plain = compact(a.toJson(true));
            const Result r = run(q,
                QStringLiteral("EXEC hv.AddAttachment @AttachmentId = ?, @EntryId = ?, @KeyGeneration = ?, @Payload = ?"),
                {a.id, e.id, m_keyGeneration,
                 pack(crypto::seal(m_key, attachmentAd(m_databaseId, m_keyGeneration, a.id, e.id), plain))});
            if (!r.ok())
                return fail(r);
        }
        for (const auto &id : std::as_const(before)) {
            if (after.contains(id))
                continue;
            QSqlQuery q(db);
            if (Result r = run(q, QStringLiteral("EXEC hv.DeleteAttachment @AttachmentId = ?"), {id}); !r.ok())
                return fail(r);
        }
    }

    for (const QString &id : changes.deleteEntryIds) {
        QSqlQuery q(db);
        const QByteArray ver = entryVers.contains(id) ? entryVers.value(id) : m_entryRowVer.value(id);
        if (Result r = run(q, QStringLiteral("EXEC hv.DeleteEntry @EntryId = ?, @ExpectedRowVer = ?"), {id, nullable(ver)}); !r.ok())
            return fail(r);
        if (isShared())
            if (Result r = writeAudit(db, m_memberId, QStringLiteral("slettet"), id); !r.ok())
                return fail(r);
    }

    for (const QString &id : changes.deleteContactIds) {
        QSqlQuery q(db);
        const QByteArray ver = contactVers.contains(id) ? contactVers.value(id) : m_contactRowVer.value(id);
        if (Result r = run(q, QStringLiteral("EXEC hv.DeleteContact @ContactId = ?, @ExpectedRowVer = ?"), {id, nullable(ver)}); !r.ok())
            return fail(r);
    }

    if (changes.settings) {
        const QByteArray payload = pack(crypto::seal(m_key, settingsAd(m_databaseId, m_keyGeneration), compact(*changes.settings)));
        if (Result r = setMeta(db, QStringLiteral("Settings"), QString::fromLatin1(payload.toBase64())); !r.ok())
            return fail(r);
    }

    if (!db.commit())
        return fail(sqlFailure(db.lastError()));

    // Lagret: oppdater kopien i minnet og radversjonene.
    ++m_applyCount;
    ChangeSet stored = changes;
    for (auto &e : stored.upsertEntries)
        e = normalized(e);
    stored.applyTo(m_data);
    for (auto it = entryVers.constBegin(); it != entryVers.constEnd(); ++it)
        m_entryRowVer.insert(it.key(), it.value());
    for (auto it = contactVers.constBegin(); it != contactVers.constEnd(); ++it)
        m_contactRowVer.insert(it.key(), it.value());
    for (const auto &id : changes.deleteEntryIds) {
        m_entryRowVer.remove(id);
        m_secretsLoaded.remove(id);
    }
    for (const auto &id : changes.deleteContactIds)
        m_contactRowVer.remove(id);
    // Det vi nettopp lagret, har vi hele innholdet til.
    for (const auto &e : changes.upsertEntries)
        m_secretsLoaded.insert(e.id);
    return {};
}

VaultStore::Result SqlStore::changePassword(const QByteArray &current, const QByteArray &next)
{
    if (isShared())
        return {Error::UnsupportedVersion, QStringLiteral("En felles database har ikke eget passord.")};
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, m_location);
    QSqlDatabase db = conn.db();
    Meta meta;
    if (Result r = readMeta(db, meta); !r.ok())
        return r;
    auto key = unwrapKey(meta, current);
    if (!key || *key != m_key)
        return {Error::WrongPassword, QStringLiteral("Feil hovedpassord.")};
    crypto::wipe(*key);

    if (!db.transaction())
        return sqlFailure(db.lastError());
    if (Result r = writeKeyMeta(db, m_databaseId, m_key, next, crypto::KdfParams{}); !r.ok()) {
        db.rollback();
        return r;
    }
    if (!db.commit()) {
        const Result r = sqlFailure(db.lastError());
        db.rollback();
        return r;
    }
    return {};
}

// ---- Felles database --------------------------------------------------------------------------

namespace {

// Databasenøkkelen forseglet til et medlem er bundet til database, generasjon, medlem og nøkkel.
QByteArray memberKeyAd(const QByteArray &dbId, int gen, const QString &memberId, const QByteArray &publicKey)
{
    return adPrefix("hvelv-member-key-v1", dbId, gen) + memberId.toUtf8() + '\n' + publicKey;
}

// MAC med databasenøkkelen: bekrefter at et godkjent medlem har godtatt akkurat denne nøkkelen.
QByteArray memberAttestation(const QByteArray &dbKey, const QByteArray &dbId, const QString &memberId,
                             const QString &login, const QByteArray &publicKey)
{
    return crypto::keyedHash(dbKey, QByteArray("hvelv-member-v1\n") + dbId + '\n' + memberId.toUtf8() + '\n'
                                        + login.toUtf8() + '\n' + publicKey);
}

struct MemberRow
{
    Member member;
    QByteArray wrappedKey;
    int keyGeneration = 0;
    QByteArray attestation;
};

Result readMembers(const QSqlDatabase &db, QList<MemberRow> &rows)
{
    QSqlQuery q(db);
    if (Result r = run(q, QStringLiteral("EXEC hv.ListMembers")); !r.ok())
        return r;
    while (q.next()) {
        MemberRow row;
        row.member.id = q.value(0).toString();
        row.member.login = q.value(1).toString();
        row.member.displayName = q.value(2).toString();
        row.member.publicKey = q.value(3).toByteArray();
        row.wrappedKey = q.value(4).toByteArray();
        row.keyGeneration = q.value(5).toInt();
        row.attestation = q.value(6).toByteArray();
        row.member.registeredAt = utc(q.value(7));
        row.member.approvedBy = q.value(8).toString();
        row.member.approved = !row.wrappedKey.isEmpty();
        row.member.active = q.value(10).toBool();
        rows << row;
    }
    return {};
}

SharedIdentity newIdentity()
{
    const crypto::KeyPair kp = crypto::generateKeyPair();
    return {QUuid::createUuid().toString(QUuid::WithoutBraces), kp.secretKey, kp.publicKey};
}

QString displayNameOr(const QString &name)
{
    const QString n = name.trimmed();
    return n.isEmpty() ? qEnvironmentVariable("USERNAME", QStringLiteral("Ukjent")) : n.left(200);
}

} // namespace

bool SharedIdentity::isValid() const
{
    return !memberId.isEmpty() && secretKey.size() == crypto::KeySize && publicKey.size() == crypto::PublicKeySize
           && crypto::equalConstantTime(crypto::publicKeyOf(secretKey), publicKey);
}

QString Member::fingerprint() const
{
    return publicKey.size() == crypto::PublicKeySize ? crypto::fingerprint(publicKey) : QString();
}

SqlStore::OpenResult SqlStore::createShared(const SqlLocation &location, const QString &displayName,
                                            SharedIdentity &identity)
{
    const SharedIdentity id = newIdentity();
    const QString name = displayNameOr(displayName);
    OpenResult out = createDatabase(
        location, KindShared,
        {QStringLiteral(":/sql/v1.sql"), QStringLiteral(":/sql/sync.sql"), QStringLiteral(":/sql/shared.sql"),
         QStringLiteral(":/sql/v2.sql"), QStringLiteral(":/sql/shared_v2.sql"), QStringLiteral(":/sql/v3.sql"),
         QStringLiteral(":/sql/shared_v3.sql")},
        [&](QSqlDatabase &db, SqlStore &store) -> Result {
            // Første medlem: registreres og godkjennes av seg selv i samme transaksjon.
            QSqlQuery reg(db);
            if (Result r = run(reg, QStringLiteral("EXEC hv.RegisterMember @MemberId = ?, @DisplayName = ?, @PublicKey = ?"),
                               {id.memberId, name, id.publicKey});
                !r.ok())
                return r;
            QSqlQuery login(db);
            if (Result r = run(login, QStringLiteral("SELECT SUSER_SNAME()")); !r.ok() || !login.next())
                return r.ok() ? Result{Error::Io, QStringLiteral("Fant ikke påloggingen.")} : r;
            const QString me = login.value(0).toString();
            login.finish();
            const QByteArray wrapped = crypto::sealTo(
                id.publicKey, memberKeyAd(store.m_databaseId, store.m_keyGeneration, id.memberId, id.publicKey), store.m_key);
            QSqlQuery upd(db);
            return run(upd,
                       QStringLiteral("UPDATE hv.Members SET WrappedKey = ?, KeyGeneration = ?, Attestation = ?, "
                                      "ApprovedBy = SUSER_SNAME(), ApprovedAt = SYSUTCDATETIME() WHERE MemberId = ?"),
                       {wrapped, store.m_keyGeneration,
                        memberAttestation(store.m_key, store.m_databaseId, id.memberId, me, id.publicKey), id.memberId});
        });
    if (!out.result.ok())
        return out;
    out.store->m_memberId = id.memberId;
    if (Result r = out.store->refreshMembers(); !r.ok()) {
        out.result = r;
        out.store.reset();
        return out;
    }
    identity = id;
    return out;
}

VaultStore::Result SqlStore::registerMember(const SqlLocation &location, const QString &displayName,
                                            SharedIdentity &identity)
{
    if (location.odbcConnectionString().isEmpty())
        return {Error::Io, QStringLiteral("Fant ingen ODBC-driver for SQL Server. "
                                          "Installer «ODBC Driver 18 for SQL Server» fra Microsoft.")};
    Connection conn(location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, location);
    Meta meta;
    if (Result r = readMeta(conn.db(), meta); !r.ok())
        return r;
    if (meta.kind != QLatin1String(KindShared))
        return {Error::UnsupportedVersion, QStringLiteral("Databasen er ikke en felles database.")};
    const SharedIdentity id = newIdentity();
    QSqlQuery q(conn.db());
    if (Result r = run(q, QStringLiteral("EXEC hv.RegisterMember @MemberId = ?, @DisplayName = ?, @PublicKey = ?"),
                       {id.memberId, displayNameOr(displayName), id.publicKey});
        !r.ok())
        return r;
    identity = id;
    return {};
}

SqlStore::OpenResult SqlStore::openShared(const SqlLocation &location, const SharedIdentity &identity)
{
    OpenResult out;
    if (!identity.isValid()) {
        out.result = {Error::BadFormat, QStringLiteral("Nøkkelen til den felles databasen er ugyldig.")};
        return out;
    }
    if (location.odbcConnectionString().isEmpty()) {
        out.result = {Error::Io, QStringLiteral("Fant ingen ODBC-driver for SQL Server. "
                                                "Installer «ODBC Driver 18 for SQL Server» fra Microsoft.")};
        return out;
    }
    Connection conn(location.odbcConnectionString());
    if (!conn.isOpen()) {
        out.result = connectFailure(conn, location);
        return out;
    }
    const QSqlDatabase db = conn.db();
    Meta meta;
    if (Result r = readMeta(db, meta); !r.ok()) {
        out.result = r;
        return out;
    }
    if (meta.kind != QLatin1String(KindShared)) {
        out.result = {Error::UnsupportedVersion, QStringLiteral("Databasen er ikke en felles database.")};
        return out;
    }

    QList<MemberRow> rows;
    if (Result r = readMembers(db, rows); !r.ok()) {
        out.result = r;
        return out;
    }
    const MemberRow *me = nullptr;
    for (const auto &row : std::as_const(rows))
        if (row.member.id == identity.memberId)
            me = &row;
    if (!me || !me->member.active) {
        out.result = {Error::WrongPassword, QStringLiteral("Du er ikke (lenger) medlem av denne databasen.")};
        return out;
    }
    if (!crypto::equalConstantTime(me->member.publicKey, identity.publicKey)) {
        out.result = {Error::Corrupt, QStringLiteral("Nøkkelen din er endret i databasen. Kontakt et annet medlem.")};
        return out;
    }
    if (!me->member.approved) {
        out.result = {Error::NotApproved,
                      QStringLiteral("Venter på godkjenning. Be et medlem godkjenne deg, og sammenlign fingeravtrykket %1.")
                          .arg(crypto::fingerprint(identity.publicKey))};
        return out;
    }
    if (me->keyGeneration != meta.keyGeneration) {
        out.result = {Error::NotApproved, QStringLiteral("Databasenøkkelen er byttet. Be et medlem godkjenne deg på nytt.")};
        return out;
    }
    auto key = crypto::openSealed(identity.secretKey,
                                  memberKeyAd(meta.databaseId, meta.keyGeneration, identity.memberId, identity.publicKey),
                                  me->wrappedKey);
    if (!key || key->size() != crypto::KeySize) {
        out.result = {Error::Corrupt, QStringLiteral("Kunne ikke låse opp databasenøkkelen. Den kan være endret utenom Hvelv.")};
        return out;
    }

    auto store = std::shared_ptr<SqlStore>(new SqlStore);
    store->m_location = location;
    store->m_databaseId = meta.databaseId;
    store->m_key = *key;
    crypto::wipe(*key);
    store->m_keyGeneration = meta.keyGeneration;
    store->m_memberId = identity.memberId;
    for (const auto &row : std::as_const(rows))
        store->m_members << row.member;
    ensureSyncProcedures(db);
    if (Result r = upgradeSchema(db, meta, store->m_key, true); !r.ok()) {
        out.result = r;
        return out;
    }
    store->m_token = readChangeToken(db);
    if (Result r = store->loadContent(db, meta.settings, store->m_data, store->m_entryRowVer,
                                      store->m_contactRowVer, out.rejected);
        !r.ok()) {
        out.result = r;
        return out;
    }
    writeAudit(db, identity.memberId, QStringLiteral("koblet til")); // feil her stopper ikke åpningen
    out.store = std::move(store);
    return out;
}

VaultStore::Result SqlStore::refreshMembers()
{
    if (!isShared())
        return {};
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, m_location);
    QList<MemberRow> rows;
    if (Result r = readMembers(conn.db(), rows); !r.ok())
        return r;
    m_members.clear();
    for (const auto &row : std::as_const(rows))
        m_members << row.member;
    return {};
}

VaultStore::Result SqlStore::approveMember(const QString &memberId, const QByteArray &publicKey)
{
    if (!isShared())
        return {Error::UnsupportedVersion, QStringLiteral("Databasen er ikke en felles database.")};
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, m_location);
    const QSqlDatabase db = conn.db();
    QList<MemberRow> rows;
    if (Result r = readMembers(db, rows); !r.ok())
        return r;
    const MemberRow *target = nullptr;
    for (const auto &row : std::as_const(rows))
        if (row.member.id == memberId)
            target = &row;
    if (!target || !target->member.active)
        return {Error::Conflict, QStringLiteral("Medlemmet finnes ikke lenger.")};
    if (target->member.approved)
        return {Error::Conflict, QStringLiteral("Medlemmet er allerede godkjent.")};
    if (publicKey.size() != crypto::PublicKeySize || !crypto::equalConstantTime(target->member.publicKey, publicKey))
        return {Error::Conflict, QStringLiteral("Nøkkelen til medlemmet er endret siden du så fingeravtrykket. "
                                                "Sammenlign på nytt før du godkjenner.")};

    const QByteArray wrapped =
        crypto::sealTo(publicKey, memberKeyAd(m_databaseId, m_keyGeneration, memberId, publicKey), m_key);
    QSqlQuery q(db);
    if (Result r = run(q,
                       QStringLiteral("EXEC hv.ApproveMember @MemberId = ?, @WrappedKey = ?, @KeyGeneration = ?, "
                                      "@Attestation = ?, @ApproverMemberId = ?"),
                       {memberId, wrapped, m_keyGeneration,
                        memberAttestation(m_key, m_databaseId, memberId, target->member.login, publicKey), m_memberId});
        !r.ok())
        return r;
    q.finish();
    return refreshMembers();
}

// ---- Synk -------------------------------------------------------------------------------------

SqlStore::Snapshot SqlStore::fetchChanges(const QByteArray &knownToken) const
{
    Snapshot s;
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen()) {
        s.result = connectFailure(conn, m_location);
        return s;
    }
    const QSqlDatabase db = conn.db();

    if (isShared()) {
        QList<MemberRow> rows;
        if (Result r = readMembers(db, rows); !r.ok()) {
            s.result = r;
            return s;
        }
        QList<Member> members;
        for (const auto &row : std::as_const(rows)) {
            members << row.member;
            // Fjernet, eller nøkkelen er byttet (avgang, steg 2e): ikke hent mer.
            if (row.member.id == m_memberId && (!row.member.active || row.keyGeneration != m_keyGeneration)) {
                s.result = {Error::NotApproved, QStringLiteral("Tilgangen din til databasen er endret. Lås opp på nytt.")};
                return s;
            }
        }
        s.members = members;
    }

    s.token = readChangeToken(db);
    if (!s.token.isEmpty() && s.token == knownToken)
        return s; // ingenting nytt

    Meta meta;
    if (Result r = readMeta(db, meta); !r.ok()) {
        s.result = r;
        return s;
    }
    if (meta.keyGeneration != m_keyGeneration || meta.databaseId != m_databaseId) {
        s.result = {Error::NotApproved, QStringLiteral("Databasenøkkelen er byttet. Lås opp på nytt.")};
        return s;
    }
    if (Result r = loadContent(db, meta.settings, s.data, s.entryRowVer, s.contactRowVer, s.rejected); !r.ok()) {
        s.result = r;
        return s;
    }
    s.changed = true;
    return s;
}

namespace {

bool sameMembers(const QList<Member> &a, const QList<Member> &b)
{
    if (a.size() != b.size())
        return false;
    for (qsizetype i = 0; i < a.size(); ++i)
        if (a[i].id != b[i].id || a[i].approved != b[i].approved || a[i].active != b[i].active
            || a[i].publicKey != b[i].publicKey || a[i].displayName != b[i].displayName)
            return false;
    return true;
}

bool sameData(const VaultData &a, const VaultData &b)
{
    return a.toJson() == b.toJson();
}

} // namespace

SqlStore::Adopted SqlStore::adopt(Snapshot &&s, quint64 basedOn)
{
    Adopted out;
    if (!s.result.ok())
        return out;
    if (s.members && !sameMembers(*s.members, m_members)) {
        m_members = *s.members;
        out.members = true;
    }
    // Lagret herfra mens vi hentet: det hentede kan være eldre enn det vi har. Neste runde
    // henter på nytt, siden token ikke oppdateres.
    if (!s.changed || basedOn != m_applyCount)
        return out;
    if (isShared()) {
        // Hentede hemmeligheter beholdes for oppføringer som ikke er endret siden.
        QSet<QString> keep;
        for (Entry &e : s.data.entries) {
            const Entry *old = m_data.entry(e.id);
            if (!old || !m_secretsLoaded.contains(e.id) || s.entryRowVer.value(e.id) != m_entryRowVer.value(e.id))
                continue;
            const QStringList contacts = e.contactIds;
            e = *old;
            e.contactIds = contacts;
            keep.insert(e.id);
        }
        m_secretsLoaded = keep;
    }
    out.data = !sameData(s.data, m_data);
    m_data = std::move(s.data);
    m_entryRowVer = std::move(s.entryRowVer);
    m_contactRowVer = std::move(s.contactRowVer);
    m_token = s.token;
    return out;
}

// ---- Hemmeligheter ved behov og revisjonslogg ------------------------------------------------

bool SqlStore::hasSecrets(const QString &entryId) const
{
    return !isShared() || m_secretsLoaded.contains(entryId);
}

SqlStore::SecretFetch SqlStore::fetchSecrets(const QString &entryId, const QString &action, const QString &detail) const
{
    SecretFetch f;
    if (!isShared()) {
        f.result = {Error::UnsupportedVersion, QStringLiteral("Bare felles databaser henter hemmeligheter ved behov.")};
        return f;
    }
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen()) {
        f.result = connectFailure(conn, m_location);
        return f;
    }
    return fetchSecretsWith(conn.db(), entryId, action, detail);
}

SqlStore::SecretFetch SqlStore::fetchSecretsWith(const QSqlDatabase &db, const QString &entryId, const QString &action,
                                                 const QString &detail) const
{
    SecretFetch f;
    QSqlQuery q(db);
    if (Result r = run(q, QStringLiteral("EXEC hv.GetEntrySecrets @MemberId = ?, @Action = ?, @EntryId = ?, @Detail = ?"),
                       {m_memberId, action, nullText(entryId), nullText(detail.left(200))});
        !r.ok()) {
        f.result = r;
        return f;
    }
    struct Row
    {
        QJsonObject cols;
        int gen = 0;
        int payloadVersion = 0;
        QByteArray payload;
        QDateTime createdAt;
        QDateTime updatedAt;
        QByteArray rowVer;
    };
    QList<Row> rows;
    while (q.next())
        rows << Row{entryColumns(q), q.value(10).toInt(), q.value(18).toInt(), q.value(11).toByteArray(),
                    utc(q.value(12)), utc(q.value(13)), q.value(14).toByteArray()};
    QHash<QString, QList<Attachment>> attachments;
    QSet<QString> badAttachments;
    if (q.nextResult()) {
        while (q.next()) {
            const QString id = q.value(0).toString();
            const QString owner = q.value(1).toString();
            const int gen = q.value(2).toInt();
            const auto plain = gen == m_keyGeneration
                ? unpackOpen(m_key, attachmentAd(m_databaseId, gen, id, owner), q.value(3).toByteArray())
                : std::nullopt;
            Attachment a = plain ? Attachment::fromJson(QJsonDocument::fromJson(*plain).object()) : Attachment{};
            if (!plain || a.id != id) {
                badAttachments.insert(owner);
                continue;
            }
            attachments[owner] << a;
        }
    }
    for (const Row &row : std::as_const(rows)) {
        const Entry columnsOnly = Entry::fromJson(row.cols);
        const auto plain = row.gen == m_keyGeneration && row.payloadVersion == 2
            ? unpackOpen(m_key, entryAd(m_databaseId, row.gen, columnsOnly), row.payload)
            : std::nullopt;
        if (!plain || badAttachments.contains(columnsOnly.id)) {
            f.rejected << columnsOnly.title;
            continue;
        }
        Entry e = entryFrom(row.cols, *plain);
        e.createdAt = row.createdAt;
        e.updatedAt = row.updatedAt;
        e.attachments = attachments.value(e.id);
        f.entries << e;
        f.rowVer.insert(e.id, row.rowVer);
    }
    return f;
}

QStringList SqlStore::adoptSecrets(SecretFetch &&fetched)
{
    QStringList ids;
    if (!fetched.result.ok())
        return ids;
    for (Entry &e : fetched.entries) {
        auto it = std::find_if(m_data.entries.begin(), m_data.entries.end(), [&](const Entry &x) { return x.id == e.id; });
        if (it == m_data.entries.end())
            continue; // ny siden listen ble hentet: kommer med neste synk
        e.contactIds = it->contactIds; // koblingene følger ikke med hentingen
        *it = std::move(e);
        m_entryRowVer.insert(it->id, fetched.rowVer.value(it->id));
        m_secretsLoaded.insert(it->id);
        ids << it->id;
    }
    return ids;
}

VaultStore::Result SqlStore::logEvent(const QString &action, const QString &entryId, const QString &detail) const
{
    if (!isShared())
        return {};
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, m_location);
    return writeAudit(conn.db(), m_memberId, action, entryId, detail);
}

QList<SqlStore::AuditRow> SqlStore::auditLog(const QString &entryId, int limit, Result *error) const
{
    QList<AuditRow> out;
    Result r;
    if (!isShared()) {
        r = {Error::UnsupportedVersion, QStringLiteral("Bare felles databaser har revisjonslogg.")};
    } else {
        Connection conn(m_location.odbcConnectionString());
        if (!conn.isOpen()) {
            r = connectFailure(conn, m_location);
        } else {
            QSqlQuery q(conn.db());
            r = run(q, QStringLiteral("EXEC hv.ListAuditLog @EntryId = ?, @Top = ?"),
                    {nullText(entryId), qBound(1, limit, 5000)});
            while (r.ok() && q.next())
                out << AuditRow{utc(q.value(0)), q.value(1).toString(), q.value(2).toString(), q.value(3).toString(),
                                q.value(4).toString(), q.value(5).toString(), q.value(6).toString(), q.value(7).toString()};
        }
    }
    if (error)
        *error = r;
    return out;
}

// ---- Avgang ----------------------------------------------------------------------------------

SqlStore::Rotation SqlStore::removeMemberAndRotate(const QString &memberId) const
{
    Rotation out;
    if (!isShared()) {
        out.result = {Error::UnsupportedVersion, QStringLiteral("Bare felles databaser har medlemmer.")};
        return out;
    }
    if (memberId == m_memberId) {
        out.result = {Error::Conflict, QStringLiteral("Du kan ikke fjerne deg selv.")};
        return out;
    }
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen()) {
        out.result = connectFailure(conn, m_location);
        return out;
    }
    QSqlDatabase db = conn.db();
    if (!db.transaction()) {
        out.result = sqlFailure(db.lastError());
        return out;
    }
    const auto fail = [&](const Result &r) {
        db.rollback();
        out.result = r;
        return out;
    };

    // Lås og sjekk at nøkkelen ikke er byttet av noen andre i mellomtiden.
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.BeginKeyRotation @MemberId = ?, @KeyGeneration = ?"),
                           {m_memberId, m_keyGeneration});
            !r.ok())
            return fail(r);
    }
    QList<MemberRow> rows;
    if (Result r = readMembers(db, rows); !r.ok())
        return fail(r);
    const MemberRow *target = nullptr;
    for (const auto &row : std::as_const(rows))
        if (row.member.id == memberId)
            target = &row;
    if (!target || !target->member.active)
        return fail({Error::Conflict, QStringLiteral("Medlemmet er allerede fjernet.")});
    if (!target->member.approved)
        return fail({Error::Conflict, QStringLiteral("Medlemmet venter på godkjenning og kan avvises uten nøkkelbytte.")});

    // Les alt med den gamle nøkkelen (logges som «nøkkelbytte»). Det som ikke kan leses, ville gått tapt.
    SecretFetch all = fetchSecretsWith(db, {}, QStringLiteral("nøkkelbytte"), memberId);
    if (!all.result.ok())
        return fail(all.result);
    Meta meta;
    if (Result r = readMeta(db, meta); !r.ok())
        return fail(r);
    VaultData rest;
    QHash<QString, QByteArray> entryVers, contactVers;
    QStringList rejected = all.rejected;
    if (Result r = loadContent(db, meta.settings, rest, entryVers, contactVers, rejected); !r.ok())
        return fail(r);
    if (!rejected.isEmpty())
        return fail({Error::Corrupt,
                     QStringLiteral("%1 kan ikke leses (endret utenom Hvelv) og ville gått tapt ved nøkkelbyttet: %2. "
                                    "Slett dem først.")
                         .arg(rejected.size() == 1 ? QStringLiteral("1 oppføring")
                                                   : QStringLiteral("%1 oppføringer").arg(rejected.size()),
                              rejected.join(QStringLiteral(", ")))});

    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.RemoveMember @MemberId = ?, @RemoverMemberId = ?"), {memberId, m_memberId});
            !r.ok())
            return fail(r);
    }

    const QByteArray key = crypto::randomBytes(crypto::KeySize);
    const int gen = m_keyGeneration + 1;
    for (const Entry &e : std::as_const(all.entries)) {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.RekeyEntry @EntryId = ?, @KeyGeneration = ?, @Payload = ?"),
                           {e.id, gen, pack(crypto::seal(key, entryAd(m_databaseId, gen, e), compact(entrySecretPart(e))))});
            !r.ok())
            return fail(r);
        for (const Attachment &a : e.attachments) {
            QSqlQuery qa(db);
            if (Result r = run(qa, QStringLiteral("EXEC hv.RekeyAttachment @AttachmentId = ?, @KeyGeneration = ?, @Payload = ?"),
                               {a.id, gen, pack(crypto::seal(key, attachmentAd(m_databaseId, gen, a.id, e.id), compact(a.toJson(true))))});
                !r.ok())
                return fail(r);
        }
    }
    for (const Contact &c : std::as_const(rest.contacts)) {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.RekeyContact @ContactId = ?, @KeyGeneration = ?, @Payload = ?"),
                           {c.id, gen, pack(crypto::seal(key, contactAd(m_databaseId, gen, c), compact({{"notes", c.notes}})))});
            !r.ok())
            return fail(r);
    }
    if (!meta.settings.isEmpty()) {
        const QByteArray payload = pack(crypto::seal(key, settingsAd(m_databaseId, gen), compact(rest.settings)));
        if (Result r = setMeta(db, QStringLiteral("Settings"), QString::fromLatin1(payload.toBase64())); !r.ok())
            return fail(r);
    }
    for (const auto &row : std::as_const(rows)) {
        if (row.member.id == memberId || !row.member.active || !row.member.approved)
            continue; // fjernet, eller venter (godkjennes senere med den nye nøkkelen)
        QSqlQuery q(db);
        const QByteArray wrapped =
            crypto::sealTo(row.member.publicKey, memberKeyAd(m_databaseId, gen, row.member.id, row.member.publicKey), key);
        if (Result r = run(q, QStringLiteral("EXEC hv.SetMemberKey @MemberId = ?, @WrappedKey = ?, @KeyGeneration = ?, @Attestation = ?"),
                           {row.member.id, wrapped, gen,
                            memberAttestation(key, m_databaseId, row.member.id, row.member.login, row.member.publicKey)});
            !r.ok())
            return fail(r);
    }
    {
        QSqlQuery q(db);
        if (Result r = run(q, QStringLiteral("EXEC hv.FinishKeyRotation @MemberId = ?, @KeyGeneration = ?, @Detail = ?"),
                           {m_memberId, gen, memberId});
            !r.ok())
            return fail(r);
    }
    if (!db.commit())
        return fail(sqlFailure(db.lastError()));
    out.key = key;
    out.keyGeneration = gen;
    return out;
}

void SqlStore::adoptRotation(Rotation &&rotation)
{
    if (!rotation.result.ok() || rotation.key.size() != crypto::KeySize)
        return;
    crypto::wipe(m_key);
    m_key = rotation.key;
    crypto::wipe(rotation.key);
    m_keyGeneration = rotation.keyGeneration;
    // Alle rader har ny radversjon og nytt chiffer: hent alt på nytt ved neste synk.
    m_secretsLoaded.clear();
    m_token.clear();
    ++m_applyCount;
}

VaultStore::Result SqlStore::rejectMember(const QString &memberId)
{
    if (!isShared())
        return {Error::UnsupportedVersion, QStringLiteral("Bare felles databaser har medlemmer.")};
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return connectFailure(conn, m_location);
    QSqlQuery q(conn.db());
    if (Result r = run(q, QStringLiteral("EXEC hv.RemoveMember @MemberId = ?, @RemoverMemberId = ?"), {memberId, m_memberId});
        !r.ok())
        return r;
    q.finish();
    return refreshMembers();
}

QList<SqlStore::AccessItem> SqlStore::memberAccess(const QString &memberId, Result *error) const
{
    QList<AccessItem> out;
    Result r;
    QHash<QString, AccessItem> byEntry;
    QHash<QString, QDateTime> renewedAt;
    QDateTime bulkAt;
    QStringList bulkActions;
    if (!isShared()) {
        r = {Error::UnsupportedVersion, QStringLiteral("Bare felles databaser har revisjonslogg.")};
    } else {
        Connection conn(m_location.odbcConnectionString());
        if (!conn.isOpen()) {
            r = connectFailure(conn, m_location);
        } else {
            QSqlQuery q(conn.db());
            r = run(q, QStringLiteral("EXEC hv.ListMemberAccess @MemberId = ?"), {memberId});
            while (r.ok() && q.next()) {
                const QString entryId = q.value(0).toString();
                const QString action = q.value(1).toString();
                const QDateTime at = utc(q.value(2));
                if (action == QLatin1String("fornyet")) {
                    if (!renewedAt.contains(entryId) || renewedAt.value(entryId) < at)
                        renewedAt.insert(entryId, at);
                } else if (entryId.isEmpty()) {
                    if (!bulkAt.isValid() || bulkAt < at)
                        bulkAt = at;
                    if (!bulkActions.contains(action))
                        bulkActions << action;
                } else {
                    AccessItem &item = byEntry[entryId];
                    item.entryId = entryId;
                    if (!item.lastAccess.isValid() || item.lastAccess < at)
                        item.lastAccess = at;
                    if (!item.actions.contains(action))
                        item.actions << action;
                }
            }
        }
    }
    if (error)
        *error = r;
    if (!r.ok())
        return out;
    for (const Entry &e : m_data.entries) {
        const bool direct = byEntry.contains(e.id);
        if (!direct && !bulkAt.isValid())
            continue;
        AccessItem item = direct ? byEntry.value(e.id) : AccessItem{e.id, {}, {}, true, false};
        if (bulkAt.isValid() && (!item.lastAccess.isValid() || item.lastAccess < bulkAt)) {
            item.lastAccess = bulkAt;
            for (const auto &a : std::as_const(bulkActions))
                if (!item.actions.contains(a))
                    item.actions << a;
        }
        item.renewed = renewedAt.contains(e.id) && renewedAt.value(e.id) >= item.lastAccess;
        out << item;
    }
    return out;
}

SqlStore::EntryChange SqlStore::entryChange(const QString &entryId) const
{
    EntryChange c;
    Connection conn(m_location.odbcConnectionString());
    if (!conn.isOpen())
        return c;
    QSqlQuery q(conn.db());
    if (!run(q, QStringLiteral("EXEC hv.EntryInfo @EntryId = ?"), {entryId}).ok() || !q.next())
        return c;
    c.found = true;
    c.updatedBy = q.value(0).toString();
    c.updatedAt = utc(q.value(1));
    c.deleted = q.value(2).toBool();
    return c;
}

} // namespace hvelv