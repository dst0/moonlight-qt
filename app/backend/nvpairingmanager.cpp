#include "nvpairingmanager.h"
#include "nvcomputer.h"
#include "certpinning.h"
#include "utils.h"

#include <QCryptographicHash>
#include <QHostInfo>
#include <QReadLocker>
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

#include <openssl/bio.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#else
#include <openssl/hmac.h>
#endif
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#define REQUEST_TIMEOUT_MS 5000

NvPairingManager::NvPairingManager(NvAddress address,
                                   uint16_t httpsPort,
                                   bool useTrueUid,
                                   int serverPairingVersion) :
    m_Http(address, httpsPort, QSslCertificate(), useTrueUid),
    m_ServerPairingVersion(serverPairingVersion)
{
    QByteArray cert = IdentityManager::get()->getCertificate();
    BIO* bio = BIO_new_mem_buf(cert.data(), -1);
    THROW_BAD_ALLOC_IF_NULL(bio);

    m_Cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    if (m_Cert == nullptr) {
        throw std::runtime_error("Unable to load certificate");
    }

    QByteArray pk = IdentityManager::get()->getPrivateKey();
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    bio = BIO_new_mem_buf(const_cast<char*>(pk.constData()), pk.size());
#else
    bio = BIO_new_mem_buf(pk.constData(), pk.size());
#endif
    if (bio == nullptr) {
        pk.fill('\0');
        throw std::bad_alloc();
    }

    m_PrivateKey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    pk.fill('\0');
    if (m_PrivateKey == nullptr) {
        throw std::runtime_error("Unable to load private key");
    }
}

NvPairingManager::NvPairingManager(NvComputer* computer) :
    m_Http(computer)
{
    if (computer != nullptr) {
        QReadLocker lock(&computer->lock);
        m_ServerPairingVersion = computer->sdsPairingVersion;
    }
    QByteArray cert = IdentityManager::get()->getCertificate();
    BIO *bio = BIO_new_mem_buf(cert.data(), -1);
    THROW_BAD_ALLOC_IF_NULL(bio);

    m_Cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    if (m_Cert == nullptr)
    {
        throw std::runtime_error("Unable to load certificate");
    }

    QByteArray pk = IdentityManager::get()->getPrivateKey();
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    bio = BIO_new_mem_buf(const_cast<char*>(pk.constData()), pk.size());
#else
    bio = BIO_new_mem_buf(pk.constData(), pk.size());
#endif
    if (bio == nullptr) {
        pk.fill('\0');
        throw std::bad_alloc();
    }

    m_PrivateKey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    pk.fill('\0');
    if (m_PrivateKey == nullptr)
    {
        throw std::runtime_error("Unable to load private key");
    }
}

NvPairingManager::~NvPairingManager()
{
    X509_free(m_Cert);
    EVP_PKEY_free(m_PrivateKey);
}

void NvPairingManager::setCancelToken(std::shared_ptr<NvHttpCancelToken> cancelToken)
{
    m_CancelToken = std::move(cancelToken);
    m_Http.setCancelToken(m_CancelToken);
}

QByteArray
NvPairingManager::generateRandomBytes(int length)
{
    char* data = static_cast<char*>(alloca(length));
    RAND_bytes(reinterpret_cast<unsigned char*>(data), length);
    return QByteArray(data, length);
}

QByteArray
NvPairingManager::encrypt(const QByteArray& plaintext, const QByteArray& key)
{
    if (plaintext.isEmpty()) {
        return QByteArray();
    }

    EVP_CIPHER_CTX* cipher = EVP_CIPHER_CTX_new();
    THROW_BAD_ALLOC_IF_NULL(cipher);

    Q_ASSERT(key.length() == 16);
    EVP_EncryptInit(cipher, EVP_aes_128_ecb(), reinterpret_cast<const unsigned char*>(key.data()), NULL);
    EVP_CIPHER_CTX_set_padding(cipher, 0);

    QByteArray ciphertext(plaintext.size(), 0);
    int ciphertextLen;
    EVP_EncryptUpdate(cipher,
                      reinterpret_cast<unsigned char*>(ciphertext.data()),
                      &ciphertextLen,
                      reinterpret_cast<const unsigned char*>(plaintext.data()),
                      plaintext.length());
    Q_ASSERT(ciphertextLen == ciphertext.length());

    EVP_CIPHER_CTX_free(cipher);

    return ciphertext;
}

QByteArray
NvPairingManager::decrypt(const QByteArray& ciphertext, const QByteArray& key)
{
    if (ciphertext.isEmpty()) {
        return QByteArray();
    }

    EVP_CIPHER_CTX* cipher = EVP_CIPHER_CTX_new();
    THROW_BAD_ALLOC_IF_NULL(cipher);

    Q_ASSERT(key.length() == 16);
    EVP_DecryptInit(cipher, EVP_aes_128_ecb(), reinterpret_cast<const unsigned char*>(key.data()), NULL);
    EVP_CIPHER_CTX_set_padding(cipher, 0);

    QByteArray plaintext(ciphertext.size(), 0);
    int plaintextLen;
    EVP_DecryptUpdate(cipher,
                      reinterpret_cast<unsigned char*>(plaintext.data()),
                      &plaintextLen,
                      reinterpret_cast<const unsigned char*>(ciphertext.data()),
                      ciphertext.length());
    Q_ASSERT(plaintextLen == plaintext.length());

    EVP_CIPHER_CTX_free(cipher);

    return plaintext;
}

