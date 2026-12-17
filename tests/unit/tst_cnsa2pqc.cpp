#include <QtTest>
#include <QCryptographicHash>
#include <QHostAddress>
#include <QSettings>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslServer>
#include <QSslSocket>
#include <QTemporaryDir>
#include <QUuid>
#include <QUrl>
#include <QUrlQuery>

#include <cstring>
#include <memory>
#include <vector>

#include <Limelight.h>
#include <openssl/evp.h>
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#endif

#include "backend/certpinning.h"
#include "backend/cnsa2pqc.h"
#ifdef Q_OS_DARWIN
#include "backend/keychain_mac.h"
#endif
#include "backend/nvhttp.h"
#include "testcerts.h"
#include "tests.h"

namespace {

constexpr const char kSuite[] =
    "CNSA-2.0-MLKEM1024-X25519-MLDSA87-ED25519-SLHDSA256F-AES256GCM-SHA384";

bool opensslSupportsPqc()
{
#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
    for (const char* alg : {"ML-KEM-1024", "X25519", "ML-DSA-87", "ED25519", "SLH-DSA-SHA2-256f"}) {
        EVP_KEYMGMT* km = EVP_KEYMGMT_fetch(nullptr, alg, nullptr);
        const bool ok = (km != nullptr);
        EVP_KEYMGMT_free(km);
        if (!ok) {
            return false;
        }
    }
    return true;
#else
    return false;
#endif
}

#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)

struct KeyDeleter { void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); } };
struct CtxDeleter { void operator()(EVP_PKEY_CTX* p) const noexcept { EVP_PKEY_CTX_free(p); } };
struct MdDeleter { void operator()(EVP_MD_CTX* p) const noexcept { EVP_MD_CTX_free(p); } };
struct KdfDeleter { void operator()(EVP_KDF* p) const noexcept { EVP_KDF_free(p); } };
struct KdfCtxDeleter { void operator()(EVP_KDF_CTX* p) const noexcept { EVP_KDF_CTX_free(p); } };

using KeyPtr = std::unique_ptr<EVP_PKEY, KeyDeleter>;
using CtxPtr = std::unique_ptr<EVP_PKEY_CTX, CtxDeleter>;
using MdPtr = std::unique_ptr<EVP_MD_CTX, MdDeleter>;
using KdfPtr = std::unique_ptr<EVP_KDF, KdfDeleter>;
using KdfCtxPtr = std::unique_ptr<EVP_KDF_CTX, KdfCtxDeleter>;

struct HostPqcIdentity
{
    KeyPtr kemMl;
    KeyPtr kemX;
    KeyPtr sigMl;
    KeyPtr sigEd;
    KeyPtr slh;

    QByteArray kemMlPk;
    QByteArray kemXPk;
    QByteArray sigMlPk;
    QByteArray sigEdPk;
    QByteArray slhPk;
};

QByteArray rawPublicKey(EVP_PKEY* pkey)
{
    size_t len = 0;
    if (pkey == nullptr || EVP_PKEY_get_raw_public_key(pkey, nullptr, &len) != 1 || len == 0) {
        return {};
    }
    QByteArray out(static_cast<int>(len), Qt::Uninitialized);
    if (EVP_PKEY_get_raw_public_key(pkey, reinterpret_cast<unsigned char*>(out.data()), &len) != 1) {
        return {};
    }
    out.resize(static_cast<int>(len));
    return out;
}

QByteArray signRaw(EVP_PKEY* sk, const QByteArray& msg, const char* context = nullptr)
{
    MdPtr mctx(EVP_MD_CTX_new());
    if (!mctx) {
        return {};
    }
    OSSL_PARAM params[2] = {OSSL_PARAM_END, OSSL_PARAM_END};
    const OSSL_PARAM* paramPtr = nullptr;
    if (context != nullptr) {
        params[0] = OSSL_PARAM_construct_octet_string(
            OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<char*>(context),
            std::strlen(context));
        params[1] = OSSL_PARAM_construct_end();
        paramPtr = params;
    }
    if (EVP_DigestSignInit_ex(mctx.get(), nullptr, nullptr, nullptr, nullptr, sk, paramPtr) != 1) {
        return {};
    }
    size_t sigLen = 0;
    if (EVP_DigestSign(mctx.get(), nullptr, &sigLen,
                       reinterpret_cast<const unsigned char*>(msg.constData()),
                       static_cast<size_t>(msg.size())) != 1) {
        return {};
    }
    QByteArray sig(static_cast<int>(sigLen), Qt::Uninitialized);
    if (EVP_DigestSign(mctx.get(), reinterpret_cast<unsigned char*>(sig.data()), &sigLen,
                       reinterpret_cast<const unsigned char*>(msg.constData()),
                       static_cast<size_t>(msg.size())) != 1) {
        return {};
    }
    sig.resize(static_cast<int>(sigLen));
    return sig;
}

