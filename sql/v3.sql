-- Hvelv databaseskjema, versjon 3 (fase 2e). Kjøres etter v2.sql, både i nye databaser og når en
-- eksisterende database oppgraderes.
--
-- Lagring avvises hvis den er kryptert med en eldre databasenøkkel enn den gjeldende (feil 50005).
-- Etter et nøkkelbytte (avgang i en felles database) kan en app som fortsatt har den gamle nøkkelen
-- dermed ikke skrive inn data som de andre medlemmene ikke kan lese.
--
-- Batcher skilles med GO på egen linje.

CREATE OR ALTER FUNCTION hv.KeyGeneration()
RETURNS int
AS
BEGIN
    RETURN (SELECT TRY_CAST(Value AS int) FROM hv.Meta WHERE Name = N'KeyGeneration');
END
GO

CREATE OR ALTER PROCEDURE hv.CheckKeyGeneration @KeyGeneration int
AS
    SET NOCOUNT ON;
    IF @KeyGeneration IS NULL OR @KeyGeneration <> hv.KeyGeneration()
        THROW 50005, N'Databasenøkkelen er byttet. Lås opp på nytt.', 1;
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
    EXEC hv.CheckKeyGeneration @KeyGeneration;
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

CREATE OR ALTER PROCEDURE hv.SaveContact
    @ContactId nvarchar(64), @Name nvarchar(max), @Company nvarchar(max), @Role nvarchar(max),
    @Email nvarchar(max), @Phone nvarchar(max), @KeyGeneration int, @Payload varbinary(max),
    @ExpectedRowVer binary(8)
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    EXEC hv.CheckKeyGeneration @KeyGeneration;
    DECLARE @Current binary(8) =
        (SELECT RowVer FROM hv.Contacts WITH (UPDLOCK, HOLDLOCK) WHERE ContactId = @ContactId);

    IF @Current IS NULL
    BEGIN
        IF @ExpectedRowVer IS NOT NULL
            THROW 50001, N'Kontakten er slettet et annet sted.', 1;
        INSERT hv.Contacts (ContactId, Name, Company, Role, Email, Phone, KeyGeneration, Payload)
        VALUES (@ContactId, @Name, @Company, @Role, @Email, @Phone, @KeyGeneration, @Payload);
    END
    ELSE
    BEGIN
        IF @ExpectedRowVer IS NULL OR @ExpectedRowVer <> @Current
            THROW 50001, N'Kontakten er endret et annet sted.', 1;
        UPDATE hv.Contacts
        SET Name = @Name, Company = @Company, Role = @Role, Email = @Email, Phone = @Phone,
            KeyGeneration = @KeyGeneration, Payload = @Payload,
            UpdatedAt = SYSUTCDATETIME(), UpdatedBy = SUSER_SNAME()
        WHERE ContactId = @ContactId AND IsDeleted = 0;
        IF @@ROWCOUNT = 0
            THROW 50001, N'Kontakten er slettet et annet sted.', 1;
    END

    SELECT RowVer FROM hv.Contacts WHERE ContactId = @ContactId;
END
GO

CREATE OR ALTER PROCEDURE hv.AddAttachment
    @AttachmentId nvarchar(64), @EntryId nvarchar(64), @KeyGeneration int, @Payload varbinary(max)
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    EXEC hv.CheckKeyGeneration @KeyGeneration;
    INSERT hv.Attachments (AttachmentId, EntryId, KeyGeneration, Payload)
    VALUES (@AttachmentId, @EntryId, @KeyGeneration, @Payload);
END
GO
