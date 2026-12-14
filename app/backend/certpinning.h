#pragma once

#include <QList>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslError>

class QNetworkReply;

// Strict pinning of the host's TLS certificate for every HTTPS request.
//
// The pinned certificate is the one learned during pairing. A request succeeds only if
// the host presents exactly that certificate; a certificate that chains to a system
// root CA (and would therefore raise no TLS error) is rejected as well.
namespace CertPinning
{

// True only if both certificates are non-null and identical.
bool matchesPinned(const QSslCertificate& pinned, const QSslCertificate& presented);

// True if the errors may be ignored because every one of them concerns the pinned
// certificate itself (e.g. it is self-signed or does not name the host's IP address).
// False for a null pin, an empty error list, or any error about a different
// certificate or about no certificate at all.
bool errorsConcernOnlyPinned(const QSslCertificate& pinned, const QList<QSslError>& errors);

// Returns the preferred CNSA 2.0 / post-quantum TLS 1.3 group list supported by OpenSSL
// (preferring SecP384r1MLKEM1024 where available, alongside MLKEM1024 and X25519MLKEM768).
QString cnsa2TlsGroups();

// Configures a QSslConfiguration for strict TLS 1.3 + AES-256-GCM + PQ groups.
// When verifyPeerWithPin is true, CA trust is restricted strictly to `pinned`.
// When verifyPeerWithPin is false (initial /pair-v2 TOFU handshake), CA validation is left
// to enforceUnpinnedPairingTls() + cryptographic transcript verification before pinning.
QSslConfiguration configureCnsa2Tls(const QSslConfiguration& base,
                                   bool verifyPeerWithPin = true,
                                   const QSslCertificate& pinned = QSslCertificate());

// Returns a copy of base whose CA database holds only the pinned certificate, so no
// other certificate can validate, even one issued by a system-trusted CA.
QSslConfiguration restrictToPinned(const QSslConfiguration& base, const QSslCertificate& pinned);

// Returns true when `cert` carries a CNSA 2.0-compliant public key (EC >= 384, RSA >= 3072, ML-DSA, SLH-DSA).
bool isCnsa2CompliantCert(const QSslCertificate& cert);

// Enforces the pin on a reply. Must be called right after QNetworkAccessManager::get()
// (before control returns to the event loop):
//  - sslErrors: ignored only if errorsConcernOnlyPinned() or the peer's leaf certificate
//    matchesPinned() (a pinned leaf sent with its issuer chain); otherwise the handshake fails;
//  - encrypted: the reply is aborted, before any request data is sent, unless the
//    peer certificate matchesPinned(). wasRejected() then returns true.
void enforce(QNetworkReply* reply, const QSslCertificate& pinned);

// Enforces TLS 1.3 + AES-256-GCM (and CNSA 2.0 cert policy when `requireCnsa2`) during
// unpinned /pair-v2 Stage 1 before trusting the peer certificate.
void enforceUnpinnedPairingTls(QNetworkReply* reply, bool requireCnsa2);

// Returns true if the negotiated TLS session uses TLS 1.3 and AES-256-GCM.
bool meetsCnsa2TransportPolicy(const QSslConfiguration& config);

// True if enforce() or enforceUnpinnedPairingTls() recorded a valid encrypted handshake
// meeting TLS 1.3 + AES-256-GCM (and CNSA 2.0 cert policy when `requireCnsa2`), returning
// the peer leaf certificate captured at handshake time.
bool takeVerifiedUnpinnedPairingPeer(const QNetworkReply* reply,
                                     bool requireCnsa2,
                                     QSslCertificate* outPeer);

// True if enforce() aborted the reply because the peer certificate did not match.
bool wasRejected(const QNetworkReply* reply);

}