QByteArray hkdfSha384Test(const QByteArray& ikm, const QByteArray& salt, const QByteArray& info, size_t outLen)
{
    KdfPtr kdf(EVP_KDF_fetch(nullptr, "HKDF", nullptr));
    KdfCtxPtr ctx(kdf ? EVP_KDF_CTX_new(kdf.get()) : nullptr);
    if (!ctx) {
        return {};
    }
    char digestName[] = "SHA384";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digestName, 0),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<char*>(ikm.constData()), static_cast<size_t>(ikm.size())),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<char*>(salt.constData()), static_cast<size_t>(salt.size())),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<char*>(info.constData()), static_cast<size_t>(info.size())),
        OSSL_PARAM_construct_end()
    };
    QByteArray out(static_cast<int>(outLen), Qt::Uninitialized);
    if (EVP_KDF_derive(ctx.get(), reinterpret_cast<unsigned char*>(out.data()), outLen, params) != 1) {
        return {};
    }
    return out;
}

HostPqcIdentity generateHostIdentity()
{
    HostPqcIdentity id;
    id.kemMl.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ML-KEM-1024"));
    id.kemX.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "X25519"));
    id.sigMl.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ML-DSA-87"));
    id.sigEd.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
    id.slh.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "SLH-DSA-SHA2-256f"));

    id.kemMlPk = rawPublicKey(id.kemMl.get());
    id.kemXPk = rawPublicKey(id.kemX.get());
    id.sigMlPk = rawPublicKey(id.sigMl.get());
    id.sigEdPk = rawPublicKey(id.sigEd.get());
    id.slhPk = rawPublicKey(id.slh.get());
    return id;
}

struct ManifestXmlParts
{
    QString suite;
    QString certSha384;
    QString kemPk;
    QString sigPk;
    QString slhPk;
    QString hybridSig;
    QString slhSig;

    QString toXml() const
    {
        auto tag = [](const QString& name, const QString& val) {
            return val.isNull() ? QString() : QStringLiteral("<%1>%2</%1>").arg(name, val);
        };
        return QStringLiteral("<root status_code=\"200\"><sdsGcmAad>1</sdsGcmAad><sdsChannelKdf>1</sdsChannelKdf>") +
               tag(QStringLiteral("sdsCnsa2Suite"), suite) +
               tag(QStringLiteral("sdsPqcCertSha384"), certSha384) +
               tag(QStringLiteral("sdsPqcKemPk"), kemPk) +
               tag(QStringLiteral("sdsPqcSigPk"), sigPk) +
               tag(QStringLiteral("sdsSlhDsaPk"), slhPk) +
               tag(QStringLiteral("sdsPqcHybridSig"), hybridSig) +
               tag(QStringLiteral("sdsPqcSlhSig"), slhSig) +
               QStringLiteral("</root>");
    }
};