QByteArray
NvPairingManager::getSignatureFromCert(X509* cert)
{
#if (OPENSSL_VERSION_NUMBER < 0x10002000L)
    ASN1_BIT_STRING *asnSignature = cert->signature;
#elif (OPENSSL_VERSION_NUMBER < 0x10100000L)
    ASN1_BIT_STRING *asnSignature;
    X509_get0_signature(&asnSignature, NULL, cert);
#else
    const ASN1_BIT_STRING *asnSignature;
    X509_get0_signature(&asnSignature, NULL, cert);
#endif

    return QByteArray(
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
        reinterpret_cast<const char*>(ASN1_STRING_data(asnSignature)),
#else
        reinterpret_cast<const char*>(ASN1_STRING_get0_data(asnSignature)),
#endif
#if (OPENSSL_VERSION_NUMBER < 0x40100000L)
        ASN1_STRING_length(asnSignature)
#else
        ASN1_STRING_get_length(asnSignature)
#endif
    );
}

QByteArray
NvPairingManager::getSignatureFromPemCert(const QByteArray& certificate)
{
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    BIO* bio = BIO_new_mem_buf(const_cast<char*>(certificate.data()), -1);
#else
    BIO* bio = BIO_new_mem_buf(certificate.data(), -1);
#endif
    THROW_BAD_ALLOC_IF_NULL(bio);

    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    if (cert == nullptr) {
        return QByteArray();
    }

    QByteArray signature = getSignatureFromCert(cert);
    X509_free(cert);

    return signature;
}

bool
NvPairingManager::verifySignature(const QByteArray& data, const QByteArray& signature, const QByteArray& serverCertificate)
{
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    BIO* bio = BIO_new_mem_buf(const_cast<char*>(serverCertificate.data()), -1);
#else
    BIO* bio = BIO_new_mem_buf(serverCertificate.data(), -1);
#endif
    THROW_BAD_ALLOC_IF_NULL(bio);

    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    if (cert == nullptr) {
        return false;
    }

    EVP_PKEY* pubKey = X509_get_pubkey(cert);
    if (pubKey == nullptr) {
        X509_free(cert);
        return false;
    }

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    EVP_MD_CTX* mdctx = EVP_MD_CTX_create();
#else
    EVP_MD_CTX* mdctx = EVP_MD_CTX_new();
#endif
    THROW_BAD_ALLOC_IF_NULL(mdctx);

    EVP_DigestVerifyInit(mdctx, nullptr, EVP_sha256(), nullptr, pubKey);
    EVP_DigestVerifyUpdate(mdctx, data.data(), data.length());
    int result = EVP_DigestVerifyFinal(mdctx, reinterpret_cast<unsigned char*>(const_cast<char*>(signature.data())), signature.length());

    EVP_PKEY_free(pubKey);
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    EVP_MD_CTX_destroy(mdctx);
#else
    EVP_MD_CTX_free(mdctx);
#endif
    X509_free(cert);

    return result > 0;
}

QByteArray
NvPairingManager::signMessage(const QByteArray& message)
{
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    EVP_MD_CTX* ctx = EVP_MD_CTX_create();
#else
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
#endif
    THROW_BAD_ALLOC_IF_NULL(ctx);

    auto freeCtx = [&ctx]() {
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
        EVP_MD_CTX_destroy(ctx);
#else
        EVP_MD_CTX_free(ctx);
#endif
    };

    if (EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, m_PrivateKey) != 1 ||
        EVP_DigestSignUpdate(ctx, reinterpret_cast<const unsigned char*>(message.constData()), static_cast<size_t>(message.length())) != 1) {
        freeCtx();
        return {};
    }

    size_t signatureLength = 0;
    if (EVP_DigestSignFinal(ctx, NULL, &signatureLength) != 1 ||
        signatureLength == 0 ||
        signatureLength > static_cast<size_t>(std::numeric_limits<int>::max())) {
        freeCtx();
        return {};
    }

    QByteArray signature(static_cast<int>(signatureLength), 0);
    if (EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char*>(signature.data()), &signatureLength) != 1) {
        freeCtx();
        return {};
    }
    // ECDSA DER signatures can be shorter than the EVP upper-bound size returned above.
    signature.resize(static_cast<int>(signatureLength));

    freeCtx();
    return signature;
}

QByteArray
NvPairingManager::saltPin(const QByteArray& salt, QString pin)
{
    return QByteArray().append(salt).append(pin.toUtf8());
}

