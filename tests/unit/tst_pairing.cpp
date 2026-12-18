#include <QtTest>
#include <QHostAddress>
#include <QScopeGuard>
#include <QSettings>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslEllipticCurve>
#include <QSslServer>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#ifdef Q_OS_DARWIN
#include "backend/keychain_mac.h"
#endif
#include "backend/certpinning.h"
#include "backend/computermanager.h"
#include "backend/identitymanager.h"
#include "backend/nvcomputer.h"
#ifdef Q_OS_DARWIN
#include "backend/keychain_mac.h"
#endif
#include "backend/nvpairingmanager.h"
#include <QSharedPointer>
#include <QSignalSpy>
#include "testcerts.h"
#include "tests.h"

namespace {

QByteArray testSha384(const QByteArray& in)
{
    QByteArray out(SHA384_DIGEST_LENGTH, 0);
    unsigned int outLen = 0;
    EVP_Digest(in.constData(), static_cast<size_t>(in.size()),
               reinterpret_cast<unsigned char*>(out.data()), &outLen, EVP_sha384(), nullptr);
    return out;
}

QByteArray testHkdfSha384(const QByteArray& ikm, const QByteArray& salt, const QByteArray& info, size_t len)
{
    EVP_KDF* kdf = EVP_KDF_fetch(nullptr, "HKDF", nullptr);
    EVP_KDF_CTX* ctx = EVP_KDF_CTX_new(kdf);
    EVP_KDF_free(kdf);
    char md[] = "SHA384";
    OSSL_PARAM params[5] = {
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, md, 0),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<char*>(ikm.constData()), static_cast<size_t>(ikm.size())),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<char*>(salt.constData()), static_cast<size_t>(salt.size())),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<char*>(info.constData()), static_cast<size_t>(info.size())),
        OSSL_PARAM_construct_end()
    };
    QByteArray out(static_cast<int>(len), 0);
    if (EVP_KDF_derive(ctx, reinterpret_cast<unsigned char*>(out.data()), len, params) != 1) {
        out.clear();
    }
    EVP_KDF_CTX_free(ctx);
    return out;
}

QByteArray testSealGcm(const QByteArray& key, const QByteArray& iv, const QByteArray& aad, const QByteArray& pt)
{
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, iv.size(), nullptr);
    EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                       reinterpret_cast<const unsigned char*>(key.constData()),
                       reinterpret_cast<const unsigned char*>(iv.constData()));
    int len = 0;
    EVP_EncryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(aad.constData()), aad.size());
    QByteArray out(16 + pt.size(), 0);
    int ctLen = 0;
    EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data() + 16), &ctLen,
                      reinterpret_cast<const unsigned char*>(pt.constData()), pt.size());
    int fin = 0;
    EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data() + 16 + ctLen), &fin);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, out.data());
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

bool testOpenGcm(const QByteArray& key, const QByteArray& iv, const QByteArray& aad, const QByteArray& sealed, QByteArray& ptOut)
{
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, iv.size(), nullptr);
    EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                       reinterpret_cast<const unsigned char*>(key.constData()),
                       reinterpret_cast<const unsigned char*>(iv.constData()));
    int len = 0;
    EVP_DecryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(aad.constData()), aad.size());
    const int ctSize = sealed.size() - 16;
    ptOut.resize(ctSize);
    int ptLen = 0;
    if (ctSize > 0) {
        EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(ptOut.data()), &ptLen,
                          reinterpret_cast<const unsigned char*>(sealed.constData() + 16), ctSize);
    }
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<char*>(sealed.constData()));
    int fin = 0;
    const bool ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(ptOut.data() + ptLen), &fin) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (ok) {
        ptOut.resize(ptLen + fin);
    } else {
        ptOut.clear();
    }
    return ok;
}

