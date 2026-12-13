#pragma once

#include <QByteArray>
#include <QString>
#include <cstdint>
#include <optional>

namespace hvelv::crypto {

constexpr int KeySize = 32;
constexpr int SaltSize = 16;
constexpr int NonceSize = 24; // XChaCha20
constexpr int MacSize = 16;   // Poly1305

struct KdfParams
{
    uint32_t memoryKiB = 64 * 1024; // 64 MiB
    uint32_t passes = 3;
    uint32_t lanes = 1;
};

// Kryptografisk sikre tilfeldige bytes fra operativsystemet.
QByteArray randomBytes(int size);

// Argon2id: hovedpassord + salt -> 32-byte nøkkel.
QByteArray deriveKey(const QByteArray &password, const QByteArray &salt, const KdfParams &params);

struct Sealed
{
    QByteArray nonce;
    QByteArray mac;
    QByteArray cipherText;
};

// XChaCha20-Poly1305. Tilfeldig nonce for hvert kall.
Sealed seal(const QByteArray &key, const QByteArray &associatedData, const QByteArray &plainText);

// Returnerer nullopt hvis nøkkel er feil eller data/ad er endret.
std::optional<QByteArray> open(const QByteArray &key, const QByteArray &associatedData,
                               const QByteArray &nonce, const QByteArray &mac,
                               const QByteArray &cipherText);

// Overskriver innholdet før bufferen frigjøres.
void wipe(QByteArray &data);

// ---- Offentlig nøkkel (felles database) ----------------------------------------------------

constexpr int PublicKeySize = 32; // X25519
constexpr int BoxOverhead = PublicKeySize + NonceSize + MacSize;

struct KeyPair
{
    QByteArray secretKey; // 32 bytes, X25519
    QByteArray publicKey; // 32 bytes
};

KeyPair generateKeyPair();
QByteArray publicKeyOf(const QByteArray &secretKey);

// Krypterer til mottakerens offentlige nøkkel: ny engangsnøkkel (X25519) -> BLAKE2b ->
// XChaCha20-Poly1305. Resultat: engangsnøkkel[32] | nonce[24] | mac[16] | chiffertekst.
QByteArray sealTo(const QByteArray &recipientPublicKey, const QByteArray &associatedData,
                  const QByteArray &plainText);
std::optional<QByteArray> openSealed(const QByteArray &secretKey, const QByteArray &associatedData,
                                     const QByteArray &box);

// BLAKE2b med nøkkel (MAC). Brukes til å binde et medlems offentlige nøkkel til databasenøkkelen.
QByteArray keyedHash(const QByteArray &key, const QByteArray &data, int size = 32);
bool equalConstantTime(const QByteArray &a, const QByteArray &b);

// Kort, lesbart fingeravtrykk av en offentlig nøkkel, f.eks. "7F3A-91C2-0B5E-D4A8-6E1F-2C90"
// (96 bit). To personer sammenligner det før et nytt medlem godkjennes.
QString fingerprint(const QByteArray &publicKey);

} // namespace hvelv::crypto
