-- Hvelv: revisjonslogg for felles database (fase 2d-3). Kjøres etter shared.sql og v2.sql.
--
-- Hemmeligheter (krypterte) hentes bare med hv.GetEntrySecrets, som skriver i hv.AuditLog i samme
-- operasjon. Medlemmer har bare EXECUTE på skjemaet hv (rollen hvelv_user), så de kan ikke hente
-- en hemmelighet uten at det blir logget – heller ikke fra SSMS. Loggen bruker alltid påloggingen
-- (SUSER_SNAME()), og medlems-id-en appen oppgir må høre til den påloggingen.
--
-- Batcher skilles med GO på egen linje.

-- Kaster feil 50004 hvis medlemmet ikke hører til påloggingen eller ikke er aktivt og godkjent.
CREATE OR ALTER PROCEDURE hv.CheckMember @MemberId nvarchar(64)
AS
    SET NOCOUNT ON;
    IF NOT EXISTS (SELECT 1 FROM hv.Members
                   WHERE MemberId = @MemberId AND Login = SUSER_SNAME()
                     AND IsActive = 1 AND WrappedKey IS NOT NULL)
        THROW 50004, N'Medlemmet hører ikke til denne påloggingen, eller er ikke godkjent.', 1;
GO

-- Henter krypterte hemmeligheter for én oppføring (eller alle når @EntryId er NULL) og logger det.
-- Første resultatsett: oppføringene (samme kolonner som hv.ListEntries). Andre: vedleggene.
CREATE OR ALTER PROCEDURE hv.GetEntrySecrets
    @MemberId nvarchar(64), @Action nvarchar(32), @EntryId nvarchar(64) = NULL, @Detail nvarchar(200) = NULL
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    EXEC hv.CheckMember @MemberId;

    DECLARE @Count int = (SELECT COUNT(*) FROM hv.Entries
                          WHERE IsDeleted = 0 AND (@EntryId IS NULL OR EntryId = @EntryId));
    INSERT hv.AuditLog (MemberId, Action, EntryId, Detail)
    VALUES (@MemberId, @Action, @EntryId,
            COALESCE(@Detail, CASE WHEN @EntryId IS NULL
                                   THEN CONCAT(@Count, CASE WHEN @Count = 1 THEN N' oppføring' ELSE N' oppføringer' END)
                              END));

    SELECT EntryId, EntryType, Title, Customer, SystemName, Environment, Owner, ExpiresAt,
           ReminderDays, ReminderChannel, KeyGeneration, Payload, CreatedAt, UpdatedAt, RowVer,
           Url, Username, Tags, PayloadVersion
    FROM hv.Entries
    WHERE IsDeleted = 0 AND (@EntryId IS NULL OR EntryId = @EntryId);

    SELECT a.AttachmentId, a.EntryId, a.KeyGeneration, a.Payload
    FROM hv.Attachments a
    JOIN hv.Entries e ON e.EntryId = a.EntryId AND e.IsDeleted = 0
    WHERE @EntryId IS NULL OR a.EntryId = @EntryId
    ORDER BY a.CreatedAt, a.AttachmentId;
END
GO

-- Hendelser appen melder fra om (vist, kopiert, Auto-Type, endret, slettet …).
CREATE OR ALTER PROCEDURE hv.LogEvent
    @MemberId nvarchar(64), @Action nvarchar(32), @EntryId nvarchar(64), @Detail nvarchar(200) = NULL
AS
BEGIN
    SET NOCOUNT ON;
    EXEC hv.CheckMember @MemberId;
    INSERT hv.AuditLog (MemberId, Action, EntryId, Detail) VALUES (@MemberId, @Action, @EntryId, @Detail);
END
GO

-- Loggen, nyeste først. @EntryId NULL = hele databasen.
CREATE OR ALTER PROCEDURE hv.ListAuditLog @EntryId nvarchar(64) = NULL, @Top int = 500
AS
    SET NOCOUNT ON;
    SELECT TOP (@Top) l.LoggedAt, l.Login, l.MemberId, m.DisplayName, l.Action, l.EntryId,
           e.Title, COALESCE(approved.DisplayName, l.Detail) AS Detail
    FROM hv.AuditLog l
    LEFT JOIN hv.Members m ON m.MemberId = l.MemberId
    LEFT JOIN hv.Entries e ON e.EntryId = l.EntryId
    LEFT JOIN hv.Members approved ON l.Action = N'godkjent' AND approved.MemberId = l.Detail
    WHERE @EntryId IS NULL OR l.EntryId = @EntryId
    ORDER BY l.LogId DESC;
GO