QByteArray testSign384(const QByteArray& keyPem, const QByteArray& msg)
{
    BIO* bio = BIO_new_mem_buf(keyPem.constData(), keyPem.size());
    EVP_PKEY* pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestSignInit(ctx, nullptr, EVP_sha384(), nullptr, pkey);
    EVP_DigestSignUpdate(ctx, reinterpret_cast<const unsigned char*>(msg.constData()), static_cast<size_t>(msg.size()));
    size_t sigLen = 0;
    EVP_DigestSignFinal(ctx, nullptr, &sigLen);
    QByteArray sig(static_cast<int>(sigLen), 0);
    EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char*>(sig.data()), &sigLen);
    sig.resize(static_cast<int>(sigLen));
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    return sig;
}

bool testVerify384(const QSslCertificate& cert, const QByteArray& msg, const QByteArray& sig)
{
    const QByteArray der = cert.toDer();
    const unsigned char* p = reinterpret_cast<const unsigned char*>(der.constData());
    X509* x = d2i_X509(nullptr, &p, der.size());
    EVP_PKEY* pk = X509_get_pubkey(x);
    X509_free(x);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    const bool ok =
        EVP_DigestVerifyInit(ctx, nullptr, EVP_sha384(), nullptr, pk) == 1 &&
        EVP_DigestVerifyUpdate(ctx, reinterpret_cast<const unsigned char*>(msg.constData()), static_cast<size_t>(msg.size())) == 1 &&
        EVP_DigestVerifyFinal(ctx, reinterpret_cast<const unsigned char*>(sig.constData()), static_cast<size_t>(sig.size())) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pk);
    return ok;
}

QByteArray testTranscriptHash(const QByteArray& salt,
                              const QByteArray& cnonce,
                              const QByteArray& snonce,
                              const QByteArray& cfp,
                              const QByteArray& sfp,
                              const QByteArray& uid)
{
    QByteArray buf;
    buf.append(QByteArray("SDS-PAIR-V2\0", 12));
    buf.append(salt);
    buf.append(cnonce);
    buf.append(snonce);
    buf.append(cfp);
    buf.append(sfp);
    const quint32 ulen = static_cast<quint32>(uid.size());
    buf.append(static_cast<char>((ulen >> 24) & 0xFFu));
    buf.append(static_cast<char>((ulen >> 16) & 0xFFu));
    buf.append(static_cast<char>((ulen >> 8) & 0xFFu));
    buf.append(static_cast<char>(ulen & 0xFFu));
    buf.append(uid);
    return testSha384(buf);
}

class MockPairV2Server : public QObject
{
    Q_OBJECT
public:
    MockPairV2Server(const TestCert& serverIdentity,
                     QString expectedPin,
                     bool corruptServerSig = false,
                     bool holdFirstInit = false) :
        m_ServerCert(serverIdentity),
        m_ExpectedPin(std::move(expectedPin)),
        m_CorruptSig(corruptServerSig),
        m_HoldFirstInit(holdFirstInit)
    {
        QSslConfiguration cfg = QSslConfiguration::defaultConfiguration();
        cfg.setLocalCertificate(m_ServerCert.cert());
        cfg.setPrivateKey(m_ServerCert.key());
        cfg.setPeerVerifyMode(QSslSocket::VerifyPeer);
        cfg.setProtocol(QSsl::TlsV1_3OrLater);
        cfg.setEllipticCurves(QVector<QSslEllipticCurve>());
        cfg.setBackendConfigurationOption("Groups", "MLKEM1024:X25519MLKEM768");
        cfg.setBackendConfigurationOption("Ciphersuites", "TLS_AES_256_GCM_SHA384");
        m_Server.setSslConfiguration(cfg);
        connect(&m_Server, &QSslServer::sslErrors, this, [](QSslSocket* sock, const QList<QSslError>& errors) {
            sock->ignoreSslErrors(errors);
        });
        connect(&m_Server, &QSslServer::pendingConnectionAvailable, this, &MockPairV2Server::onPending);
        listening = m_Server.listen(QHostAddress::LocalHost, 0);
    }

