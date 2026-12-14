#include "certpinning.h"

#include <QDebug>
#include <QVariant>
#include <QNetworkReply>
#include <QSslCipher>
#include <QSslEllipticCurve>
#include <QVector>

#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/evp.h>

#define REJECTED_PROPERTY "certPinningRejected"
#define UNPINNED_VERIFIED_PROPERTY "certPinningUnpinnedVerified"
#define UNPINNED_PEER_PROPERTY "certPinningUnpinnedPeer"

bool CertPinning::matchesPinned(const QSslCertificate& pinned, const QSslCertificate& presented)
{
    if (pinned.isNull() || presented.isNull()) {
        return false;
    }

    // QSslCertificate equality compares the DER encoding
    return pinned == presented;
}

bool CertPinning::errorsConcernOnlyPinned(const QSslCertificate& pinned, const QList<QSslError>& errors)
{
    if (pinned.isNull() || errors.isEmpty()) {
        return false;
    }

    for (const QSslError& error : errors) {
        if (!matchesPinned(pinned, error.certificate())) {
            return false;
        }
    }

    return true;
}

QString CertPinning::cnsa2TlsGroups()
{
    static const QString cached = []() {
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
        const char* preferred = "SecP384r1MLKEM1024:MLKEM1024:X25519MLKEM768";
        SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
        if (ctx != nullptr) {
            const bool ok = (SSL_CTX_set1_groups_list(ctx, preferred) == 1);
            SSL_CTX_free(ctx);
            if (ok) {
                return QString::fromLatin1(preferred);
            }
        }
#endif
        return QStringLiteral("MLKEM1024:X25519MLKEM768");
    }();
    return cached;
}

QSslConfiguration CertPinning::configureCnsa2Tls(const QSslConfiguration& base,
                                                  bool verifyPeerWithPin,
                                                  const QSslCertificate& pinned)
{
    QSslConfiguration config(base);
    if (verifyPeerWithPin) {
        // Replacing the CA list also disables on-demand loading of system root certificates
        config.setCaCertificates(pinned.isNull() ? QList<QSslCertificate>() : QList<QSslCertificate>{pinned});
    } else {
        config.setCaCertificates(QList<QSslCertificate>());
        config.setPeerVerifyMode(QSslSocket::VerifyNone);
    }
    config.setProtocol(QSsl::TlsV1_3OrLater);
    config.setEllipticCurves(QVector<QSslEllipticCurve>());
    config.setBackendConfigurationOption("Groups", cnsa2TlsGroups().toUtf8());
    config.setBackendConfigurationOption("Ciphersuites", "TLS_AES_256_GCM_SHA384");
    return config;
}

QSslConfiguration CertPinning::restrictToPinned(const QSslConfiguration& base, const QSslCertificate& pinned)
{
    return configureCnsa2Tls(base, true, pinned);
}

bool CertPinning::isCnsa2CompliantCert(const QSslCertificate& cert)
{
    if (cert.isNull()) {
        return false;
    }
    const QByteArray der = cert.toDer();
    const unsigned char* ptr = reinterpret_cast<const unsigned char*>(der.constData());
    X509* x509 = d2i_X509(nullptr, &ptr, der.size());
    if (x509 == nullptr || ptr != reinterpret_cast<const unsigned char*>(der.constData()) + der.size()) {
        if (x509 != nullptr) {
            X509_free(x509);
        }
        return false;
    }
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    EVP_PKEY* pk = X509_get0_pubkey(x509);
#else
    EVP_PKEY* pk = X509_get_pubkey(x509);
#endif
    bool compliant = false;
    if (pk != nullptr) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        const bool isEc384Plus = (EVP_PKEY_is_a(pk, "EC") == 1) && (EVP_PKEY_get_bits(pk) >= 384);
        const bool isRsa3072Plus = (EVP_PKEY_is_a(pk, "RSA") == 1) && (EVP_PKEY_get_bits(pk) >= 3072);
        const bool isPqc = (EVP_PKEY_is_a(pk, "ML-DSA-65") == 1) ||
                           (EVP_PKEY_is_a(pk, "ML-DSA-87") == 1) ||
                           (EVP_PKEY_is_a(pk, "SLH-DSA-SHAKE-256f") == 1);
        compliant = isEc384Plus || isRsa3072Plus || isPqc;
#else
        const int keyId = EVP_PKEY_id(pk);
        const int bits = EVP_PKEY_bits(pk);
        compliant = (keyId == EVP_PKEY_EC && bits >= 384) ||
                    (keyId == EVP_PKEY_RSA && bits >= 3072);
#endif
#if OPENSSL_VERSION_NUMBER < 0x10100000L
        EVP_PKEY_free(pk);
#endif
    }
    X509_free(x509);
    return compliant;
}

