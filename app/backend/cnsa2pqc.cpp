#include "cnsa2pqc.h"

#include <QCryptographicHash>
#include <QXmlStreamReader>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#endif

namespace {

constexpr const char kCnsa2Suite[] =
    "CNSA-2.0-MLKEM1024-X25519-MLDSA87-ED25519-SLHDSA256F-AES256GCM-SHA384";
constexpr std::size_t kSha384Len = 48;
constexpr std::size_t kMlKem1024PkLen = 1568;
constexpr std::size_t kMlKem1024CtLen = 1568;
constexpr std::size_t kX25519PkLen = 32;
constexpr std::size_t kMlDsa87PkLen = 2592;
constexpr std::size_t kMlDsa87SigLen = 4627;
constexpr std::size_t kEd25519PkLen = 32;
constexpr std::size_t kEd25519SigLen = 64;
constexpr std::size_t kSlhDsaPkLen = 64;
constexpr std::size_t kSlhDsaSigLen = 49856;
constexpr std::size_t kSharedSecretLen = 32;

bool hexNibble(QChar ch, std::uint8_t& out)
{
    const ushort u = ch.unicode();
    if (u >= '0' && u <= '9') {
        out = static_cast<std::uint8_t>(u - '0');
        return true;
    }
    if (u >= 'a' && u <= 'f') {
        out = static_cast<std::uint8_t>(10 + (u - 'a'));
        return true;
    }
    if (u >= 'A' && u <= 'F') {
        out = static_cast<std::uint8_t>(10 + (u - 'A'));
        return true;
    }
    return false;
}

bool decodeStrictHex(const QString& hex, std::size_t expectedBytes, QByteArray& out)
{
    if (static_cast<std::size_t>(hex.size()) != expectedBytes * 2) {
        return false;
    }
    QByteArray buf(static_cast<int>(expectedBytes), Qt::Uninitialized);
    for (std::size_t i = 0; i < expectedBytes; ++i) {
        std::uint8_t hi = 0;
        std::uint8_t lo = 0;
        if (!hexNibble(hex.at(static_cast<int>(i * 2)), hi) ||
            !hexNibble(hex.at(static_cast<int>(i * 2 + 1)), lo)) {
            return false;
        }
        buf[static_cast<int>(i)] = static_cast<char>((hi << 4) | lo);
    }
    out = buf;
    return true;
}

bool splitAndDecodePair(const QString& combined,
                        std::size_t firstExpectedBytes,
                        std::size_t secondExpectedBytes,
                        QByteArray& firstOut,
                        QByteArray& secondOut)
{
    const int sep = combined.indexOf(QLatin1Char(':'));
    if (sep <= 0 || sep + 1 >= combined.size() || combined.indexOf(QLatin1Char(':'), sep + 1) != -1) {
        return false;
    }
    return decodeStrictHex(combined.left(sep), firstExpectedBytes, firstOut) &&
           decodeStrictHex(combined.mid(sep + 1), secondExpectedBytes, secondOut);
}

bool constantTimeEqual(const char* a, const char* b, std::size_t len)
{
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
    return CRYPTO_memcmp(a, b, len) == 0;
#else
    unsigned char diff = 0;
    for (std::size_t i = 0; i < len; ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
#endif
}

#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)

constexpr char kHybridSigDomain[] = "sds-cnsa2-hybrid-sig-v2";
constexpr std::size_t kHybridSigDomainLen = sizeof(kHybridSigDomain); // 24 bytes including NUL
constexpr char kSlhDsaContext[] = "sds-cnsa2-root-v2";
constexpr std::size_t kSlhDsaContextLen = sizeof(kSlhDsaContext) - 1; // 17 bytes, no NUL
constexpr char kHybridKemSalt[] = "sds-cnsa2-hybrid-kem-v2";
constexpr std::size_t kHybridKemSaltLen = sizeof(kHybridKemSalt) - 1;
constexpr char kHybridKemInfo[] = "ML-KEM-1024+X25519";
constexpr std::size_t kHybridKemInfoLen = sizeof(kHybridKemInfo) - 1;
constexpr char kSessionKemSalt[] = "sds-cnsa2-session-kem-v2";
constexpr std::size_t kSessionKemSaltLen = sizeof(kSessionKemSalt) - 1;

struct EvpPkeyDeleter
{
    void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
};
struct EvpPkeyCtxDeleter
{
    void operator()(EVP_PKEY_CTX* p) const noexcept { EVP_PKEY_CTX_free(p); }
};
struct EvpMdCtxDeleter
{
    void operator()(EVP_MD_CTX* p) const noexcept { EVP_MD_CTX_free(p); }
};
struct EvpKdfDeleter
{
    void operator()(EVP_KDF* p) const noexcept { EVP_KDF_free(p); }
};
struct EvpKdfCtxDeleter
{
    void operator()(EVP_KDF_CTX* p) const noexcept { EVP_KDF_CTX_free(p); }
};

using PkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using MdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;
using KdfPtr = std::unique_ptr<EVP_KDF, EvpKdfDeleter>;
using KdfCtxPtr = std::unique_ptr<EVP_KDF_CTX, EvpKdfCtxDeleter>;

class SecretBuffer
{
public:
    SecretBuffer() = default;
    explicit SecretBuffer(std::size_t n) : m_data(n, 0) {}
    SecretBuffer(const SecretBuffer&) = delete;
    SecretBuffer& operator=(const SecretBuffer&) = delete;
    ~SecretBuffer() { cleanse(); }

    void resize(std::size_t n) { m_data.resize(n); }
    void reserve(std::size_t n) { m_data.reserve(n); }
    std::size_t size() const { return m_data.size(); }
    bool empty() const { return m_data.empty(); }
    std::uint8_t* data() { return m_data.data(); }
    const std::uint8_t* data() const { return m_data.data(); }

    void append(const void* ptr, std::size_t len)
    {
        if (len == 0) {
            return;
        }
        const auto* bytes = static_cast<const std::uint8_t*>(ptr);
        m_data.insert(m_data.end(), bytes, bytes + len);
    }

    void cleanse() noexcept
    {
        if (!m_data.empty()) {
            OPENSSL_cleanse(m_data.data(), m_data.size());
            m_data.clear();
        }
    }

private:
    std::vector<std::uint8_t> m_data;
};

bool verifyRawSignature(const char* alg,
                        const QByteArray& pubKey,
                        const std::uint8_t* message,
                        std::size_t messageLen,
                        const QByteArray& signature,
                        const char* contextString = nullptr,
                        std::size_t contextLen = 0)
{
    if (pubKey.isEmpty() || signature.isEmpty() || message == nullptr) {
        return false;
    }

    PkeyPtr pkey(EVP_PKEY_new_raw_public_key_ex(
        nullptr,
        alg,
        nullptr,
        reinterpret_cast<const unsigned char*>(pubKey.constData()),
        static_cast<std::size_t>(pubKey.size())));
    if (!pkey) {
        return false;
    }

    MdCtxPtr mctx(EVP_MD_CTX_new());
    if (!mctx) {
        return false;
    }

    OSSL_PARAM params[2] = {OSSL_PARAM_END, OSSL_PARAM_END};
    const OSSL_PARAM* paramPtr = nullptr;
    if (contextString != nullptr) {
        params[0] = OSSL_PARAM_construct_octet_string(
            OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<char*>(contextString),
            contextLen);
        params[1] = OSSL_PARAM_construct_end();
        paramPtr = params;
    }

    if (EVP_DigestVerifyInit_ex(mctx.get(), nullptr, nullptr, nullptr, nullptr, pkey.get(), paramPtr) != 1) {
        return false;
    }

    return EVP_DigestVerify(
               mctx.get(),
               reinterpret_cast<const unsigned char*>(signature.constData()),
               static_cast<std::size_t>(signature.size()),
               message,
               messageLen) == 1;
}

bool hkdfSha384(const std::uint8_t* ikm,
                std::size_t ikmLen,
                const void* salt,
                std::size_t saltLen,
                const void* info,
                std::size_t infoLen,
                std::uint8_t* out,
                std::size_t outLen)
{
    if (ikm == nullptr || ikmLen == 0 || out == nullptr || outLen == 0) {
        return false;
    }

    KdfPtr kdf(EVP_KDF_fetch(nullptr, "HKDF", nullptr));
    if (!kdf) {
        return false;
    }
    KdfCtxPtr kctx(EVP_KDF_CTX_new(kdf.get()));
    if (!kctx) {
        return false;
    }

    char digestName[] = "SHA384";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digestName, 0),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<std::uint8_t*>(ikm), ikmLen),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<void*>(salt), saltLen),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<void*>(info), infoLen),
        OSSL_PARAM_construct_end()
    };

    return EVP_KDF_derive(kctx.get(), out, outLen, params) == 1;
}