ManifestXmlParts buildSignedManifest(const HostPqcIdentity& id,
                                     const QSslCertificate& cert,
                                     bool uppercaseHex = true,
                                     const char* slhContext = "sds-cnsa2-root-v2")
{
    auto fmtHex = [uppercaseHex](const QByteArray& bytes) {
        const QByteArray hex = bytes.toHex();
        return QString::fromLatin1(uppercaseHex ? hex.toUpper() : hex);
    };

    ManifestXmlParts p;
    p.suite = QLatin1String(kSuite);
    p.certSha384 = fmtHex(QCryptographicHash::hash(cert.toDer(), QCryptographicHash::Sha384));
    p.kemPk = fmtHex(id.kemMlPk) + QLatin1Char(':') + fmtHex(id.kemXPk);
    p.sigPk = fmtHex(id.sigMlPk) + QLatin1Char(':') + fmtHex(id.sigEdPk);
    p.slhPk = fmtHex(id.slhPk);

    const QByteArray payload = (p.suite + QLatin1Char(':') + p.certSha384 + QLatin1Char(':') +
                                p.kemPk + QLatin1Char(':') + p.sigPk + QLatin1Char(':') + p.slhPk).toUtf8();
    const char domainStr[] = "sds-cnsa2-hybrid-sig-v2";
    QByteArray domainMsg(domainStr, sizeof(domainStr)); // includes trailing NUL
    domainMsg.append(payload);

    const QByteArray mlSig = signRaw(id.sigMl.get(), domainMsg);
    const QByteArray edSig = signRaw(id.sigEd.get(), domainMsg);
    const QByteArray slhSig = signRaw(id.slh.get(), payload, slhContext);

    p.hybridSig = fmtHex(mlSig) + QLatin1Char(':') + fmtHex(edSig);
    p.slhSig = fmtHex(slhSig);
    return p;
}

QByteArray serverDecapsulateCombinedKey(const HostPqcIdentity& id,
                                        const QString& sdsKemCt,
                                        const QByteArray& rawRikey32,
                                        const QByteArray& rikeyHexAscii)
{
    const int sep = sdsKemCt.indexOf(QLatin1Char(':'));
    if (sep <= 0) {
        return {};
    }
    const QByteArray mlCt = QByteArray::fromHex(sdsKemCt.left(sep).toLatin1());
    const QByteArray ephPub = QByteArray::fromHex(sdsKemCt.mid(sep + 1).toLatin1());

    CtxPtr decCtx(EVP_PKEY_CTX_new_from_pkey(nullptr, id.kemMl.get(), nullptr));
    if (!decCtx || EVP_PKEY_decapsulate_init(decCtx.get(), nullptr) != 1) {
        return {};
    }
    size_t mlSsLen = 0;
    if (EVP_PKEY_decapsulate(decCtx.get(), nullptr, &mlSsLen,
                             reinterpret_cast<const unsigned char*>(mlCt.constData()),
                             static_cast<size_t>(mlCt.size())) != 1) {
        return {};
    }
    QByteArray mlSs(static_cast<int>(mlSsLen), Qt::Uninitialized);
    if (EVP_PKEY_decapsulate(decCtx.get(), reinterpret_cast<unsigned char*>(mlSs.data()), &mlSsLen,
                             reinterpret_cast<const unsigned char*>(mlCt.constData()),
                             static_cast<size_t>(mlCt.size())) != 1) {
        return {};
    }
    mlSs.resize(static_cast<int>(mlSsLen));

    KeyPtr peerEph(EVP_PKEY_new_raw_public_key_ex(
        nullptr, "X25519", nullptr,
        reinterpret_cast<const unsigned char*>(ephPub.constData()),
        static_cast<size_t>(ephPub.size())));
    CtxPtr dctx(peerEph ? EVP_PKEY_CTX_new_from_pkey(nullptr, id.kemX.get(), nullptr) : nullptr);
    if (!dctx || EVP_PKEY_derive_init(dctx.get()) != 1 || EVP_PKEY_derive_set_peer(dctx.get(), peerEph.get()) != 1) {
        return {};
    }
    size_t xSsLen = 0;
    if (EVP_PKEY_derive(dctx.get(), nullptr, &xSsLen) != 1) {
        return {};
    }
    QByteArray xSs(static_cast<int>(xSsLen), Qt::Uninitialized);
    if (EVP_PKEY_derive(dctx.get(), reinterpret_cast<unsigned char*>(xSs.data()), &xSsLen) != 1) {
        return {};
    }
    xSs.resize(static_cast<int>(xSsLen));

    QByteArray ikmKem = mlSs + xSs + mlCt + ephPub + id.kemMlPk + id.kemXPk;
    const QByteArray kemSs = hkdfSha384Test(ikmKem,
                                            QByteArrayLiteral("sds-cnsa2-hybrid-kem-v2"),
                                            QByteArrayLiteral("ML-KEM-1024+X25519"),
                                            32);
    const QByteArray ikmSession = kemSs + rawRikey32;
    return hkdfSha384Test(ikmSession,
                          QByteArrayLiteral("sds-cnsa2-session-kem-v2"),
                          rikeyHexAscii,
                          32);
}