namespace {

QByteArray sha384Bytes(const QByteArray& input)
{
    QByteArray out(SHA384_DIGEST_LENGTH, 0);
    unsigned int outLen = 0;
    if (EVP_Digest(input.constData(),
                   static_cast<size_t>(input.size()),
                   reinterpret_cast<unsigned char*>(out.data()),
                   &outLen,
                   EVP_sha384(),
                   nullptr) != 1 ||
            outLen != SHA384_DIGEST_LENGTH) {
        return {};
    }
    return out;
}

QByteArray hkdfSha384(const QByteArray& ikm, const QByteArray& salt, const QByteArray& info, size_t outLen)
{
    if (outLen == 0) {
        return {};
    }
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    EVP_KDF* kdf = EVP_KDF_fetch(nullptr, "HKDF", nullptr);
    if (kdf == nullptr) {
        return {};
    }
    EVP_KDF_CTX* ctx = EVP_KDF_CTX_new(kdf);
    EVP_KDF_free(kdf);
    if (ctx == nullptr) {
        return {};
    }
    char digestName[] = "SHA384";
    OSSL_PARAM params[5];
    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digestName, 0);
    params[1] = OSSL_PARAM_construct_octet_string(
        OSSL_KDF_PARAM_KEY,
        const_cast<char*>(ikm.constData()),
        static_cast<size_t>(ikm.size()));
    params[2] = OSSL_PARAM_construct_octet_string(
        OSSL_KDF_PARAM_SALT,
        const_cast<char*>(salt.constData()),
        static_cast<size_t>(salt.size()));
    params[3] = OSSL_PARAM_construct_octet_string(
        OSSL_KDF_PARAM_INFO,
        const_cast<char*>(info.constData()),
        static_cast<size_t>(info.size()));
    params[4] = OSSL_PARAM_construct_end();

    QByteArray out(static_cast<int>(outLen), 0);
    const int ok = EVP_KDF_derive(ctx, reinterpret_cast<unsigned char*>(out.data()), outLen, params);
    EVP_KDF_CTX_free(ctx);
    if (ok != 1) {
        OPENSSL_cleanse(out.data(), static_cast<size_t>(out.size()));
        return {};
    }
    return out;
#else
    if (outLen > 255u * SHA384_DIGEST_LENGTH) {
        return {};
    }
    const QByteArray effectiveSalt = salt.isEmpty() ? QByteArray(SHA384_DIGEST_LENGTH, 0) : salt;
    unsigned char prk[SHA384_DIGEST_LENGTH];
    unsigned int prkLen = 0;
    if (HMAC(EVP_sha384(),
             effectiveSalt.constData(),
             effectiveSalt.size(),
             reinterpret_cast<const unsigned char*>(ikm.constData()),
             static_cast<size_t>(ikm.size()),
             prk,
             &prkLen) == nullptr ||
            prkLen != SHA384_DIGEST_LENGTH) {
        OPENSSL_cleanse(prk, sizeof(prk));
        return {};
    }

    QByteArray okm;
    okm.reserve(static_cast<int>(outLen));
    QByteArray prevT;
    unsigned char counter = 1;
    while (static_cast<size_t>(okm.size()) < outLen) {
        QByteArray msg = prevT + info + QByteArray(1, static_cast<char>(counter));
        unsigned char t[SHA384_DIGEST_LENGTH];
        unsigned int tLen = 0;
        if (HMAC(EVP_sha384(),
                 prk,
                 static_cast<int>(sizeof(prk)),
                 reinterpret_cast<const unsigned char*>(msg.constData()),
                 static_cast<size_t>(msg.size()),
                 t,
                 &tLen) == nullptr ||
                tLen != SHA384_DIGEST_LENGTH) {
            OPENSSL_cleanse(prk, sizeof(prk));
            OPENSSL_cleanse(t, sizeof(t));
            if (!okm.isEmpty()) {
                OPENSSL_cleanse(okm.data(), static_cast<size_t>(okm.size()));
            }
            return {};
        }
        prevT = QByteArray(reinterpret_cast<const char*>(t), SHA384_DIGEST_LENGTH);
        const size_t need = outLen - static_cast<size_t>(okm.size());
        okm.append(prevT.constData(), static_cast<int>(std::min<size_t>(need, SHA384_DIGEST_LENGTH)));
        OPENSSL_cleanse(t, sizeof(t));
        ++counter;
    }
    OPENSSL_cleanse(prk, sizeof(prk));
    if (!prevT.isEmpty()) {
        OPENSSL_cleanse(prevT.data(), static_cast<size_t>(prevT.size()));
    }
    return okm;
#endif
}

QByteArray sealAes256Gcm(const QByteArray& key,
                         const QByteArray& iv,
                         const QByteArray& aad,
                         const QByteArray& plaintext)
{
    if (key.size() != 32 || iv.size() != 12 || aad.isEmpty()) {
        return {};
    }
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        return {};
    }
    auto cleanup = [&ctx]() { EVP_CIPHER_CTX_free(ctx); };

    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, iv.size(), nullptr) != 1 ||
            EVP_EncryptInit_ex(ctx,
                               nullptr,
                               nullptr,
                               reinterpret_cast<const unsigned char*>(key.constData()),
                               reinterpret_cast<const unsigned char*>(iv.constData())) != 1) {
        cleanup();
        return {};
    }
    int len = 0;
    if (EVP_EncryptUpdate(ctx,
                          nullptr,
                          &len,
                          reinterpret_cast<const unsigned char*>(aad.constData()),
                          aad.size()) != 1) {
        cleanup();
        return {};
    }
    QByteArray out(16 + plaintext.size(), 0);
    int ctLen = 0;
    if (!plaintext.isEmpty() &&
            EVP_EncryptUpdate(ctx,
                              reinterpret_cast<unsigned char*>(out.data() + 16),
                              &ctLen,
                              reinterpret_cast<const unsigned char*>(plaintext.constData()),
                              plaintext.size()) != 1) {
        cleanup();
        return {};
    }
    int finLen = 0;
    if (EVP_EncryptFinal_ex(ctx,
                            reinterpret_cast<unsigned char*>(out.data() + 16 + ctLen),
                            &finLen) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, out.data()) != 1) {
        cleanup();
        return {};
    }
    cleanup();
    out.resize(16 + ctLen + finLen);
    return out;
}