bool CertPinning::meetsCnsa2TransportPolicy(const QSslConfiguration& cfg)
{
    const QSslCipher cipher = cfg.sessionCipher();
    return cfg.sessionProtocol() == QSsl::TlsV1_3 &&
           !cipher.isNull() &&
           cipher.usedBits() >= 256 &&
           cipher.name().contains(QLatin1String("AES_256_GCM"), Qt::CaseInsensitive);
}

void CertPinning::enforce(QNetworkReply* reply, const QSslCertificate& pinned)
{
    QObject::connect(reply, &QNetworkReply::sslErrors, reply,
                     [reply, pinned](const QList<QSslError>& errors) {
        // Errors may also be ignored if the peer's leaf certificate is the pinned one but it
        // was sent with issuer certificates that are not trusted (only the pin is a CA).
        if (errorsConcernOnlyPinned(pinned, errors) ||
                (!errors.isEmpty() && matchesPinned(pinned, reply->sslConfiguration().peerCertificate()))) {
            reply->ignoreSslErrors(errors);
        }
        else {
            reply->setProperty(REJECTED_PROPERTY, true);
            for (const QSslError& error : errors) {
                qWarning() << "Rejecting TLS connection:" << error.errorString();
            }
        }
    });

    QObject::connect(reply, &QNetworkReply::encrypted, reply, [reply, pinned]() {
        const QSslConfiguration cfg = reply->sslConfiguration();
        if (!matchesPinned(pinned, cfg.peerCertificate())) {
            qWarning() << "Host certificate does not match the pinned certificate; aborting request to"
                       << reply->url().host();
            reply->setProperty(REJECTED_PROPERTY, true);
            reply->abort();
            return;
        }
        if (!meetsCnsa2TransportPolicy(cfg)) {
            qWarning() << "Rejecting TLS connection failing CNSA 2.0 protocol/cipher policy to"
                       << reply->url().host();
            reply->setProperty(REJECTED_PROPERTY, true);
            reply->abort();
        }
    });
}

void CertPinning::enforceUnpinnedPairingTls(QNetworkReply* reply, bool requireCnsa2)
{
    QObject::connect(reply, &QNetworkReply::sslErrors, reply,
                     [reply, requireCnsa2](const QList<QSslError>& errors) {
        QSslCertificate peer = reply->sslConfiguration().peerCertificate();
        if (peer.isNull() && !errors.isEmpty()) {
            peer = errors.first().certificate();
        }
        if (!peer.isNull() &&
                errorsConcernOnlyPinned(peer, errors) &&
                (!requireCnsa2 || isCnsa2CompliantCert(peer))) {
            reply->ignoreSslErrors(errors);
        }
        else {
            reply->setProperty(REJECTED_PROPERTY, true);
            for (const QSslError& error : errors) {
                qWarning() << "Rejecting unpinned pairing TLS error:" << error.errorString();
            }
        }
    });

    QObject::connect(reply, &QNetworkReply::encrypted, reply, [reply, requireCnsa2]() {
        const QSslConfiguration cfg = reply->sslConfiguration();
        const QSslCertificate peer = cfg.peerCertificate();
        if (peer.isNull()) {
            qWarning() << "Rejecting /pair-v2 connection with missing server certificate";
            reply->setProperty(REJECTED_PROPERTY, true);
            reply->abort();
            return;
        }
        if (!meetsCnsa2TransportPolicy(cfg)) {
            qWarning() << "Rejecting /pair-v2 TLS connection failing TLS 1.3 + AES-256-GCM policy";
            reply->setProperty(REJECTED_PROPERTY, true);
            reply->abort();
            return;
        }
        if (requireCnsa2 && !isCnsa2CompliantCert(peer)) {
            qWarning() << "Rejecting /pair-v2 server certificate failing CNSA 2.0 key policy";
            reply->setProperty(REJECTED_PROPERTY, true);
            reply->abort();
            return;
        }
        reply->setProperty(UNPINNED_VERIFIED_PROPERTY, true);
        reply->setProperty(UNPINNED_PEER_PROPERTY, QVariant::fromValue(peer));
    });
}

bool CertPinning::takeVerifiedUnpinnedPairingPeer(const QNetworkReply* reply,
                                                  bool requireCnsa2,
                                                  QSslCertificate* outPeer)
{
    if (reply == nullptr || wasRejected(reply)) {
        return false;
    }
    if (!reply->property(UNPINNED_VERIFIED_PROPERTY).toBool()) {
        return false;
    }
    const QSslCertificate peer = reply->property(UNPINNED_PEER_PROPERTY).value<QSslCertificate>();
    if (peer.isNull()) {
        return false;
    }
    if (requireCnsa2 && !isCnsa2CompliantCert(peer)) {
        return false;
    }
    if (outPeer != nullptr) {
        *outPeer = peer;
    }
    return true;
}

bool CertPinning::wasRejected(const QNetworkReply* reply)
{
    return reply->property(REJECTED_PROPERTY).toBool();
}