QByteArray flipFirstHexByte(const QString& hex)
{
    QString copy = hex;
    copy[0] = (copy[0] == QLatin1Char('0')) ? QLatin1Char('1') : QLatin1Char('0');
    return copy.toUtf8();
}

#endif

} // namespace

class TestCnsa2Pqc : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY(m_Profile.isValid());
        QCoreApplication::setOrganizationName("SecureDesktopStreamTests");
        QCoreApplication::setApplicationName(QUuid::createUuid().toString(QUuid::WithoutBraces));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_Profile.path());
#ifdef Q_OS_DARWIN
        QSettings settings;
        m_Service = Keychain::identityServiceForProfile(settings.fileName());
#endif
    }

    void cleanupTestCase()
    {
#ifdef Q_OS_DARWIN
        QString error;
        QVERIFY(Keychain::remove(m_Service, Keychain::ClientKeyAccount, &error) != Keychain::Status::Error);
#endif
    }

    void runtimeSupportMatchesOpenSsl()
    {
        QCOMPARE(Cnsa2Pqc::isRuntimeSupported(), opensslSupportsPqc());
    }

    void absentManifestReturnsNotPresent()
    {
        const TestCert srv = TestCerts::makeSelfSignedP384("PqcAbsentHost");
        Cnsa2Pqc::VerifiedPqcManifest out;
        QString err;

        QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(QString(), srv.cert(), out, &err),
                 Cnsa2Pqc::ManifestParseStatus::NotPresent);

        const QString plainXml = QStringLiteral(
            "<root status_code=\"200\">"
            "<sdsCnsa2Suite>%1</sdsCnsa2Suite>"
            "<sdsGcmAad>1</sdsGcmAad>"
            "<sdsChannelKdf>1</sdsChannelKdf>"
            "</root>").arg(QLatin1String(kSuite));
        QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(plainXml, srv.cert(), out, &err),
                 Cnsa2Pqc::ManifestParseStatus::NotPresent);
    }

    void manifestPresentWithoutPqcRuntimeFailsClosed()
    {
        if (Cnsa2Pqc::isRuntimeSupported()) {
            QSKIP("Non-PQC fail-closed check is exercised on OpenSSL < 3.5 builds");
        }
        const TestCert srv = TestCerts::makeSelfSignedP384("NoPqcRuntimeHost");
        const QString xml = QStringLiteral(
            "<root status_code=\"200\">"
            "<sdsCnsa2Suite>%1</sdsCnsa2Suite>"
            "<sdsPqcCertSha384>%2</sdsPqcCertSha384>"
            "<sdsPqcKemPk>00:11</sdsPqcKemPk>"
            "<sdsPqcSigPk>22:33</sdsPqcSigPk>"
            "<sdsSlhDsaPk>44</sdsSlhDsaPk>"
            "<sdsPqcHybridSig>55:66</sdsPqcHybridSig>"
            "<sdsPqcSlhSig>77</sdsPqcSlhSig>"
            "</root>").arg(QLatin1String(kSuite), QString(96, QLatin1Char('a')));
        Cnsa2Pqc::VerifiedPqcManifest out;
        QString err;
        QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(xml, srv.cert(), out, &err),
                 Cnsa2Pqc::ManifestParseStatus::Invalid);
        QVERIFY(!err.isEmpty());
    }

    void verifiedManifestAndFailClosedTamperRejection()
    {
        if (!Cnsa2Pqc::isRuntimeSupported()) {
            QSKIP("OpenSSL lacks ML-KEM-1024/ML-DSA-87/SLH-DSA-SHA2-256f");
        }
#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
        const TestCert srv = TestCerts::makeSelfSignedP384("PqcManifestHost");
        const TestCert otherSrv = TestCerts::makeSelfSignedP384("OtherManifestHost");
        const HostPqcIdentity id = generateHostIdentity();

        // Both uppercase (Sunshine util::hex_vec(..., true)) and lowercase hex verify
        for (bool upper : {true, false}) {
            const ManifestXmlParts valid = buildSignedManifest(id, srv.cert(), upper);
            Cnsa2Pqc::VerifiedPqcManifest parsed;
            QString err;
            QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(valid.toXml(), srv.cert(), parsed, &err),
                     Cnsa2Pqc::ManifestParseStatus::Verified);
            QCOMPARE(parsed.mlKem1024Pk, id.kemMlPk);
            QCOMPARE(parsed.x25519Pk, id.kemXPk);
            QCOMPARE(parsed.mlDsa87Pk, id.sigMlPk);
            QCOMPARE(parsed.ed25519Pk, id.sigEdPk);
            QCOMPARE(parsed.slhDsaPk, id.slhPk);
        }

        const ManifestXmlParts base = buildSignedManifest(id, srv.cert(), true);
        auto expectInvalid = [&](const QString& xml, const QSslCertificate& cert) {
            Cnsa2Pqc::VerifiedPqcManifest out;
            QString err;
            QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(xml, cert, out, &err),
                     Cnsa2Pqc::ManifestParseStatus::Invalid);
            QVERIFY(!err.isEmpty());
        };

        // Wrong pinned certificate (cert SHA-384 mismatch)
        expectInvalid(base.toXml(), otherSrv.cert());

        // Wrong suite
        {
            ManifestXmlParts m = base;
            m.suite = QStringLiteral("CNSA-1.0");
            expectInvalid(m.toXml(), srv.cert());
        }

        // Tampered ML-DSA-87 signature (first half of hybridSig)
        {
            ManifestXmlParts m = base;
            m.hybridSig = QString::fromUtf8(flipFirstHexByte(m.hybridSig));
            expectInvalid(m.toXml(), srv.cert());
        }

        // Tampered Ed25519 signature (second half of hybridSig)
        {
            ManifestXmlParts m = base;
            const int sep = m.hybridSig.indexOf(QLatin1Char(':'));
            QVERIFY(sep > 0);
            m.hybridSig = m.hybridSig.left(sep + 1) + QString::fromUtf8(flipFirstHexByte(m.hybridSig.mid(sep + 1)));
            expectInvalid(m.toXml(), srv.cert());
        }

        // Tampered SLH-DSA signature
        {
            ManifestXmlParts m = base;
            m.slhSig = QString::fromUtf8(flipFirstHexByte(m.slhSig));
            expectInvalid(m.toXml(), srv.cert());
        }

        // Wrong SLH-DSA context string
        {
            const ManifestXmlParts wrongCtx = buildSignedManifest(id, srv.cert(), true, "wrong-context");
            expectInvalid(wrongCtx.toXml(), srv.cert());
        }

        // Missing any one of the 6 tags
        for (int i = 0; i < 6; ++i) {
            ManifestXmlParts m = base;
            if (i == 0) m.certSha384 = QString();
            if (i == 1) m.kemPk = QString();
            if (i == 2) m.sigPk = QString();
            if (i == 3) m.slhPk = QString();
            if (i == 4) m.hybridSig = QString();
            if (i == 5) m.slhSig = QString();
            expectInvalid(m.toXml(), srv.cert());
        }

        // Empty tag
        {
            ManifestXmlParts m = base;
            m.slhPk = QStringLiteral("");
            expectInvalid(m.toXml(), srv.cert());
        }

        // Non-hex / odd hex / bad length / extra colon
        {
            ManifestXmlParts m = base;
            m.certSha384[0] = QLatin1Char('Z');
            expectInvalid(m.toXml(), srv.cert());
        }
        {
            ManifestXmlParts m = base;
            m.slhPk.chop(1);
            expectInvalid(m.toXml(), srv.cert());
        }
        {
            ManifestXmlParts m = base;
            m.kemPk.append(QStringLiteral(":00"));
            expectInvalid(m.toXml(), srv.cert());
        }

        // Duplicate tag & malformed XML
        expectInvalid(base.toXml().replace(QStringLiteral("</root>"),
                                            QStringLiteral("<sdsSlhDsaPk>%1</sdsSlhDsaPk></root>").arg(base.slhPk)),
                      srv.cert());
        expectInvalid(base.toXml().left(base.toXml().size() - 10), srv.cert());