bool openAes256Gcm(const QByteArray& key,
                   const QByteArray& iv,
                   const QByteArray& aad,
                   const QByteArray& taggedCipher,
                   QByteArray& outPlain)
{
    outPlain.clear();
    if (key.size() != 32 || iv.size() != 12 || aad.isEmpty() || taggedCipher.size() < 16) {
        return false;
    }
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        return false;
    }
    auto cleanup = [&ctx]() { EVP_CIPHER_CTX_free(ctx); };

    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, iv.size(), nullptr) != 1 ||
            EVP_DecryptInit_ex(ctx,
                               nullptr,
                               nullptr,
                               reinterpret_cast<const unsigned char*>(key.constData()),
                               reinterpret_cast<const unsigned char*>(iv.constData())) != 1) {
        cleanup();
        return false;
    }
    int len = 0;
    if (EVP_DecryptUpdate(ctx,
                          nullptr,
                          &len,
                          reinterpret_cast<const unsigned char*>(aad.constData()),
                          aad.size()) != 1) {
        cleanup();
        return false;
    }
    const int ctSize = taggedCipher.size() - 16;
    QByteArray plain(ctSize, 0);
    int ptLen = 0;
    if (ctSize > 0 &&
            EVP_DecryptUpdate(ctx,
                              reinterpret_cast<unsigned char*>(plain.data()),
                              &ptLen,
                              reinterpret_cast<const unsigned char*>(taggedCipher.constData() + 16),
                              ctSize) != 1) {
        cleanup();
        return false;
    }
    if (EVP_CIPHER_CTX_ctrl(ctx,
                            EVP_CTRL_GCM_SET_TAG,
                            16,
                            const_cast<char*>(taggedCipher.constData())) != 1) {
        cleanup();
        return false;
    }
    int finLen = 0;
    if (EVP_DecryptFinal_ex(ctx,
                            reinterpret_cast<unsigned char*>(plain.data() + ptLen),
                            &finLen) != 1) {
        cleanup();
        return false;
    }
    cleanup();
    plain.resize(ptLen + finLen);
    outPlain = std::move(plain);
    return true;
}

QByteArray signWithDigest(EVP_PKEY* key, const EVP_MD* md, const QByteArray& message)
{
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    EVP_MD_CTX* ctx = EVP_MD_CTX_create();
    auto cleanup = [&ctx]() { EVP_MD_CTX_destroy(ctx); };
#else
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    auto cleanup = [&ctx]() { EVP_MD_CTX_free(ctx); };
#endif
    if (ctx == nullptr) {
        return {};
    }
    if (EVP_DigestSignInit(ctx, nullptr, md, nullptr, key) != 1 ||
            EVP_DigestSignUpdate(ctx,
                                 reinterpret_cast<const unsigned char*>(message.constData()),
                                 static_cast<size_t>(message.size())) != 1) {
        cleanup();
        return {};
    }
    size_t sigLen = 0;
    if (EVP_DigestSignFinal(ctx, nullptr, &sigLen) != 1 ||
            sigLen == 0 ||
            sigLen > static_cast<size_t>(std::numeric_limits<int>::max())) {
        cleanup();
        return {};
    }
    QByteArray sig(static_cast<int>(sigLen), 0);
    if (EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char*>(sig.data()), &sigLen) != 1) {
        cleanup();
        return {};
    }
    sig.resize(static_cast<int>(sigLen));
    cleanup();
    return sig;
}

bool verifyWithDigestDerCert(const QByteArray& certDer,
                             const EVP_MD* md,
                             const QByteArray& message,
                             const QByteArray& signature)
{
    const unsigned char* ptr = reinterpret_cast<const unsigned char*>(certDer.constData());
    X509* x509 = d2i_X509(nullptr, &ptr, certDer.size());
    if (x509 == nullptr || ptr != reinterpret_cast<const unsigned char*>(certDer.constData()) + certDer.size()) {
        if (x509 != nullptr) {
            X509_free(x509);
        }
        return false;
    }
    EVP_PKEY* pub = X509_get_pubkey(x509);
    X509_free(x509);
    if (pub == nullptr) {
        return false;
    }
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    EVP_MD_CTX* ctx = EVP_MD_CTX_create();
#else
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
#endif
    if (ctx == nullptr) {
        EVP_PKEY_free(pub);
        return false;
    }
    const bool ok =
        EVP_DigestVerifyInit(ctx, nullptr, md, nullptr, pub) == 1 &&
        EVP_DigestVerifyUpdate(ctx,
                               reinterpret_cast<const unsigned char*>(message.constData()),
                               static_cast<size_t>(message.size())) == 1 &&
        EVP_DigestVerifyFinal(ctx,
                              const_cast<unsigned char*>(reinterpret_cast<const unsigned char*>(signature.constData())),
                              static_cast<size_t>(signature.size())) == 1;
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    EVP_MD_CTX_destroy(ctx);
#else
    EVP_MD_CTX_free(ctx);
#endif
    EVP_PKEY_free(pub);
    return ok;
}

