-- Hvelv: tillegg for felles database (kjøres etter v1.sql når en felles database opprettes).
--
-- I en felles database har hvert medlem sitt eget nøkkelpar (X25519). Databasenøkkelen pakkes inn
-- til hvert medlems offentlige nøkkel av et medlem som allerede har tilgang, etter at de to har
-- sammenlignet fingeravtrykket av nøkkelen. Den private nøkkelen ligger kryptert i medlemmets
-- personlige database og forlater aldri maskinen ukryptert.
--
-- Tilgang: brukere legges i rollen hvelv_user, som bare har EXECUTE på skjemaet hv. Eksempel
-- (kjøres av DBA/admin):
--     CREATE USER [DOMENE\ola] FOR LOGIN [DOMENE\ola];
--     ALTER ROLE hvelv_user ADD MEMBER [DOMENE\ola];
-- Forbehold: en sysadmin kan slette data og omgå loggen, men kan ikke lese hemmelighetene.
--
-- Batcher skilles med GO på egen linje.

CREATE TABLE hv.Members (
    MemberId     nvarchar(64)   NOT NULL CONSTRAINT PK_Members PRIMARY KEY,
    Login        nvarchar(128)  NOT NULL CONSTRAINT DF_Members_Login DEFAULT SUSER_SNAME(),
    DisplayName  nvarchar(200)  NOT NULL,
    PublicKey    varbinary(32)  NOT NULL,
    WrappedKey   varbinary(max) NULL,      -- databasenøkkelen forseglet til PublicKey; NULL = venter
    KeyGeneration int           NULL,
    Attestation  varbinary(64)  NULL,      -- MAC med databasenøkkelen over id, pålogging og nøkkel
    RegisteredAt datetime2(3)   NOT NULL CONSTRAINT DF_Members_RegisteredAt DEFAULT SYSUTCDATETIME(),
    ApprovedBy   nvarchar(128)  NULL,
    ApprovedAt   datetime2(3)   NULL,
    IsActive     bit            NOT NULL CONSTRAINT DF_Members_IsActive DEFAULT 1
);

CREATE TABLE hv.AuditLog (
    LogId    bigint IDENTITY   NOT NULL CONSTRAINT PK_AuditLog PRIMARY KEY,
    LoggedAt datetime2(3)      NOT NULL CONSTRAINT DF_AuditLog_LoggedAt DEFAULT SYSUTCDATETIME(),
    Login    nvarchar(128)     NOT NULL CONSTRAINT DF_AuditLog_Login DEFAULT SUSER_SNAME(),
    MemberId nvarchar(64)      NULL,
    Action   nvarchar(32)      NOT NULL,   -- åpnet, vist, kopiert, autotype, endret, slettet, godkjent
    EntryId  nvarchar(64)      NULL,
    Detail   nvarchar(200)     NULL    -- f.eks. medlemmet som ble godkjent
);
GO

IF DATABASE_PRINCIPAL_ID(N'hvelv_user') IS NULL
    CREATE ROLE hvelv_user;
GO

GRANT EXECUTE ON SCHEMA::hv TO hvelv_user;
GO

CREATE OR ALTER PROCEDURE hv.ListMembers
AS
    SET NOCOUNT ON;
    SELECT MemberId, Login, DisplayName, PublicKey, WrappedKey, KeyGeneration, Attestation,
           RegisteredAt, ApprovedBy, ApprovedAt, IsActive
    FROM hv.Members
    ORDER BY RegisteredAt;
GO

-- Nytt medlem: legger inn den offentlige nøkkelen og venter på godkjenning.
CREATE OR ALTER PROCEDURE hv.RegisterMember
    @MemberId nvarchar(64), @DisplayName nvarchar(200), @PublicKey varbinary(32)
AS
BEGIN
    SET NOCOUNT ON;
    IF DATALENGTH(@PublicKey) <> 32
        THROW 50002, N'Ugyldig offentlig nøkkel.', 1;
    INSERT hv.Members (MemberId, DisplayName, PublicKey) VALUES (@MemberId, @DisplayName, @PublicKey);
    INSERT hv.AuditLog (MemberId, Action) VALUES (@MemberId, N'registrert');
END
GO

-- Godkjenning: bare et aktivt, godkjent medlem kan pakke inn databasenøkkelen til et nytt medlem.
-- Fingeravtrykket sammenlignes i appen før dette kalles.
CREATE OR ALTER PROCEDURE hv.ApproveMember
    @MemberId nvarchar(64), @WrappedKey varbinary(max), @KeyGeneration int, @Attestation varbinary(64),
    @ApproverMemberId nvarchar(64)
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;
    IF NOT EXISTS (SELECT 1 FROM hv.Members
                   WHERE MemberId = @ApproverMemberId AND Login = SUSER_SNAME()
                     AND WrappedKey IS NOT NULL AND IsActive = 1)
        THROW 50003, N'Bare godkjente medlemmer kan godkjenne nye.', 1;
    UPDATE hv.Members
    SET WrappedKey = @WrappedKey, KeyGeneration = @KeyGeneration, Attestation = @Attestation,
        ApprovedBy = SUSER_SNAME(), ApprovedAt = SYSUTCDATETIME()
    WHERE MemberId = @MemberId AND WrappedKey IS NULL AND IsActive = 1;
    IF @@ROWCOUNT = 0
        THROW 50001, N'Medlemmet er allerede godkjent eller fjernet.', 1;
    INSERT hv.AuditLog (MemberId, Action, Detail) VALUES (@ApproverMemberId, N'godkjent', @MemberId);
END
GO

CREATE OR ALTER PROCEDURE hv.LogEvent @MemberId nvarchar(64), @Action nvarchar(32), @EntryId nvarchar(64)
AS
    SET NOCOUNT ON;
    INSERT hv.AuditLog (MemberId, Action, EntryId) VALUES (@MemberId, @Action, @EntryId);
GO