    quint16 port() const { return m_Server.serverPort(); }
    bool listening = false;
    int initRequests = 0;
    int confirmRequests = 0;
    bool holdingInit = false;
    int heldSocketDisconnected = 0;

private slots:
    void onPending()
    {
        while (QTcpSocket* rawSock = m_Server.nextPendingConnection()) {
            auto* sslSock = qobject_cast<QSslSocket*>(rawSock);
            auto buf = QSharedPointer<QByteArray>::create();
            auto handled = QSharedPointer<bool>::create(false);
            connect(rawSock, &QTcpSocket::readyRead, rawSock, [this, rawSock, sslSock, buf, handled]() {
                if (*handled) {
                    return;
                }
                buf->append(rawSock->readAll());
                const int hdrEnd = buf->indexOf("\r\n\r\n");
                if (hdrEnd < 0) {
                    return;
                }
                *handled = true;
                const int lineEnd = buf->indexOf("\r\n");
                const QList<QByteArray> parts = buf->left(lineEnd).split(' ');
                const QUrl reqUrl(QString::fromUtf8(parts.value(1)));
                const QUrlQuery q(reqUrl);
                const QString path = reqUrl.path();
                const QString phrase = q.queryItemValue(QStringLiteral("phrase"));
                const QSslCertificate peerCli = sslSock ? sslSock->peerCertificate() : QSslCertificate();

                QByteArray body;
                if (path == QStringLiteral("/pair-v2") && phrase == QStringLiteral("init") && !peerCli.isNull()) {
                    ++initRequests;
                    if (m_HoldFirstInit && initRequests == 1) {
                        holdingInit = true;
                        connect(rawSock, &QTcpSocket::disconnected, this, [this]() {
                            holdingInit = false;
                            ++heldSocketDisconnected;
                        });
                        return;
                    }
                    if (holdingInit) {
                        body = "<root status_code=\"409\"><paired>0</paired></root>";
                    } else {
                    const QByteArray salt = QByteArray::fromHex(q.queryItemValue(QStringLiteral("salt")).toUtf8());
                    const QByteArray cnonce = QByteArray::fromHex(q.queryItemValue(QStringLiteral("clientnonce")).toUtf8());
                    const QByteArray cfp = QByteArray::fromHex(q.queryItemValue(QStringLiteral("clientfp")).toUtf8());
                    const QByteArray uid = q.queryItemValue(QStringLiteral("uniqueid")).toUtf8();
                    QByteArray snonce(32, 0);
                    RAND_bytes(reinterpret_cast<unsigned char*>(snonce.data()), snonce.size());
                    const QByteArray sder = m_ServerCert.cert().toDer();
                    const QByteArray sfp = testSha384(sder);

                    m_PeerClientCert = peerCli;
                    m_ClientFp = cfp;
                    m_Ht = testTranscriptHash(salt, cnonce, snonce, cfp, sfp, uid);
                    m_KS2C = testHkdfSha384(m_ExpectedPin.toUtf8(), m_Ht, QByteArray("SDS-PAIR-V2-S2C\0", 16) + m_Ht, 32);
                    m_KC2S = testHkdfSha384(m_ExpectedPin.toUtf8(), m_Ht, QByteArray("SDS-PAIR-V2-C2S\0", 16) + m_Ht, 32);
                    m_KReceipt = testHkdfSha384(m_ExpectedPin.toUtf8(), m_Ht, QByteArray("SDS-PAIR-V2-RECEIPT\0", 20) + m_Ht, 32);

                    QByteArray sig = testSign384(m_ServerCert.keyPem, QByteArray("SDS-PAIR-V2-SERVER-SIG\0", 23) + m_Ht);
                    if (m_CorruptSig && !sig.isEmpty()) {
                        sig[0] = sig[0] ^ 0xFF;
                    }
                    QByteArray pt;
                    pt.append(sfp);
                    pt.append(static_cast<char>((sder.size() >> 8) & 0xFFu));
                    pt.append(static_cast<char>(sder.size() & 0xFFu));
                    pt.append(sder);
                    pt.append(static_cast<char>((sig.size() >> 8) & 0xFFu));
                    pt.append(static_cast<char>(sig.size() & 0xFFu));
                    pt.append(sig);

                    QByteArray iv(12, 0x22);
                    const QByteArray sealed = testSealGcm(m_KS2C, iv, QByteArray("SDS-PAIR-V2-S2C\0", 16) + m_Ht, pt);
                    body = QStringLiteral(
                        "<root status_code=\"200\"><paired>1</paired><pairingversion>2</pairingversion>"
                        "<servernonce>%1</servernonce><serverfp>%2</serverfp><iv>%3</iv><payload>%4</payload></root>")
                        .arg(QString::fromLatin1(snonce.toHex()),
                             QString::fromLatin1(sfp.toHex()),
                             QString::fromLatin1(iv.toHex()),
                             QString::fromLatin1(sealed.toHex())).toUtf8();
                    }
                } else if (path == QStringLiteral("/pair-v2") && phrase == QStringLiteral("confirm") && !peerCli.isNull()) {
                    ++confirmRequests;
                    const QByteArray iv = QByteArray::fromHex(q.queryItemValue(QStringLiteral("iv")).toUtf8());
                    const QByteArray proof = QByteArray::fromHex(q.queryItemValue(QStringLiteral("proof")).toUtf8());
                    QByteArray pt;
                    if (peerCli == m_PeerClientCert &&
                            testOpenGcm(m_KC2S, iv, QByteArray("SDS-PAIR-V2-C2S\0", 16) + m_Ht, proof, pt) &&
                            pt.size() > 50 &&
                            pt.left(48) == m_ClientFp) {
                        const quint16 sigLen = (static_cast<quint16>(static_cast<quint8>(pt[48])) << 8) | static_cast<quint8>(pt[49]);
                        if (pt.size() == 50 + sigLen &&
                                testVerify384(peerCli, QByteArray("SDS-PAIR-V2-CLIENT-SIG\0", 23) + m_Ht, pt.mid(50, sigLen))) {
                            QByteArray ivR(12, 0x33);
                            const QByteArray receipt = testSealGcm(
                                m_KReceipt,
                                ivR,
                                QByteArray("SDS-PAIR-V2-RECEIPT\0", 20) + m_Ht,
                                QByteArray("SDS-PAIRED-V2\0", 14) + m_Ht);
                            body = QStringLiteral(
                                "<root status_code=\"200\"><paired>1</paired><pairingversion>2</pairingversion>"
                                "<iv>%1</iv><receipt>%2</receipt></root>")
                                .arg(QString::fromLatin1(ivR.toHex()),
                                     QString::fromLatin1(receipt.toHex())).toUtf8();
                        }
                    }
                    if (body.isEmpty()) {
                        body = "<root status_code=\"403\"><paired>0</paired></root>";
                    }
                } else {
                    body = "<root status_code=\"400\"><paired>0</paired></root>";
                }

                const QByteArray wire = "HTTP/1.1 200 OK\r\nContent-Length: " +
                    QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                rawSock->write(wire);
                rawSock->disconnectFromHost();
            });
            connect(rawSock, &QTcpSocket::disconnected, rawSock, &QObject::deleteLater);
        }
    }

private:
    QSslServer m_Server;
    TestCert m_ServerCert;
    QString m_ExpectedPin;
    bool m_CorruptSig;
    bool m_HoldFirstInit;
    QSslCertificate m_PeerClientCert;
    QByteArray m_ClientFp;
    QByteArray m_Ht;
    QByteArray m_KS2C;
    QByteArray m_KC2S;
    QByteArray m_KReceipt;
};

}  // namespace

