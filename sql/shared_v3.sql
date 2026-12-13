-- Hvelv: avgang i en felles database (fase 2e). Kjøres etter shared_v2.sql og v3.sql.
--
-- Når et medlem fjernes, lager appen til den som fjerner en ny databasenøkkel, krypterer alt på
-- nytt og pakker nøkkelen inn til de gjenværende medlemmene – i én transaksjon:
--
--   hv.BeginKeyRotation   låser databasen og sjekker at nøkkelen ikke allerede er byttet
--   hv.RemoveMember       medlemmet deaktiveres og mister sin innpakkede nøkkel
--   hv.RekeyEntry / hv.RekeyContact / hv.RekeyAttachment   nytt chiffer for hver rad
--   hv.SetMemberKey       ny innpakket nøkkel for hvert gjenværende medlem
--   hv.FinishKeyRotation  ny KeyGeneration i hv.Meta (hentingen av alt er logget som «nøkkelbytte»)
--
-- Det fjernede medlemmet kan dermed ikke lese noe som lagres etterpå. Påloggingen til SQL Server
-- må i tillegg stenges av en administrator, f.eks.:
--     ALTER ROLE hvelv_user DROP MEMBER [DOMENE\ola];
--
-- hv.ListMemberAccess viser hvilke oppføringer et medlem har brukt (fra revisjonsloggen), så de kan
-- fornyes. «fornyet» logges med medlemmets id i Detail.
--
-- Batcher skilles med GO på egen linje.

CREATE OR ALTER PROCEDURE hv.BeginKeyRotation @MemberId nvarchar(64), @KeyGeneration int
AS
BEGIN
    SET NOCOUNT ON;
    IF @@TRANCOUNT = 0
        THROW 50006, N'Nøkkelbytte må kjøres i en transaksjon.', 1;
    EXEC hv.CheckMember @MemberId;
    -- Eksklusiv lås til transaksjonen er ferdig: ingen andre lagrer mens alt krypteres på nytt.
    DECLARE @Lock int = (SELECT COUNT(*) FROM hv.Meta WITH (TABLOCKX, HOLDLOCK));
    SET @Lock = (SELECT COUNT(*) FROM hv.Entries WITH (TABLOCKX, HOLDLOCK));
    SET @Lock = (SELECT COUNT(*) FROM hv.Contacts WITH (TABLOCKX, HOLDLOCK));
    SET @Lock = (SELECT COUNT(*) FROM hv.Attachments WITH (TABLOCKX, HOLDLOCK));
    SET @Lock = (SELECT COUNT(*) FROM hv.Members WITH (TABLOCKX, HOLDLOCK));
    EXEC hv.CheckKeyGeneration @KeyGeneration;
END
GO

-- Fjerner et medlem. Et godkjent medlem kan bare fjernes som del av et nøkkelbytte (i transaksjon);
-- et medlem som venter på godkjenning, kan avvises direkte.
CREATE OR ALTER PROCEDURE hv.RemoveMember @MemberId nvarchar(64), @RemoverMemberId nvarchar(64)
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    EXEC hv.CheckMember @RemoverMemberId;
    IF @MemberId = @RemoverMemberId
        THROW 50007, N'Du kan ikke fjerne deg selv.', 1;
    DECLARE @Approved bit = (SELECT CASE WHEN WrappedKey IS NULL THEN 0 ELSE 1 END
                             FROM hv.Members WHERE MemberId = @MemberId AND IsActive = 1);
    IF @Approved IS NULL
        THROW 50001, N'Medlemmet er allerede fjernet.', 1;
    IF @Approved = 1 AND @@TRANCOUNT = 0
        THROW 50006, N'Et godkjent medlem kan bare fjernes sammen med et nøkkelbytte.', 1;
    UPDATE hv.Members SET IsActive = 0, WrappedKey = NULL, Attestation = NULL, KeyGeneration = NULL
    WHERE MemberId = @MemberId;
    INSERT hv.AuditLog (MemberId, Action, Detail)
    VALUES (@RemoverMemberId, CASE WHEN @Approved = 1 THEN N'fjernet' ELSE N'avvist' END, @MemberId);
END
GO