QByteArray computePairV2TranscriptHash(const QByteArray& salt32,
                                       const QByteArray& clientNonce32,
                                       const QByteArray& serverNonce32,
                                       const QByteArray& clientFp48,
                                       const QByteArray& serverFp48,
                                       const QByteArray& uniqueIdUtf8)
{
    const QByteArray label("SDS-PAIR-V2\0", 12);
    QByteArray buf;
    buf.reserve(label.size() + 32 + 32 + 32 + 48 + 48 + 4 + uniqueIdUtf8.size());
    buf.append(label);
    buf.append(salt32);
    buf.append(clientNonce32);
    buf.append(serverNonce32);
    buf.append(clientFp48);
    buf.append(serverFp48);
    const quint32 uidLen = static_cast<quint32>(uniqueIdUtf8.size());
    buf.append(static_cast<char>((uidLen >> 24) & 0xFFu));
    buf.append(static_cast<char>((uidLen >> 16) & 0xFFu));
    buf.append(static_cast<char>((uidLen >> 8) & 0xFFu));
    buf.append(static_cast<char>(uidLen & 0xFFu));
    buf.append(uniqueIdUtf8);
    return sha384Bytes(buf);
}

bool constantTimeEq(const QByteArray& a, const QByteArray& b)
{
    if (a.size() != b.size()) {
        return false;
    }
    if (a.isEmpty()) {
        return true;
    }
#if OPENSSL_VERSION_NUMBER >= 0x10002000L
    return CRYPTO_memcmp(a.constData(), b.constData(), static_cast<size_t>(a.size())) == 0;
#else
    volatile unsigned char diff = 0;
    for (int i = 0; i < a.size(); ++i) {
        diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
#endif
}

}  // namespace

NvPairingManager::PairState
NvPairingManager::pair(QString appVersion, QString pin, QSslCertificate& serverCert, bool requireCnsa2)
{
    if (m_CancelToken && m_CancelToken->isCancelled()) {
        return PairState::FAILED;
    }
    if (requireCnsa2 || m_ServerPairingVersion >= 2) {
        return pairV2(pin, serverCert, requireCnsa2);
    }
    return pairLegacy(appVersion, pin, serverCert);
}

