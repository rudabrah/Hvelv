#include "crypto.h"

#include <QRandomGenerator>
#include <QStringList>
#include <monocypher.h>

#include <memory>
#include <stdexcept>

namespace hvelv::crypto {

namespace {
const uint8_t *u8(const QByteArray &b) { return reinterpret_cast<const uint8_t *>(b.constData()); }
uint8_t *u8(QByteArray &b) { return reinterpret_cast<uint8_t *>(b.data()); }
} // namespace

QByteArray randomBytes(int size)
{
    QByteArray out(size, Qt::Uninitialized);
    // QRandomGenerator::system() bruker OS-ets CSPRNG (BCryptGenRandom på Windows).
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(out.data()), size / 4);
    for (int i = size - size % 4; i < size; ++i)
        out[i] = static_cast<char>(QRandomGenerator::system()->generate() & 0xff);
    return out;
}

QByteArray deriveKey(const QByteArray &password, const QByteArray &salt, const KdfParams &params)
{
    if (salt.size() != SaltSize)
        throw std::invalid_argument("ugyldig saltlengde");
    if (params.memoryKiB < 8 * params.lanes || params.passes < 1 || params.lanes < 1)
        throw std::invalid_argument("ugyldige KDF-parametre");

    const size_t workSize = size_t(params.memoryKiB) * 1024;
    std::unique_ptr<uint8_t[]> work(new uint8_t[workSize]);

    crypto_argon2_config config{CRYPTO_ARGON2_ID, params.memoryKiB, params.passes, params.lanes};
    crypto_argon2_inputs inputs{u8(password), u8(salt), uint32_t(password.size()), uint32_t(salt.size())};

    QByteArray key(KeySize, Qt::Uninitialized);
    crypto_argon2(u8(key), KeySize, work.get(), config, inputs, crypto_argon2_no_extras);
    crypto_wipe(work.get(), workSize);
    return key;
}

Sealed seal(const QByteArray &key, const QByteArray &associatedData, const QByteArray &plainText)
{
    if (key.size() != KeySize)
        throw std::invalid_argument("ugyldig nøkkellengde");

    Sealed s;
    s.nonce = randomBytes(NonceSize);
    s.mac = QByteArray(MacSize, Qt::Uninitialized);
    s.cipherText = QByteArray(plainText.size(), Qt::Uninitialized);
    crypto_aead_lock(u8(s.cipherText), u8(s.mac), u8(key), u8(s.nonce),
                     u8(associatedData), size_t(associatedData.size()),
                     u8(plainText), size_t(plainText.size()));
    return s;
}

std::optional<QByteArray> open(const QByteArray &key, const QByteArray &associatedData,
                               const QByteArray &nonce, const QByteArray &mac,
                               const QByteArray &cipherText)
{
    if (key.size() != KeySize || nonce.size() != NonceSize || mac.size() != MacSize)
        return std::nullopt;

    QByteArray plain(cipherText.size(), Qt::Uninitialized);
    const int rc = crypto_aead_unlock(u8(plain), u8(mac), u8(key), u8(nonce),
                                      u8(associatedData), size_t(associatedData.size()),
                                      u8(cipherText), size_t(cipherText.size()));
    if (rc != 0) {
        wipe(plain);
        return std::nullopt;
    }
    return plain;
}

void wipe(QByteArray &data)
{
    if (!data.isEmpty())
        crypto_wipe(data.data(), size_t(data.size()));
    data.clear();
}

// ---- Offentlig nøkkel -------------------------------------------------------------------------

namespace {

// Nøkkel for én forsegling: BLAKE2b(delt hemmelighet | engangsnøkkel | mottaker).
QByteArray boxKey(const QByteArray &secretKey, const QByteArray &otherPublic,
                  const QByteArray &ephemeralPublic, const QByteArray &recipientPublic)
{
    QByteArray shared(KeySize, Qt::Uninitialized);
    crypto_x25519(u8(shared), u8(secretKey), u8(otherPublic));
    QByteArray input = QByteArray("hvelv-box-v1\n") + shared + ephemeralPublic + recipientPublic;
    QByteArray key(KeySize, Qt::Uninitialized);
    crypto_blake2b(u8(key), KeySize, u8(input), size_t(input.size()));
    wipe(shared);
    wipe(input);
    return key;
}

} // namespace

KeyPair generateKeyPair()
{
    KeyPair kp;
    kp.secretKey = randomBytes(KeySize);
    kp.publicKey = publicKeyOf(kp.secretKey);
    return kp;
}

QByteArray publicKeyOf(const QByteArray &secretKey)
{
    if (secretKey.size() != KeySize)
        throw std::invalid_argument("ugyldig nøkkellengde");
    QByteArray pk(PublicKeySize, Qt::Uninitialized);
    crypto_x25519_public_key(u8(pk), u8(secretKey));
    return pk;
}

QByteArray sealTo(const QByteArray &recipientPublicKey, const QByteArray &associatedData,
                  const QByteArray &plainText)
{
    if (recipientPublicKey.size() != PublicKeySize)
        throw std::invalid_argument("ugyldig offentlig nøkkel");
    KeyPair ephemeral = generateKeyPair();
    QByteArray key = boxKey(ephemeral.secretKey, recipientPublicKey, ephemeral.publicKey, recipientPublicKey);
    wipe(ephemeral.secretKey);
    const Sealed s = seal(key, associatedData, plainText);
    wipe(key);
    return ephemeral.publicKey + s.nonce + s.mac + s.cipherText;
}

std::optional<QByteArray> openSealed(const QByteArray &secretKey, const QByteArray &associatedData,
                                     const QByteArray &box)
{
    if (secretKey.size() != KeySize || box.size() < BoxOverhead)
        return std::nullopt;
    const QByteArray ephemeralPublic = box.left(PublicKeySize);
    QByteArray key = boxKey(secretKey, ephemeralPublic, ephemeralPublic, publicKeyOf(secretKey));
    auto plain = open(key, associatedData, box.mid(PublicKeySize, NonceSize),
                      box.mid(PublicKeySize + NonceSize, MacSize), box.mid(BoxOverhead));
    wipe(key);
    return plain;
}

QByteArray keyedHash(const QByteArray &key, const QByteArray &data, int size)
{
    if (key.isEmpty() || key.size() > 64 || size < 16 || size > 64)
        throw std::invalid_argument("ugyldig nøkkel eller lengde");
    QByteArray out(size, Qt::Uninitialized);
    crypto_blake2b_keyed(u8(out), size_t(size), u8(key), size_t(key.size()), u8(data), size_t(data.size()));
    return out;
}

bool equalConstantTime(const QByteArray &a, const QByteArray &b)
{
    if (a.size() != b.size())
        return false;
    uint8_t diff = 0;
    for (qsizetype i = 0; i < a.size(); ++i)
        diff |= uint8_t(a[i] ^ b[i]);
    return diff == 0;
}

QString fingerprint(const QByteArray &publicKey)
{
    const QByteArray input = QByteArray("hvelv-fingerprint-v1\n") + publicKey;
    QByteArray hash(12, Qt::Uninitialized);
    crypto_blake2b(u8(hash), size_t(hash.size()), u8(input), size_t(input.size()));
    const QString hex = QString::fromLatin1(hash.toHex()).toUpper();
    QStringList groups;
    for (int i = 0; i < hex.size(); i += 4)
        groups << hex.mid(i, 4);
    return groups.join(QLatin1Char('-'));
}

} // namespace hvelv::crypto