class TestPairing : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        QVERIFY(m_Profile.isValid());
        QCoreApplication::setOrganizationName("SecureDesktopStreamPairingTests");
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

    void cnsa2PairV2SucceedsOverTls13WithPinAndProof()
    {
        const TestCert srv = TestCerts::makeSelfSignedP384("PairV2Server");
        MockPairV2Server server(srv, QStringLiteral("4829"));
        QVERIFY(server.listening);

        QSslCertificate learnedCert;
        NvPairingManager mgr(NvAddress("127.0.0.1", 47989), server.port(), true, 2);
        const auto res = mgr.pair(QStringLiteral("7.1.431.-1"), QStringLiteral("4829"), learnedCert, true);
        QCOMPARE(res, NvPairingManager::PairState::PAIRED);
        QCOMPARE(learnedCert, srv.cert());
        QCOMPARE(server.initRequests, 1);
        QCOMPARE(server.confirmRequests, 1);
    }

    void pairV2RejectsWrongPinWithoutCallingConfirm()
    {
        const TestCert srv = TestCerts::makeSelfSignedP384("PairV2WrongPin");
        MockPairV2Server server(srv, QStringLiteral("4829"));
        QVERIFY(server.listening);

        QSslCertificate learnedCert;
        NvPairingManager mgr(NvAddress("127.0.0.1", 47989), server.port(), true, 2);
        const auto res = mgr.pair(QStringLiteral("7.1.431.-1"), QStringLiteral("0000"), learnedCert, true);
        QCOMPARE(res, NvPairingManager::PairState::PIN_WRONG);
        QVERIFY(learnedCert.isNull());
        QCOMPARE(server.initRequests, 1);
        QCOMPARE(server.confirmRequests, 0);
    }

    void pairV2RejectsTamperedServerSignature()
    {
        const TestCert srv = TestCerts::makeSelfSignedP384("PairV2BadSig");
        MockPairV2Server server(srv, QStringLiteral("4829"), true);
        QVERIFY(server.listening);

        QSslCertificate learnedCert;
        NvPairingManager mgr(NvAddress("127.0.0.1", 47989), server.port(), true, 2);
        const auto res = mgr.pair(QStringLiteral("7.1.431.-1"), QStringLiteral("4829"), learnedCert, true);
        QCOMPARE(res, NvPairingManager::PairState::FAILED);
        QVERIFY(learnedCert.isNull());
        QCOMPARE(server.confirmRequests, 0);
    }

    void pairV2RejectsRsa2048AndNeverFallsBackToPlainHttpWhenRequireCnsa2()
    {
        // RSA-2048 cert rejected by enforceUnpinnedPairingTls
        const TestCert rsaSrv = TestCerts::makeSelfSigned("LegacyRsaHost");
        MockPairV2Server rsaServer(rsaSrv, QStringLiteral("4829"));
        QVERIFY(rsaServer.listening);

        QTcpServer plainHttp;
        QVERIFY(plainHttp.listen(QHostAddress::LocalHost, 0));
        int plainHits = 0;
        connect(&plainHttp, &QTcpServer::newConnection, &plainHttp, [&]() {
            while (QTcpSocket* s = plainHttp.nextPendingConnection()) {
                ++plainHits;
                s->close();
                s->deleteLater();
            }
        });

        QSslCertificate learnedCert;
        NvPairingManager mgr(NvAddress("127.0.0.1", plainHttp.serverPort()), rsaServer.port(), true, 0);
        const auto res = mgr.pair(QStringLiteral("7.1.431.-1"), QStringLiteral("4829"), learnedCert, true);
        QCOMPARE(res, NvPairingManager::PairState::FAILED);
        QVERIFY(learnedCert.isNull());
        QCOMPARE(plainHits, 0);
        QCOMPARE(rsaServer.initRequests, 0);
    }

    void legacyRsaClientIdentityAutoRotatesToCnsa2WithBackup()
    {
        QTemporaryDir profileDir;
        QVERIFY(profileDir.isValid());
        const QString iniPath = profileDir.filePath(QStringLiteral("legacy.ini"));
#ifdef Q_OS_DARWIN
        const QString svc = Keychain::identityServiceForProfile(iniPath);
        auto removeTestKeychain = qScopeGuard([&svc]() {
            QString cleanupErr;
            Keychain::remove(svc, Keychain::ClientKeyAccount, &cleanupErr);
            Keychain::remove(svc, Keychain::ClientKeyLegacyBackupAccount, &cleanupErr);
        });
        QString kcErr;
        Keychain::remove(svc, Keychain::ClientKeyAccount, &kcErr);
        Keychain::remove(svc, Keychain::ClientKeyLegacyBackupAccount, &kcErr);
#else
        const QString svc;
#endif

        const TestCert legacyRsa = TestCerts::makeSelfSigned("Legacy RSA-2048 Client");
        QVERIFY(!CertPinning::isCnsa2CompliantCert(legacyRsa.cert()));
        {
            QSettings settings(iniPath, QSettings::IniFormat);
            settings.setValue(QStringLiteral("certificate"), legacyRsa.certPem);
            settings.setValue(QStringLiteral("key"), legacyRsa.keyPem);
            settings.setValue(QStringLiteral("uniqueid"), QStringLiteral("deadbeef12345678"));
            settings.sync();
        }

        QByteArray rotatedCertPem;
        {
            QSettings settings(iniPath, QSettings::IniFormat);
            IdentityManager im(settings, svc);
            QVERIFY(im.rotatedLegacyIdentity());
            QVERIFY(CertPinning::isCnsa2CompliantCert(im.getSslConfig().localCertificate()));
            QVERIFY(im.getCertificate() != legacyRsa.certPem);
            QVERIFY(IdentityManager::isMatchingKeyPair(im.getCertificate(), im.getPrivateKey()));
            QCOMPARE(im.getUniqueId(), QStringLiteral("deadbeef12345678"));
            rotatedCertPem = im.getCertificate();
            QCOMPARE(settings.value(QStringLiteral("certificate_legacy_backup")).toByteArray(), legacyRsa.certPem);
#ifdef Q_OS_DARWIN
            QByteArray backedUpKey;
            QCOMPARE(Keychain::read(svc, Keychain::ClientKeyLegacyBackupAccount, backedUpKey, &kcErr), Keychain::Status::Ok);
            QCOMPARE(backedUpKey, legacyRsa.keyPem);
            QVERIFY(!settings.contains(QStringLiteral("key")));
            QVERIFY(!settings.contains(QStringLiteral("key_legacy_backup")));
#else
            QCOMPARE(settings.value(QStringLiteral("key_legacy_backup")).toByteArray(), legacyRsa.keyPem);
            QSettings diskReader(iniPath, QSettings::IniFormat);
            QCOMPARE(diskReader.value(QStringLiteral("certificate")).toByteArray(), rotatedCertPem);
            QCOMPARE(diskReader.value(QStringLiteral("key")).toByteArray(), im.getPrivateKey());
            QCOMPARE(diskReader.value(QStringLiteral("certificate_legacy_backup")).toByteArray(), legacyRsa.certPem);
            QCOMPARE(diskReader.value(QStringLiteral("key_legacy_backup")).toByteArray(), legacyRsa.keyPem);
#endif
        }

        // Subsequent startup with the rotated P-384 identity preserves it without re-rotating
        {
            QSettings settings(iniPath, QSettings::IniFormat);
            IdentityManager im2(settings, svc);
            QVERIFY(!im2.rotatedLegacyIdentity());
            QCOMPARE(im2.getCertificate(), rotatedCertPem);
        }
    }

    void pairV2RecoversDespiteStalePinnedServerCertOnHost()
    {
        const TestCert oldRsaSrv = TestCerts::makeSelfSigned("StaleRSAHost");
        const TestCert newP384Srv = TestCerts::makeSelfSignedP384("RotatedP384Host");
        MockPairV2Server server(newP384Srv, QStringLiteral("4829"));
        QVERIFY(server.listening);

        NvComputer comp;
        comp.activeAddress = NvAddress("127.0.0.1", 47989);
        comp.activeHttpsPort = server.port();
        comp.serverCert = oldRsaSrv.cert();
        comp.isNvidiaServerSoftware = false;
        comp.sdsPairingVersion = 2;

        QSslCertificate learnedCert;
        NvPairingManager mgr(&comp);
        const auto res = mgr.pair(QStringLiteral("7.1.431.-1"), QStringLiteral("4829"), learnedCert, true);
        QCOMPARE(res, NvPairingManager::PairState::PAIRED);
        QCOMPARE(learnedCert, newP384Srv.cert());
    }

    void cancelPairingAbortsInFlightPairV2AndAllowsRetryWithout409()
    {
        const TestCert srv = TestCerts::makeSelfSignedP384("PairV2CancelServer");
        MockPairV2Server server(srv, QStringLiteral("4829"), false, true);
        QVERIFY(server.listening);

        auto cleanupHosts = qScopeGuard([]() {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.sync();
        });

        {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.beginWriteArray(QStringLiteral("hosts"));
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("cancel-pair-host"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("44444444-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("127.0.0.1"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("httpsport"), server.port());
            settings.setValue(QStringLiteral("isnvidia"), false);
            settings.endArray();
            settings.sync();
        }

        ComputerManager cm(nullptr);
        NvComputer* pc = nullptr;
        for (NvComputer* candidate : cm.getComputers()) {
            if (candidate && candidate->uuid == QStringLiteral("44444444-2222-3333-4444-555555555555")) {
                pc = candidate;
                break;
            }
        }
        QVERIFY(pc != nullptr);
        {
            QWriteLocker lock(&pc->lock);
            pc->activeAddress = NvAddress(QStringLiteral("127.0.0.1"), 47989);
            pc->activeHttpsPort = server.port();
            pc->sdsPairingVersion = 2;
        }

        QSignalSpy completedSpy(&cm, &ComputerManager::pairingCompleted);
        cm.pairHost(pc, QStringLiteral("4829"));

        // Wait until /pair-v2?phrase=init is open and held by the server
        QTRY_COMPARE_WITH_TIMEOUT(server.initRequests, 1, 5000);
        QVERIFY(server.holdingInit);
        QCOMPARE(completedSpy.count(), 0);

        // Cancelling must abort the in-flight request promptly and suppress stale completion signals
        cm.cancelPairing();
        QTRY_COMPARE_WITH_TIMEOUT(server.heldSocketDisconnected, 1, 3000);
        QVERIFY(!server.holdingInit);
        QTest::qWait(150);
        QCOMPARE(completedSpy.count(), 0);
        {
            QReadLocker lock(&pc->lock);
            QVERIFY(pc->serverCert.isNull());
        }

        // Retrying immediately must succeed instead of hitting HTTP 409
        cm.pairHost(pc, QStringLiteral("4829"));
        QTRY_COMPARE_WITH_TIMEOUT(completedSpy.count(), 1, 5000);
        QVERIFY(completedSpy.at(0).at(1).toString().isEmpty());
        QCOMPARE(server.initRequests, 2);
        QCOMPARE(server.confirmRequests, 1);
        {
            QReadLocker lock(&pc->lock);
            QCOMPARE(pc->serverCert, srv.cert());
        }
    }

    void immediateCancelPairingSuppressesCompletionSignal()
    {
        const TestCert srv = TestCerts::makeSelfSignedP384("PairV2ImmediateCancel");
        MockPairV2Server server(srv, QStringLiteral("4829"));
        QVERIFY(server.listening);

        auto cleanupHosts = qScopeGuard([]() {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.sync();
        });

        {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.beginWriteArray(QStringLiteral("hosts"));
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("immediate-cancel-host"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("55555555-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("127.0.0.1"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("httpsport"), server.port());
            settings.setValue(QStringLiteral("isnvidia"), false);
            settings.endArray();
            settings.sync();
        }

        ComputerManager cm(nullptr);
        NvComputer* pc = nullptr;
        for (NvComputer* candidate : cm.getComputers()) {
            if (candidate && candidate->uuid == QStringLiteral("55555555-2222-3333-4444-555555555555")) {
                pc = candidate;
                break;
            }
        }
        QVERIFY(pc != nullptr);
        {
            QWriteLocker lock(&pc->lock);
            pc->activeAddress = NvAddress(QStringLiteral("127.0.0.1"), 47989);
            pc->activeHttpsPort = server.port();
            pc->sdsPairingVersion = 2;
        }

        QSignalSpy completedSpy(&cm, &ComputerManager::pairingCompleted);
        cm.pairHost(pc, QStringLiteral("4829"));
        cm.cancelPairing();

        QTest::qWait(200);
        QCOMPARE(completedSpy.count(), 0);
        {
            QReadLocker lock(&pc->lock);
            QVERIFY(pc->serverCert.isNull());
        }
    }

private:
    QTemporaryDir m_Profile;
    QString m_Service;
};

int runPairingTests(int argc, char** argv)
{
    TestPairing tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_pairing.moc"