NvPairingManager::PairState
NvPairingManager::pairV2(QString pin, QSslCertificate& serverCert, bool requireCnsa2)
{
    qInfo() << "Pairing via TLS 1.3 /pair-v2 (CNSA 2.0 HKDF-SHA384 + AES-256-GCM)";

    // Clear any stale/incompatible host pin before Stage 1 unpinned TLS 1.3 pairing;
    // pairV2 cryptographically verifies the server certificate via transcript proof + PIN.
    m_Http.setServerCert(QSslCertificate());
    m_Http.setHttpsPort(NvHTTP::inferHttpsPort(m_Http.httpPort(), m_Http.httpsPort()));

    const QByteArray clientPem = IdentityManager::get()->getCertificate();
    const QSslCertificate clientSslCert(clientPem, QSsl::Pem);
    if (clientSslCert.isNull()) {
        qCritical() << "Client identity certificate unavailable for /pair-v2";
        return PairState::FAILED;
    }
    if (requireCnsa2 && !CertPinning::isCnsa2CompliantCert(clientSslCert)) {
        qCritical() << "Client identity certificate does not meet CNSA 2.0 requirements";
        return PairState::FAILED;
    }

    const QByteArray clientDer = clientSslCert.toDer();
    const QByteArray clientFp = sha384Bytes(clientDer);
    if (clientFp.size() != 48 || clientPem.isEmpty()) {
        return PairState::FAILED;
    }

    const QByteArray salt = generateRandomBytes(32);
    const QByteArray clientNonce = generateRandomBytes(32);
    if (salt.size() != 32 || clientNonce.size() != 32) {
        return PairState::FAILED;
    }

    QString deviceName = QHostInfo::localHostName().trimmed();
    if (deviceName.isEmpty()) {
        deviceName = QStringLiteral("Moonlight");
    }
    deviceName = deviceName.left(64);

    QSslCertificate tlsPeerCert;
    const QString initQuery =
        QStringLiteral("phrase=init&devicename=") + QString::fromUtf8(QUrl::toPercentEncoding(deviceName)) +
        QStringLiteral("&salt=") + QString::fromLatin1(salt.toHex()) +
        QStringLiteral("&clientnonce=") + QString::fromLatin1(clientNonce.toHex()) +
        QStringLiteral("&clientfp=") + QString::fromLatin1(clientFp.toHex()) +
        QStringLiteral("&clientcert=") + QString::fromLatin1(clientPem.toHex());

    QString initXml;
    try {
        initXml = m_Http.openPairingV2ToString(initQuery, 0, requireCnsa2, tlsPeerCert);
    } catch (const GfeHttpResponseException& e) {
        qWarning() << "/pair-v2 init failed:" << e.toQString();
        return PairState::FAILED;
    } catch (const QtNetworkReplyException& e) {
        if (m_CancelToken && m_CancelToken->isCancelled()) {
            qInfo() << "/pair-v2 init cancelled";
            return PairState::FAILED;
        }
        qWarning() << "/pair-v2 init transport failed:" << e.toQString();
        return PairState::FAILED;
    }

    try {
        NvHTTP::verifyResponseStatus(initXml);
    } catch (const GfeHttpResponseException& e) {
        if (e.getStatusCode() == 409) {
            return PairState::ALREADY_IN_PROGRESS;
        }
        qWarning() << "/pair-v2 init returned error status:" << e.toQString();
        return PairState::FAILED;
    }

    if (NvHTTP::getXmlString(initXml, QStringLiteral("paired")) != QStringLiteral("1") ||
            NvHTTP::getXmlString(initXml, QStringLiteral("pairingversion")).toInt() < 2) {
        return PairState::FAILED;
    }

    const QByteArray serverNonce = NvHTTP::getXmlStringFromHex(initXml, QStringLiteral("servernonce"));
    const QByteArray serverFpXml = NvHTTP::getXmlStringFromHex(initXml, QStringLiteral("serverfp"));
    const QByteArray ivS2C = NvHTTP::getXmlStringFromHex(initXml, QStringLiteral("iv"));
    const QByteArray sealedS2C = NvHTTP::getXmlStringFromHex(initXml, QStringLiteral("payload"));
    if (serverNonce.size() != 32 || serverFpXml.size() != 48 || ivS2C.size() != 12 || sealedS2C.size() < 16 || tlsPeerCert.isNull()) {
        qCritical() << "Malformed /pair-v2 Stage 1 payload";
        return PairState::FAILED;
    }

    const QByteArray tlsServerDer = tlsPeerCert.toDer();
    const QByteArray tlsServerFp = sha384Bytes(tlsServerDer);
    if (!constantTimeEq(tlsServerFp, serverFpXml)) {
        qCritical() << "TLS peer server fingerprint mismatch during /pair-v2";
        return PairState::FAILED;
    }

    const QByteArray uidUtf8 = m_Http.effectiveUniqueId().toUtf8();
    const QByteArray hTranscript = computePairV2TranscriptHash(
        salt, clientNonce, serverNonce, clientFp, tlsServerFp, uidUtf8);
    if (hTranscript.size() != 48) {
        return PairState::FAILED;
    }

    const QByteArray pinUtf8 = pin.toUtf8();
    const QByteArray kS2C = hkdfSha384(pinUtf8, hTranscript, QByteArray("SDS-PAIR-V2-S2C\0", 16) + hTranscript, 32);
    const QByteArray kC2S = hkdfSha384(pinUtf8, hTranscript, QByteArray("SDS-PAIR-V2-C2S\0", 16) + hTranscript, 32);
    const QByteArray kReceipt = hkdfSha384(pinUtf8, hTranscript, QByteArray("SDS-PAIR-V2-RECEIPT\0", 20) + hTranscript, 32);
    auto cleansePairingKeys = [&]() {
        OPENSSL_cleanse(const_cast<char*>(kS2C.constData()), static_cast<size_t>(kS2C.size()));
        OPENSSL_cleanse(const_cast<char*>(kC2S.constData()), static_cast<size_t>(kC2S.size()));
        OPENSSL_cleanse(const_cast<char*>(kReceipt.constData()), static_cast<size_t>(kReceipt.size()));
    };
    if (kS2C.size() != 32 || kC2S.size() != 32 || kReceipt.size() != 32) {
        cleansePairingKeys();
        return PairState::FAILED;
    }

    QByteArray plainS2C;
    if (!openAes256Gcm(kS2C, ivS2C, QByteArray("SDS-PAIR-V2-S2C\0", 16) + hTranscript, sealedS2C, plainS2C)) {
        cleansePairingKeys();
        qWarning() << "/pair-v2 PIN authentication failed at Stage 1";
        return PairState::PIN_WRONG;
    }

    if (plainS2C.size() < 52) {
        cleansePairingKeys();
        return PairState::FAILED;
    }
    const QByteArray embeddedFp = plainS2C.left(48);
    const quint16 embeddedDerLen =
        (static_cast<quint16>(static_cast<quint8>(plainS2C[48])) << 8) |
        static_cast<quint8>(plainS2C[49]);
    if (plainS2C.size() < 52 + embeddedDerLen) {
        cleansePairingKeys();
        return PairState::FAILED;
    }
    const QByteArray embeddedDer = plainS2C.mid(50, embeddedDerLen);
    const quint16 serverSigLen =
        (static_cast<quint16>(static_cast<quint8>(plainS2C[50 + embeddedDerLen])) << 8) |
        static_cast<quint8>(plainS2C[51 + embeddedDerLen]);
    if (plainS2C.size() != 52 + embeddedDerLen + serverSigLen || serverSigLen == 0) {
        cleansePairingKeys();
        return PairState::FAILED;
    }
    const QByteArray serverSig = plainS2C.mid(52 + embeddedDerLen, serverSigLen);

    if (!constantTimeEq(embeddedFp, tlsServerFp) || !constantTimeEq(embeddedDer, tlsServerDer)) {
        cleansePairingKeys();
        qCritical() << "MITM detected: embedded server certificate differs from TLS peer";
        return PairState::FAILED;
    }

    const QByteArray serverSigMsg = QByteArray("SDS-PAIR-V2-SERVER-SIG\0", 23) + hTranscript;
    if (!verifyWithDigestDerCert(tlsServerDer, EVP_sha384(), serverSigMsg, serverSig)) {
        cleansePairingKeys();
        qCritical() << "MITM detected: /pair-v2 server SHA-384 signature invalid";
        return PairState::FAILED;
    }

    // Pin the verified Stage 1 server cert for Stage 2 confirm
    m_Http.setServerCert(tlsPeerCert);

    const QByteArray clientSigMsg = QByteArray("SDS-PAIR-V2-CLIENT-SIG\0", 23) + hTranscript;
    const QByteArray clientSig = signWithDigest(m_PrivateKey, EVP_sha384(), clientSigMsg);
    if (clientSig.isEmpty() || clientSig.size() > 65535) {
        cleansePairingKeys();
        return PairState::FAILED;
    }

    QByteArray plainC2S;
    plainC2S.reserve(48 + 2 + clientSig.size());
    plainC2S.append(clientFp);
    const quint16 cSigLen16 = static_cast<quint16>(clientSig.size());
    plainC2S.append(static_cast<char>((cSigLen16 >> 8) & 0xFFu));
    plainC2S.append(static_cast<char>(cSigLen16 & 0xFFu));
    plainC2S.append(clientSig);

    const QByteArray ivC2S = generateRandomBytes(12);
    const QByteArray sealedC2S = sealAes256Gcm(
        kC2S, ivC2S, QByteArray("SDS-PAIR-V2-C2S\0", 16) + hTranscript, plainC2S);
    if (ivC2S.size() != 12 || sealedC2S.isEmpty()) {
        cleansePairingKeys();
        return PairState::FAILED;
    }

    if (m_CancelToken && m_CancelToken->isCancelled()) {
        cleansePairingKeys();
        return PairState::FAILED;
    }

    QSslCertificate confirmPeerCert;
    const QString confirmQuery =
        QStringLiteral("phrase=confirm&iv=") + QString::fromLatin1(ivC2S.toHex()) +
        QStringLiteral("&proof=") + QString::fromLatin1(sealedC2S.toHex());

    QString confirmXml;
    try {
        confirmXml = m_Http.openPairingV2ToString(confirmQuery, REQUEST_TIMEOUT_MS, requireCnsa2, confirmPeerCert);
        NvHTTP::verifyResponseStatus(confirmXml);
    } catch (const std::exception& e) {
        cleansePairingKeys();
        if (m_CancelToken && m_CancelToken->isCancelled()) {
            qInfo() << "/pair-v2 confirm cancelled";
            return PairState::FAILED;
        }
        qWarning() << "/pair-v2 confirm failed:" << e.what();
        return PairState::FAILED;
    }

    if (NvHTTP::getXmlString(confirmXml, QStringLiteral("paired")) != QStringLiteral("1") ||
            !CertPinning::matchesPinned(tlsPeerCert, confirmPeerCert)) {
        cleansePairingKeys();
        return PairState::FAILED;
    }

    const QByteArray ivReceipt = NvHTTP::getXmlStringFromHex(confirmXml, QStringLiteral("iv"));
    const QByteArray sealedReceipt = NvHTTP::getXmlStringFromHex(confirmXml, QStringLiteral("receipt"));
    QByteArray openedReceipt;
    const bool receiptOk = openAes256Gcm(
        kReceipt,
        ivReceipt,
        QByteArray("SDS-PAIR-V2-RECEIPT\0", 20) + hTranscript,
        sealedReceipt,
        openedReceipt);
    cleansePairingKeys();
    if (!receiptOk) {
        qCritical() << "/pair-v2 receipt authentication failed";
        return PairState::FAILED;
    }

    const QByteArray expectedReceipt = QByteArray("SDS-PAIRED-V2\0", 14) + hTranscript;
    if (!constantTimeEq(openedReceipt, expectedReceipt)) {
        qCritical() << "/pair-v2 receipt payload mismatch";
        return PairState::FAILED;
    }

    serverCert = tlsPeerCert;
    return PairState::PAIRED;
}

