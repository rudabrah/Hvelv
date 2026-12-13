-- Hvelv databaseskjema, versjon 2 (fase 2d-3). Kjøres etter v1.sql og sync.sql, både i nye
-- databaser og når en eksisterende versjon 1-database oppgraderes (da i én transaksjon, sammen
-- med at appen flytter URL, brukernavn og tagger ut av det krypterte innholdet).
--
-- Endringer:
--  * URL, brukernavn og tagger får egne klartekstkolonner (Tags er en JSON-liste).
--  * PayloadVersion: 2 = det krypterte innholdet er bundet til de nye kolonnene (AD hvelv-entry-v2).
--  * I en felles database gir ListEntries og ListAttachments ikke ut krypterte hemmeligheter.
--    De hentes med hv.GetEntrySecrets (shared_v2.sql), som logger hentingen i samme operasjon.
--
-- Batcher skilles med GO på egen linje.

ALTER TABLE hv.Entries ADD
    Url            nvarchar(max) NOT NULL CONSTRAINT DF_Entries_Url DEFAULT N'',
    Username       nvarchar(max) NOT NULL CONSTRAINT DF_Entries_Username DEFAULT N'',
    Tags           nvarchar(max) NOT NULL CONSTRAINT DF_Entries_Tags DEFAULT N'[]',
    PayloadVersion int           NOT NULL CONSTRAINT DF_Entries_PayloadVersion DEFAULT 1;
GO

-- 1 hvis dette er en felles database.
CREATE OR ALTER FUNCTION hv.IsShared()
RETURNS bit
AS
BEGIN
    RETURN CASE WHEN EXISTS (SELECT 1 FROM hv.Meta WHERE Name = N'Kind' AND Value = N'shared') THEN 1 ELSE 0 END;
END
GO

CREATE OR ALTER PROCEDURE hv.ListEntries
AS
    SET NOCOUNT ON;
    DECLARE @Shared bit = hv.IsShared();
    SELECT EntryId, EntryType, Title, Customer, SystemName, Environment, Owner, ExpiresAt,
           ReminderDays, ReminderChannel, KeyGeneration,
           CASE WHEN @Shared = 1 THEN NULL ELSE Payload END AS Payload,
           CreatedAt, UpdatedAt, RowVer, Url, Username, Tags, PayloadVersion
    FROM hv.Entries
    WHERE IsDeleted = 0;
GO

CREATE OR ALTER PROCEDURE hv.ListAttachments
AS
    SET NOCOUNT ON;
    -- Felles database: vedlegg følger med hv.GetEntrySecrets.
    SELECT a.AttachmentId, a.EntryId, a.KeyGeneration, a.Payload
    FROM hv.Attachments a
    JOIN hv.Entries e ON e.EntryId = a.EntryId AND e.IsDeleted = 0
    WHERE hv.IsShared() = 0
    ORDER BY a.CreatedAt, a.AttachmentId;
GO

CREATE OR ALTER PROCEDURE hv.SaveEntry
    @EntryId nvarchar(64), @EntryType nvarchar(32), @Title nvarchar(max), @Customer nvarchar(max),
    @SystemName nvarchar(max), @Environment nvarchar(max), @Owner nvarchar(max), @ExpiresAt date,
    @ReminderDays int, @ReminderChannel nvarchar(10), @KeyGeneration int, @Payload varbinary(max),
    @CreatedAt datetime2(3), @UpdatedAt datetime2(3), @ExpectedRowVer binary(8),
    @Url nvarchar(max), @Username nvarchar(max), @Tags nvarchar(max)
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    DECLARE @Current binary(8) =
        (SELECT RowVer FROM hv.Entries WITH (UPDLOCK, HOLDLOCK) WHERE EntryId = @EntryId);

    IF @Current IS NULL
    BEGIN
        IF @ExpectedRowVer IS NOT NULL
            THROW 50001, N'Oppføringen er slettet et annet sted.', 1;
        INSERT hv.Entries (EntryId, EntryType, Title, Customer, SystemName, Environment, Owner, ExpiresAt,
                           ReminderDays, ReminderChannel, KeyGeneration, Payload, CreatedAt, UpdatedAt,
                           Url, Username, Tags, PayloadVersion)
        VALUES (@EntryId, @EntryType, @Title, @Customer, @SystemName, @Environment, @Owner, @ExpiresAt,
                @ReminderDays, @ReminderChannel, @KeyGeneration, @Payload, @CreatedAt, @UpdatedAt,
                @Url, @Username, @Tags, 2);
    END
    ELSE
    BEGIN
        IF @ExpectedRowVer IS NULL OR @ExpectedRowVer <> @Current
            THROW 50001, N'Oppføringen er endret et annet sted.', 1;
        UPDATE hv.Entries
        SET EntryType = @EntryType, Title = @Title, Customer = @Customer, SystemName = @SystemName,
            Environment = @Environment, Owner = @Owner, ExpiresAt = @ExpiresAt, ReminderDays = @ReminderDays,
            ReminderChannel = @ReminderChannel, KeyGeneration = @KeyGeneration, Payload = @Payload,
            Url = @Url, Username = @Username, Tags = @Tags, PayloadVersion = 2,
            UpdatedAt = @UpdatedAt, UpdatedBy = SUSER_SNAME()
        WHERE EntryId = @EntryId AND IsDeleted = 0;
        IF @@ROWCOUNT = 0
            THROW 50001, N'Oppføringen er slettet et annet sted.', 1;
    END

    SELECT RowVer FROM hv.Entries WHERE EntryId = @EntryId;
END
GO

CREATE OR ALTER PROCEDURE hv.DeleteEntry @EntryId nvarchar(64), @ExpectedRowVer binary(8)
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    UPDATE hv.Entries
    SET IsDeleted = 1, Payload = NULL, Title = N'', Customer = N'', SystemName = N'', Environment = N'',
        Owner = N'', ExpiresAt = NULL, Url = N'', Username = N'', Tags = N'[]',
        UpdatedAt = SYSUTCDATETIME(), UpdatedBy = SUSER_SNAME()
    WHERE EntryId = @EntryId AND IsDeleted = 0 AND RowVer = @ExpectedRowVer;
    IF @@ROWCOUNT = 0
        THROW 50001, N'Oppføringen er endret eller slettet et annet sted.', 1;
    DELETE hv.EntryContacts WHERE EntryId = @EntryId;
    DELETE hv.Attachments WHERE EntryId = @EntryId;
END
GO