#endif
    }

    void hybridKemEncapsulateMatchesServerDecapsulateAndChannelKdf()
    {
        if (!Cnsa2Pqc::isRuntimeSupported()) {
            QSKIP("OpenSSL lacks ML-KEM-1024/ML-DSA-87/SLH-DSA-SHA2-256f");
        }
#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
        const TestCert srv = TestCerts::makeSelfSignedP384("PqcKemParityHost");
        const HostPqcIdentity id = generateHostIdentity();
        const ManifestXmlParts parts = buildSignedManifest(id, srv.cert(), true);

        Cnsa2Pqc::VerifiedPqcManifest manifest;
        QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(parts.toXml(), srv.cert(), manifest),
                 Cnsa2Pqc::ManifestParseStatus::Verified);

        const QByteArray rawRikey(32, '\x42');
        const QByteArray rikeyHex = rawRikey.toHex();
        QString sdsKemCt;
        QByteArray clientCombined;
        QVERIFY(Cnsa2Pqc::encapsulateSessionKem(manifest, rawRikey, rikeyHex, sdsKemCt, clientCombined));
        QCOMPARE(clientCombined.size(), 32);
        QVERIFY(clientCombined != rawRikey);

        const QByteArray serverCombined = serverDecapsulateCombinedKey(id, sdsKemCt, rawRikey, rikeyHex);
        QCOMPARE(clientCombined, serverCombined);

        // Verify per-channel HKDF-SHA384 parity for all 5 stream channels
        const QByteArray rikeyIdSalt("\x00\x00\x00\x7B", 4);
        for (const QByteArray& label : {
                 QByteArrayLiteral("sds-stream-control-v2"),
                 QByteArrayLiteral("sds-stream-video-v2"),
                 QByteArrayLiteral("sds-stream-audio-v2"),
                 QByteArrayLiteral("sds-stream-mic-v2"),
                 QByteArrayLiteral("sds-stream-rtsp-v2")}) {
            const QByteArray cKey = hkdfSha384Test(clientCombined, rikeyIdSalt, label, 32);
            const QByteArray sKey = hkdfSha384Test(serverCombined, rikeyIdSalt, label, 32);
            QCOMPARE(cKey.size(), 32);
            QCOMPARE(cKey, sKey);
        }