#endif

} // namespace

namespace Cnsa2Pqc {

bool isRuntimeSupported()
{
#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
    static std::once_flag once;
    static bool supported = false;
    std::call_once(once, []() {
        bool ok = true;
        for (const char* alg : {"ML-KEM-1024", "X25519", "ML-DSA-87", "ED25519", "SLH-DSA-SHA2-256f"}) {
            EVP_KEYMGMT* km = EVP_KEYMGMT_fetch(nullptr, alg, nullptr);
            ok = ok && (km != nullptr);
            EVP_KEYMGMT_free(km);
        }
        supported = ok;
    });
    return supported;
#else
    return false;
#endif
}

ManifestParseStatus parseAndVerifyManifest(const QString& serverInfoXml,
                                             const QSslCertificate& pinnedCert,
                                             VerifiedPqcManifest& out,
                                             QString* outError)
{
    out = VerifiedPqcManifest{};
    auto fail = [outError](const QString& reason) -> ManifestParseStatus {
        if (outError != nullptr) {
            *outError = reason;
        }
        return ManifestParseStatus::Invalid;
    };

    if (serverInfoXml.trimmed().isEmpty()) {
        return ManifestParseStatus::NotPresent;
    }

    QString suite;
    QString certSha384Str;
    QString kemPkStr;
    QString sigPkStr;
    QString slhPkStr;
    QString hybridSigStr;
    QString slhSigStr;

    bool seenSuite = false;
    bool seenCertSha384 = false;
    bool seenKemPk = false;
    bool seenSigPk = false;
    bool seenSlhPk = false;
    bool seenHybridSig = false;
    bool seenSlhSig = false;
    bool duplicateTag = false;

    QXmlStreamReader reader(serverInfoXml);
    int depth = 0;
    while (!reader.atEnd()) {
        const auto token = reader.readNext();
        if (token == QXmlStreamReader::StartElement) {
            ++depth;
            if (depth == 2) {
                const auto name = reader.name();
                if (name == QLatin1String("sdsCnsa2Suite")) {
                    if (seenSuite) {
                        duplicateTag = true;
                        break;
                    }
                    seenSuite = true;
                    suite = reader.readElementText();
                    --depth;
                } else if (name == QLatin1String("sdsPqcCertSha384")) {
                    if (seenCertSha384) {
                        duplicateTag = true;
                        break;
                    }
                    seenCertSha384 = true;
                    certSha384Str = reader.readElementText();
                    --depth;
                } else if (name == QLatin1String("sdsPqcKemPk")) {
                    if (seenKemPk) {
                        duplicateTag = true;
                        break;
                    }
                    seenKemPk = true;
                    kemPkStr = reader.readElementText();
                    --depth;
                } else if (name == QLatin1String("sdsPqcSigPk")) {
                    if (seenSigPk) {
                        duplicateTag = true;
                        break;
                    }
                    seenSigPk = true;
                    sigPkStr = reader.readElementText();
                    --depth;
                } else if (name == QLatin1String("sdsSlhDsaPk")) {
                    if (seenSlhPk) {
                        duplicateTag = true;
                        break;
                    }
                    seenSlhPk = true;
                    slhPkStr = reader.readElementText();
                    --depth;
                } else if (name == QLatin1String("sdsPqcHybridSig")) {
                    if (seenHybridSig) {
                        duplicateTag = true;
                        break;
                    }
                    seenHybridSig = true;
                    hybridSigStr = reader.readElementText();
                    --depth;
                } else if (name == QLatin1String("sdsPqcSlhSig")) {
                    if (seenSlhSig) {
                        duplicateTag = true;
                        break;
                    }
                    seenSlhSig = true;
                    slhSigStr = reader.readElementText();
                    --depth;
                }
            }
        } else if (token == QXmlStreamReader::EndElement) {
            --depth;
        }
    }

    const bool anyManifestField = !certSha384Str.isEmpty() || !kemPkStr.isEmpty() || !sigPkStr.isEmpty() ||
                                  !slhPkStr.isEmpty() || !hybridSigStr.isEmpty() || !slhSigStr.isEmpty();

    if (duplicateTag) {
        return fail(QStringLiteral("Duplicate PQC manifest elements"));
    }
    if (reader.hasError()) {
        if (!anyManifestField && !seenCertSha384 && !seenKemPk && !seenSigPk &&
            !seenSlhPk && !seenHybridSig && !seenSlhSig) {
            return ManifestParseStatus::NotPresent;
        }
        return fail(QStringLiteral("Malformed PQC manifest XML"));
    }

    if (!anyManifestField) {
        if (seenCertSha384 || seenKemPk || seenSigPk || seenSlhPk || seenHybridSig || seenSlhSig) {
            return fail(QStringLiteral("Incomplete empty PQC manifest tags"));
        }
        return ManifestParseStatus::NotPresent;
    }

    if (certSha384Str.isEmpty() || kemPkStr.isEmpty() || sigPkStr.isEmpty() ||
        slhPkStr.isEmpty() || hybridSigStr.isEmpty() || slhSigStr.isEmpty()) {
        return fail(QStringLiteral("Incomplete PQC manifest"));
    }

    if (!isRuntimeSupported()) {
        return fail(QStringLiteral("Host sent a PQC manifest but OpenSSL lacks required PQC algorithms"));
    }

    if (suite != QLatin1String(kCnsa2Suite)) {
        return fail(QStringLiteral("Unsupported CNSA 2.0 suite in PQC manifest"));
    }

    if (pinnedCert.isNull()) {
        return fail(QStringLiteral("Missing pinned server certificate"));
    }

    VerifiedPqcManifest candidate;
    QByteArray mlDsaSig;
    QByteArray ed25519Sig;
    QByteArray slhDsaSig;

    if (!decodeStrictHex(certSha384Str, kSha384Len, candidate.certSha384) ||
        !splitAndDecodePair(kemPkStr, kMlKem1024PkLen, kX25519PkLen, candidate.mlKem1024Pk, candidate.x25519Pk) ||
        !splitAndDecodePair(sigPkStr, kMlDsa87PkLen, kEd25519PkLen, candidate.mlDsa87Pk, candidate.ed25519Pk) ||
        !decodeStrictHex(slhPkStr, kSlhDsaPkLen, candidate.slhDsaPk) ||
        !splitAndDecodePair(hybridSigStr, kMlDsa87SigLen, kEd25519SigLen, mlDsaSig, ed25519Sig) ||
        !decodeStrictHex(slhSigStr, kSlhDsaSigLen, slhDsaSig)) {
        return fail(QStringLiteral("Invalid hex or field length in PQC manifest"));
    }

    const QByteArray der = pinnedCert.toDer();
    if (der.isEmpty()) {
        return fail(QStringLiteral("Empty pinned server certificate DER"));
    }
    const QByteArray expectedSha384 = QCryptographicHash::hash(der, QCryptographicHash::Sha384);
    if (expectedSha384.size() != static_cast<int>(kSha384Len) ||
        !constantTimeEqual(candidate.certSha384.constData(), expectedSha384.constData(), kSha384Len)) {
        return fail(QStringLiteral("PQC manifest certificate SHA-384 mismatch"));
    }

#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
    const QByteArray payloadUtf8 = (suite + QLatin1Char(':') +
                                    certSha384Str + QLatin1Char(':') +
                                    kemPkStr + QLatin1Char(':') +
                                    sigPkStr + QLatin1Char(':') +
                                    slhPkStr).toUtf8();

    std::vector<std::uint8_t> domainMsg;
    domainMsg.reserve(kHybridSigDomainLen + static_cast<std::size_t>(payloadUtf8.size()));
    domainMsg.insert(domainMsg.end(),
                     reinterpret_cast<const std::uint8_t*>(kHybridSigDomain),
                     reinterpret_cast<const std::uint8_t*>(kHybridSigDomain) + kHybridSigDomainLen);
    domainMsg.insert(domainMsg.end(),
                     reinterpret_cast<const std::uint8_t*>(payloadUtf8.constData()),
                     reinterpret_cast<const std::uint8_t*>(payloadUtf8.constData()) + payloadUtf8.size());

    if (!verifyRawSignature("ML-DSA-87", candidate.mlDsa87Pk, domainMsg.data(), domainMsg.size(), mlDsaSig) ||
        !verifyRawSignature("ED25519", candidate.ed25519Pk, domainMsg.data(), domainMsg.size(), ed25519Sig)) {
        return fail(QStringLiteral("PQC manifest hybrid signature verification failed"));
    }

    if (!verifyRawSignature("SLH-DSA-SHA2-256f",
                            candidate.slhDsaPk,
                            reinterpret_cast<const std::uint8_t*>(payloadUtf8.constData()),
                            static_cast<std::size_t>(payloadUtf8.size()),
                            slhDsaSig,
                            kSlhDsaContext,
                            kSlhDsaContextLen)) {
        return fail(QStringLiteral("PQC manifest SLH-DSA signature verification failed"));
    }

    out = std::move(candidate);
    if (outError != nullptr) {
        outError->clear();
    }
    return ManifestParseStatus::Verified;
#else
    return fail(QStringLiteral("Host sent a PQC manifest but OpenSSL lacks required PQC algorithms"));
#endif
}

bool encapsulateSessionKem(const VerifiedPqcManifest& manifest,
                           const QByteArray& rawRikey32,
                           const QByteArray& rikeyHexAscii,
                           QString& outSdsKemCt,
                           QByteArray& outCombinedKey32)
{
    outSdsKemCt.clear();
    outCombinedKey32.clear();

#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
    if (!isRuntimeSupported() ||
        rawRikey32.size() != static_cast<int>(kSharedSecretLen) ||
        rikeyHexAscii.size() != static_cast<int>(kSharedSecretLen * 2) ||
        manifest.mlKem1024Pk.size() != static_cast<int>(kMlKem1024PkLen) ||
        manifest.x25519Pk.size() != static_cast<int>(kX25519PkLen)) {
        return false;
    }

    PkeyPtr peerMlKem(EVP_PKEY_new_raw_public_key_ex(
        nullptr,
        "ML-KEM-1024",
        nullptr,
        reinterpret_cast<const unsigned char*>(manifest.mlKem1024Pk.constData()),
        static_cast<std::size_t>(manifest.mlKem1024Pk.size())));
    PkeyPtr peerX25519(EVP_PKEY_new_raw_public_key_ex(
        nullptr,
        "X25519",
        nullptr,
        reinterpret_cast<const unsigned char*>(manifest.x25519Pk.constData()),
        static_cast<std::size_t>(manifest.x25519Pk.size())));
    if (!peerMlKem || !peerX25519) {
        return false;
    }

    PkeyCtxPtr encCtx(EVP_PKEY_CTX_new_from_pkey(nullptr, peerMlKem.get(), nullptr));
    if (!encCtx || EVP_PKEY_encapsulate_init(encCtx.get(), nullptr) != 1) {
        return false;
    }
    std::size_t ctLen = 0;
    std::size_t mlSsLen = 0;
    if (EVP_PKEY_encapsulate(encCtx.get(), nullptr, &ctLen, nullptr, &mlSsLen) != 1 ||
        ctLen != kMlKem1024CtLen ||
        mlSsLen != kSharedSecretLen) {
        return false;
    }
    QByteArray mlCt(static_cast<int>(ctLen), Qt::Uninitialized);
    SecretBuffer mlSs(mlSsLen);
    if (EVP_PKEY_encapsulate(encCtx.get(),
                             reinterpret_cast<unsigned char*>(mlCt.data()),
                             &ctLen,
                             mlSs.data(),
                             &mlSsLen) != 1 ||
        ctLen != kMlKem1024CtLen ||
        mlSsLen != kSharedSecretLen) {
        return false;
    }

    PkeyPtr ephX25519(EVP_PKEY_Q_keygen(nullptr, nullptr, "X25519"));
    if (!ephX25519) {
        return false;
    }
    std::size_t ephPubLen = 0;
    if (EVP_PKEY_get_raw_public_key(ephX25519.get(), nullptr, &ephPubLen) != 1 || ephPubLen != kX25519PkLen) {
        return false;
    }
    QByteArray ephPub(static_cast<int>(ephPubLen), Qt::Uninitialized);
    if (EVP_PKEY_get_raw_public_key(ephX25519.get(),
                                    reinterpret_cast<unsigned char*>(ephPub.data()),
                                    &ephPubLen) != 1 ||
        ephPubLen != kX25519PkLen) {
        return false;
    }

    PkeyCtxPtr dctx(EVP_PKEY_CTX_new_from_pkey(nullptr, ephX25519.get(), nullptr));
    if (!dctx || EVP_PKEY_derive_init(dctx.get()) != 1 || EVP_PKEY_derive_set_peer(dctx.get(), peerX25519.get()) != 1) {
        return false;
    }
    std::size_t xSsLen = 0;
    if (EVP_PKEY_derive(dctx.get(), nullptr, &xSsLen) != 1 || xSsLen != kSharedSecretLen) {
        return false;
    }
    SecretBuffer xSs(xSsLen);
    if (EVP_PKEY_derive(dctx.get(), xSs.data(), &xSsLen) != 1 || xSsLen != kSharedSecretLen) {
        return false;
    }

    SecretBuffer ikmKem;
    ikmKem.reserve(mlSs.size() + xSs.size() + static_cast<std::size_t>(mlCt.size()) +
                   static_cast<std::size_t>(ephPub.size()) + static_cast<std::size_t>(manifest.mlKem1024Pk.size()) +
                   static_cast<std::size_t>(manifest.x25519Pk.size()));
    ikmKem.append(mlSs.data(), mlSs.size());
    ikmKem.append(xSs.data(), xSs.size());
    ikmKem.append(mlCt.constData(), static_cast<std::size_t>(mlCt.size()));
    ikmKem.append(ephPub.constData(), static_cast<std::size_t>(ephPub.size()));
    ikmKem.append(manifest.mlKem1024Pk.constData(), static_cast<std::size_t>(manifest.mlKem1024Pk.size()));
    ikmKem.append(manifest.x25519Pk.constData(), static_cast<std::size_t>(manifest.x25519Pk.size()));

    SecretBuffer kemSs(kSharedSecretLen);
    if (!hkdfSha384(ikmKem.data(),
                    ikmKem.size(),
                    kHybridKemSalt,
                    kHybridKemSaltLen,
                    kHybridKemInfo,
                    kHybridKemInfoLen,
                    kemSs.data(),
                    kemSs.size())) {
        return false;
    }

    SecretBuffer ikmSession;
    ikmSession.reserve(kemSs.size() + static_cast<std::size_t>(rawRikey32.size()));
    ikmSession.append(kemSs.data(), kemSs.size());
    ikmSession.append(rawRikey32.constData(), static_cast<std::size_t>(rawRikey32.size()));

    QByteArray combined(static_cast<int>(kSharedSecretLen), Qt::Uninitialized);
    if (!hkdfSha384(ikmSession.data(),
                    ikmSession.size(),
                    kSessionKemSalt,
                    kSessionKemSaltLen,
                    rikeyHexAscii.constData(),
                    static_cast<std::size_t>(rikeyHexAscii.size()),
                    reinterpret_cast<std::uint8_t*>(combined.data()),
                    kSharedSecretLen)) {
        OPENSSL_cleanse(combined.data(), static_cast<std::size_t>(combined.size()));
        return false;
    }

    outSdsKemCt = QString::fromLatin1(mlCt.toHex() + ':' + ephPub.toHex());
    outCombinedKey32 = std::move(combined);
    return true;
#else
    Q_UNUSED(manifest);
    Q_UNUSED(rawRikey32);
    Q_UNUSED(rikeyHexAscii);
    return false;
#endif
}

}
