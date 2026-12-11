-- Hvelv: synkronisering (fase 2d-2). Legges inn i nye databaser, og i eksisterende første gang
-- de åpnes av en bruker som har lov (eieren av en personlig database). Batcher skilles med GO.

-- Billig sjekk av om noe er endret siden sist: høyeste radversjon for oppføringer og kontakter
-- (sletting oppdaterer også radversjonen) og en hash av innstillingene.
CREATE OR ALTER PROCEDURE hv.ChangeToken
AS
    SET NOCOUNT ON;
    SELECT CONVERT(varbinary(8), (SELECT MAX(RowVer) FROM hv.Entries)) AS Entries,
           CONVERT(varbinary(8), (SELECT MAX(RowVer) FROM hv.Contacts)) AS Contacts,
           (SELECT HASHBYTES('SHA2_256', Value) FROM hv.Meta WHERE Name = N'Settings') AS Settings;
GO

-- Hvem som sist endret (eller slettet) en oppføring. Vises ved konflikt.
CREATE OR ALTER PROCEDURE hv.EntryInfo @EntryId nvarchar(64)
AS
    SET NOCOUNT ON;
    SELECT UpdatedBy, UpdatedAt, IsDeleted FROM hv.Entries WHERE EntryId = @EntryId;
GO