#endif
    }

    void loopbackTlsRoundTripGetServerInfoAndStartAppWithKem()
    {
        if (!Cnsa2Pqc::isRuntimeSupported()) {
            QSKIP("OpenSSL lacks ML-KEM-1024/ML-DSA-87/SLH-DSA-SHA2-256f");
        }
#if OPENSSL_VERSION_NUMBER >= 0x30500000L && defined(OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
        const TestCert srv = TestCerts::makeSelfSignedP384("PqcLoopbackHost");
        const HostPqcIdentity id = generateHostIdentity();
        const QByteArray manifestXml = buildSignedManifest(id, srv.cert(), true).toXml().toUtf8();

        QSslServer httpsServer;
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setLocalCertificate(srv.cert());
        sslCfg.setPrivateKey(srv.key());
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        sslCfg.setProtocol(QSsl::TlsV1_3OrLater);
        sslCfg.setBackendConfigurationOption("Groups", CertPinning::cnsa2TlsGroups().toUtf8());
        httpsServer.setSslConfiguration(sslCfg);
        QVERIFY(httpsServer.listen(QHostAddress::LocalHost, 0));

        bool omitSdsKemTag = true;
        QString capturedKemCt;
        QString capturedRikeyHex;
        QString capturedServerInfoQuery;

        connect(&httpsServer, &QSslServer::pendingConnectionAvailable, &httpsServer, [&]() {
            while (QTcpSocket* sock = httpsServer.nextPendingConnection()) {
                auto* buf = new QByteArray();
                connect(sock, &QTcpSocket::readyRead, sock, [sock, buf, &manifestXml, &omitSdsKemTag, &capturedKemCt, &capturedRikeyHex, &capturedServerInfoQuery]() {
                    buf->append(sock->readAll());
                    const int hdrEnd = buf->indexOf("\r\n\r\n");
                    if (hdrEnd < 0) {
                        return;
                    }
                    const QString reqLine = QString::fromUtf8(buf->left(buf->indexOf("\r\n")));
                    const QString target = reqLine.section(QLatin1Char(' '), 1, 1);
                    const QUrl url(QStringLiteral("https://127.0.0.1") + target);
                    const QUrlQuery q(url);

                    QByteArray body;
                    if (url.path() == QLatin1String("/serverinfo")) {
                        capturedServerInfoQuery = url.query();
                        body = q.queryItemValue(QStringLiteral("sdsPqcManifest")) == QLatin1String("1")
                                   ? manifestXml
                                   : QByteArrayLiteral("<root status_code=\"200\"></root>");
                    } else if (url.path() == QLatin1String("/launch")) {
                        capturedKemCt = q.queryItemValue(QStringLiteral("sdsKemCt"), QUrl::FullyDecoded);
                        capturedRikeyHex = q.queryItemValue(QStringLiteral("rikey"), QUrl::FullyDecoded);
                        body = omitSdsKemTag
                                   ? QByteArrayLiteral("<root status_code=\"200\"><sessionUrl0>rtspenc://127.0.0.1:48010</sessionUrl0><gamesession>1</gamesession><sdsGcmAad>1</sdsGcmAad><sdsChannelKdf>1</sdsChannelKdf></root>")
                                   : QByteArrayLiteral("<root status_code=\"200\"><sessionUrl0>rtspenc://127.0.0.1:48010</sessionUrl0><gamesession>1</gamesession><sdsGcmAad>1</sdsGcmAad><sdsChannelKdf>1</sdsChannelKdf><sdsKem>1</sdsKem></root>");
                    }
                    const QByteArray wire =
                        "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
                        "\r\nConnection: close\r\n\r\n" + body;
                    sock->write(wire);
                    sock->disconnectFromHost();
                    delete buf;
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });

        NvHTTP http(NvAddress("127.0.0.1", 47989), httpsServer.serverPort(), srv.cert(), false);
        const QString fetched = http.getServerInfo(NvHTTP::NVLL_ERROR, false, true);
        QVERIFY(capturedServerInfoQuery.contains(QLatin1String("sdsPqcManifest=1")));

        Cnsa2Pqc::VerifiedPqcManifest manifest;
        QString err;
        QCOMPARE(Cnsa2Pqc::parseAndVerifyManifest(fetched, srv.cert(), manifest, &err),
                 Cnsa2Pqc::ManifestParseStatus::Verified);

        STREAM_CONFIGURATION cfg{};
        cfg.width = 1920;
        cfg.height = 1080;
        cfg.fps = 60;
        cfg.remoteInputAesKeyLength = 32;
        cfg.requireCnsa2 = true;
        cfg.enableGcmAad = true;
        cfg.enableChannelKdf = true;
        std::memset(cfg.remoteInputAesKey256, 0x5B, sizeof(cfg.remoteInputAesKey256));
        cfg.remoteInputAesIv[3] = 0x2A;

        const QByteArray rawRikey(reinterpret_cast<const char*>(cfg.remoteInputAesKey256), 32);
        const QByteArray rikeyHex = rawRikey.toHex();
        QString sdsKemCt;
        QByteArray clientCombined;
        QVERIFY(Cnsa2Pqc::encapsulateSessionKem(manifest, rawRikey, rikeyHex, sdsKemCt, clientCombined));

        // 1. Fail closed when host omits <sdsKem>1</sdsKem>
        QString rtspUrl;
        bool rejectedMissingKem = false;
        try {
            http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                          rtspUrl, QString(), QString(), false, false, QString(), QString(), 10, sdsKemCt);
        } catch (const GfeHttpResponseException& e) {
            rejectedMissingKem = (e.getStatusCode() == 403);
        }
        QVERIFY(rejectedMissingKem);

        // 2. Succeed when host confirms <sdsKem>1</sdsKem>, with exact server decapsulation parity
        omitSdsKemTag = false;
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), false, false, QString(), QString(), 10, sdsKemCt);
        QCOMPARE(capturedKemCt, sdsKemCt);
        QCOMPARE(capturedRikeyHex.toLatin1(), rikeyHex);
        const QByteArray serverCombined = serverDecapsulateCombinedKey(id, capturedKemCt, rawRikey, capturedRikeyHex.toLatin1());
        QCOMPARE(clientCombined, serverCombined);
#endif
    }

private:
    QTemporaryDir m_Profile;
#ifdef Q_OS_DARWIN
    QString m_Service;
#endif
};

int runCnsa2PqcTests(int argc, char** argv)
{
    TestCnsa2Pqc tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_cnsa2pqc.moc"
