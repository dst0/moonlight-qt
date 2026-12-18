#pragma once

#include "identitymanager.h"
#include "nvhttp.h"

#include <memory>

#include <openssl/x509.h>
#include <openssl/evp.h>

class NvPairingManager
{
public:
    enum PairState
    {
        PAIRED,
        PIN_WRONG,
        FAILED,
        ALREADY_IN_PROGRESS
    };

    explicit NvPairingManager(NvComputer* computer);

    explicit NvPairingManager(NvAddress address,
                              uint16_t httpsPort,
                              bool useTrueUid = true,
                              int serverPairingVersion = 2);

    ~NvPairingManager();

    void setCancelToken(std::shared_ptr<NvHttpCancelToken> cancelToken);

    PairState
    pair(QString appVersion, QString pin, QSslCertificate& serverCert, bool requireCnsa2 = true);

private:
    PairState
    pairV2(QString pin, QSslCertificate& serverCert, bool requireCnsa2);

    PairState
    pairLegacy(QString appVersion, QString pin, QSslCertificate& serverCert);
    QByteArray
    generateRandomBytes(int length);

    QByteArray
    saltPin(const QByteArray& salt, QString pin);

    QByteArray
    encrypt(const QByteArray& plaintext, const QByteArray& key);

    QByteArray
    decrypt(const QByteArray& ciphertext, const QByteArray& key);

    QByteArray
    getSignatureFromCert(X509* cert);

    QByteArray
    getSignatureFromPemCert(const QByteArray& certificate);

    bool
    verifySignature(const QByteArray& data, const QByteArray& signature, const QByteArray& serverCertificate);

    QByteArray
    signMessage(const QByteArray& message);

    NvHTTP m_Http;
    std::shared_ptr<NvHttpCancelToken> m_CancelToken;
    int m_ServerPairingVersion = 0;
    X509* m_Cert;
    EVP_PKEY* m_PrivateKey;
};