CREATE OR ALTER PROCEDURE hv.RekeyEntry @EntryId nvarchar(64), @KeyGeneration int, @Payload varbinary(max)
AS
    SET NOCOUNT ON;
    UPDATE hv.Entries SET KeyGeneration = @KeyGeneration, Payload = @Payload
    WHERE EntryId = @EntryId AND IsDeleted = 0;
GO

CREATE OR ALTER PROCEDURE hv.RekeyContact @ContactId nvarchar(64), @KeyGeneration int, @Payload varbinary(max)
AS
    SET NOCOUNT ON;
    UPDATE hv.Contacts SET KeyGeneration = @KeyGeneration, Payload = @Payload
    WHERE ContactId = @ContactId AND IsDeleted = 0;
GO

CREATE OR ALTER PROCEDURE hv.RekeyAttachment @AttachmentId nvarchar(64), @KeyGeneration int, @Payload varbinary(max)
AS
    SET NOCOUNT ON;
    UPDATE hv.Attachments SET KeyGeneration = @KeyGeneration, Payload = @Payload
    WHERE AttachmentId = @AttachmentId;
GO

CREATE OR ALTER PROCEDURE hv.SetMemberKey
    @MemberId nvarchar(64), @WrappedKey varbinary(max), @KeyGeneration int, @Attestation varbinary(64)
AS
    SET NOCOUNT ON;
    UPDATE hv.Members SET WrappedKey = @WrappedKey, KeyGeneration = @KeyGeneration, Attestation = @Attestation
    WHERE MemberId = @MemberId AND IsActive = 1 AND WrappedKey IS NOT NULL;
GO

CREATE OR ALTER PROCEDURE hv.FinishKeyRotation @MemberId nvarchar(64), @KeyGeneration int, @Detail nvarchar(200)
AS
BEGIN
    SET NOCOUNT ON;
    IF @@TRANCOUNT = 0
        THROW 50006, N'Nøkkelbytte må kjøres i en transaksjon.', 1;
    EXEC hv.CheckMember @MemberId;
    UPDATE hv.Meta SET Value = CAST(@KeyGeneration AS nvarchar(20)) WHERE Name = N'KeyGeneration';
END
GO

-- Det et medlem har brukt: én rad per loggført hendelse. EntryId NULL = alt på en gang
-- (eksport, helsesjekk, nøkkelbytte). Rader med Action «fornyet» er merket fornyet av hvem som helst.
CREATE OR ALTER PROCEDURE hv.ListMemberAccess @MemberId nvarchar(64)
AS
    SET NOCOUNT ON;
    SELECT EntryId, Action, LoggedAt
    FROM hv.AuditLog
    WHERE MemberId = @MemberId
      AND Action IN (N'åpnet', N'vist', N'kopiert', N'autotype', N'kopiert ut', N'flyttet ut', N'konflikt',
                     N'opprettet', N'endret', N'eksportert', N'helsesjekk', N'nøkkelbytte')
    UNION ALL
    SELECT EntryId, Action, LoggedAt
    FROM hv.AuditLog
    WHERE Action = N'fornyet' AND Detail = @MemberId
    ORDER BY LoggedAt;
GO

-- Som før, men navnet vises også for fjernet/avvist/fornyet/nøkkelbytte (Detail er medlems-id).
CREATE OR ALTER PROCEDURE hv.ListAuditLog @EntryId nvarchar(64) = NULL, @Top int = 500
AS
    SET NOCOUNT ON;
    SELECT TOP (@Top) l.LoggedAt, l.Login, l.MemberId, m.DisplayName, l.Action, l.EntryId,
           e.Title, COALESCE(d.DisplayName, l.Detail) AS Detail
    FROM hv.AuditLog l
    LEFT JOIN hv.Members m ON m.MemberId = l.MemberId
    LEFT JOIN hv.Entries e ON e.EntryId = l.EntryId
    LEFT JOIN hv.Members d ON l.Action IN (N'godkjent', N'fjernet', N'avvist', N'fornyet', N'nøkkelbytte')
                          AND d.MemberId = l.Detail
    WHERE @EntryId IS NULL OR l.EntryId = @EntryId
    ORDER BY l.LogId DESC;
GO