NvPairingManager::PairState
NvPairingManager::pairLegacy(QString appVersion, QString pin, QSslCertificate& serverCert)
{
    int serverMajorVersion = NvHTTP::parseQuad(appVersion).value(0);
    qInfo() << "Pairing with server generation:" << serverMajorVersion;

    QCryptographicHash::Algorithm hashAlgo;
    int hashLength;
    if (serverMajorVersion >= 7)
    {
        // Gen 7+ uses SHA-256 hashing
        hashAlgo = QCryptographicHash::Sha256;
        hashLength = 32;
    }
    else
    {
        // Prior to Gen 7 uses SHA-1 hashing
        hashAlgo = QCryptographicHash::Sha1;
        hashLength = 20;
    }

    QByteArray salt = generateRandomBytes(16);
    QByteArray saltedPin = saltPin(salt, pin);

    QByteArray aesKey = QCryptographicHash::hash(saltedPin, hashAlgo);
    aesKey.truncate(16);

    QString getCert = m_Http.openConnectionToString(m_Http.m_BaseUrlHttp,
                                                    "pair",
                                                    "devicename=roth&updateState=1&phrase=getservercert&salt=" +
                                                    salt.toHex() + "&clientcert=" + IdentityManager::get()->getCertificate().toHex(),
                                                    0);
    NvHTTP::verifyResponseStatus(getCert);
    if (NvHTTP::getXmlString(getCert, "paired") != "1")
    {
        qCritical() << "Failed pairing at stage #1";
        return PairState::FAILED;
    }

    QByteArray serverCertStr = NvHTTP::getXmlStringFromHex(getCert, "plaincert");
    if (serverCertStr.isEmpty()) {
        qCritical() << "Server likely already pairing";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::ALREADY_IN_PROGRESS;
    }

    QSslCertificate unverifiedServerCert = QSslCertificate(serverCertStr);
    if (unverifiedServerCert.isNull()) {
        Q_ASSERT(!unverifiedServerCert.isNull());

        qCritical() << "Failed to parse plaincert";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    // Pin this cert for TLS until pairing is complete. If successful, we will propagate
    // the cert into the NvComputer object and persist it.
    m_Http.setServerCert(unverifiedServerCert);

    QByteArray randomChallenge = generateRandomBytes(16);
    QByteArray encryptedChallenge = encrypt(randomChallenge, aesKey);
    QString challengeXml = m_Http.openConnectionToString(m_Http.m_BaseUrlHttp,
                                                         "pair",
                                                         "devicename=roth&updateState=1&clientchallenge=" +
                                                         encryptedChallenge.toHex(),
                                                         REQUEST_TIMEOUT_MS);
    NvHTTP::verifyResponseStatus(challengeXml);
    if (NvHTTP::getXmlString(challengeXml, "paired") != "1")
    {
        qCritical() << "Failed pairing at stage #2";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QByteArray challengeResponseData = decrypt(m_Http.getXmlStringFromHex(challengeXml, "challengeresponse"), aesKey);
    if (challengeResponseData.size() < hashLength + 16) {
        qCritical() << "Invalid challengeresponse at stage #2";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QByteArray clientSecretData = generateRandomBytes(16);
    QByteArray challengeResponse;
    QByteArray serverResponse(challengeResponseData.data(), hashLength);

    challengeResponse.append(challengeResponseData.data() + hashLength, 16);
    challengeResponse.append(getSignatureFromCert(m_Cert));
    challengeResponse.append(clientSecretData);

    QByteArray paddedHash = QCryptographicHash::hash(challengeResponse, hashAlgo);
    paddedHash.resize(32);
    QByteArray encryptedChallengeResponseHash = encrypt(paddedHash, aesKey);
    QString respXml = m_Http.openConnectionToString(m_Http.m_BaseUrlHttp,
                                                    "pair",
                                                    "devicename=roth&updateState=1&serverchallengeresp=" +
                                                    encryptedChallengeResponseHash.toHex(),
                                                    REQUEST_TIMEOUT_MS);
    NvHTTP::verifyResponseStatus(respXml);
    if (NvHTTP::getXmlString(respXml, "paired") != "1")
    {
        qCritical() << "Failed pairing at stage #3";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QByteArray pairingSecret = NvHTTP::getXmlStringFromHex(respXml, "pairingsecret");
    if (pairingSecret.size() <= 16) {
        qCritical() << "Invalid pairingsecret at stage #3";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QByteArray serverSecret = pairingSecret.left(16);
    QByteArray serverSignature = pairingSecret.mid(16);

    if (!verifySignature(serverSecret,
                         serverSignature,
                         serverCertStr))
    {
        qCritical() << "MITM detected";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QByteArray expectedResponseData;
    expectedResponseData.append(randomChallenge);
    expectedResponseData.append(getSignatureFromPemCert(serverCertStr));
    expectedResponseData.append(serverSecret);
    if (QCryptographicHash::hash(expectedResponseData, hashAlgo) != serverResponse)
    {
        qCritical() << "Incorrect PIN";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::PIN_WRONG;
    }

    const QByteArray clientSignature = signMessage(clientSecretData);
    if (clientSignature.isEmpty())
    {
        qCritical() << "Failed to sign pairing secret at stage #4";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QByteArray clientPairingSecret;
    clientPairingSecret.append(clientSecretData);
    clientPairingSecret.append(clientSignature);

    QString secretRespXml = m_Http.openConnectionToString(m_Http.m_BaseUrlHttp,
                                                          "pair",
                                                          "devicename=roth&updateState=1&clientpairingsecret=" +
                                                          clientPairingSecret.toHex(),
                                                          REQUEST_TIMEOUT_MS);
    NvHTTP::verifyResponseStatus(secretRespXml);
    if (NvHTTP::getXmlString(secretRespXml, "paired") != "1")
    {
        qCritical() << "Failed pairing at stage #4";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    QString pairChallengeXml = m_Http.openConnectionToString(m_Http.m_BaseUrlHttps,
                                                             "pair",
                                                             "devicename=roth&updateState=1&phrase=pairchallenge",
                                                             REQUEST_TIMEOUT_MS);
    NvHTTP::verifyResponseStatus(pairChallengeXml);
    if (NvHTTP::getXmlString(pairChallengeXml, "paired") != "1")
    {
        qCritical() << "Failed pairing at stage #5";
        m_Http.openConnectionToString(m_Http.m_BaseUrlHttp, "unpair", nullptr, REQUEST_TIMEOUT_MS);
        return PairState::FAILED;
    }

    serverCert = std::move(unverifiedServerCert);
    return PairState::PAIRED;
}
