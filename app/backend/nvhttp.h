#pragma once

#include "identitymanager.h"
#include "nvapp.h"
#include "nvaddress.h"

#include <Limelight.h>

#include <atomic>
#include <memory>

#include <QDeadlineTimer>
#include <QMutex>
#include <QUrl>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QWaitCondition>

class NvComputer;

class NvHttpCancelToken
{
public:
    void cancel();
    bool isCancelled() const;
    bool setActiveReply(QNetworkReply* reply);
    void clearActiveReply();
    void markFinished();
    bool isFinished() const;
    bool waitForFinished(int timeoutMs = -1);

private:
    mutable QMutex m_Mutex;
    QWaitCondition m_FinishedCondition;
    std::atomic<bool> m_Cancelled{false};
    bool m_Finished = false;
    QNetworkReply* m_ActiveReply = nullptr;
};

class NvDisplayMode
{
public:
    bool operator==(const NvDisplayMode& other) const
    {
        return width == other.width &&
                height == other.height &&
                refreshRate == other.refreshRate;
    }

    int width;
    int height;
    int refreshRate;
};
Q_DECLARE_TYPEINFO(NvDisplayMode, Q_PRIMITIVE_TYPE);

class GfeHttpResponseException : public std::exception
{
public:
    GfeHttpResponseException(int statusCode, QString message) :
        m_StatusCode(statusCode),
        m_StatusMessage(message.toUtf8())
    {

    }

    const char* what() const throw()
    {
        return m_StatusMessage.constData();
    }

    const char* getStatusMessage() const
    {
        return m_StatusMessage.constData();
    }

    int getStatusCode() const
    {
        return m_StatusCode;
    }

    QString toQString() const
    {
        return QString::fromUtf8(m_StatusMessage) + " (Error " + QString::number(m_StatusCode) + ")";
    }

private:
    int m_StatusCode;
    QByteArray m_StatusMessage;
};

class QtNetworkReplyException : public std::exception
{
public:
    QtNetworkReplyException(QNetworkReply::NetworkError error, QString errorText) :
        m_Error(error),
        m_ErrorText(errorText.toUtf8())
    {

    }

    const char* what() const throw()
    {
        return m_ErrorText.constData();
    }

    const char* getErrorText() const
    {
        return m_ErrorText.constData();
    }

    QNetworkReply::NetworkError getError() const
    {
        return m_Error;
    }

    QString toQString() const
    {
        return QString::fromUtf8(m_ErrorText) + " (Error " + QString::number(m_Error) + ")";
    }

private:
    QNetworkReply::NetworkError m_Error;
    QByteArray m_ErrorText;
};

class NvHTTP : public QObject
{
    Q_OBJECT

public:
    enum NvLogLevel {
        NVLL_NONE,
        NVLL_ERROR,
        NVLL_VERBOSE
    };

    explicit NvHTTP(NvAddress address, uint16_t httpsPort, QSslCertificate serverCert, bool useTrueUid, QNetworkAccessManager* nam = nullptr);

    explicit NvHTTP(NvComputer* computer, QNetworkAccessManager* nam = nullptr);

    static
    int
    getCurrentGame(QString serverInfo);

    QString
    getServerInfo(NvLogLevel logLevel, bool fastFail = false, bool requestPqcManifest = false);

    static
    void
    verifyResponseStatus(QString xml);

    static
    QString
    getXmlString(QString xml,
                 QString tagName);

    static
    QByteArray
    getXmlStringFromHex(QString xml,
                        QString tagName);

    QString
    effectiveUniqueId() const;

    QString
    openConnectionToString(QUrl baseUrl,
                           QString command,
                           QString arguments,
                           int timeoutMs,
                           NvLogLevel logLevel = NvLogLevel::NVLL_VERBOSE);

    QString
    openPairingV2ToString(QString arguments,
                          int timeoutMs,
                          bool requireCnsa2,
                          QSslCertificate& outPeerCert,
                          NvLogLevel logLevel = NvLogLevel::NVLL_VERBOSE);

    void setServerCert(QSslCertificate serverCert);
    void setAddress(NvAddress address);
    void setHttpsPort(uint16_t port);
    void setTrueUid(bool useTrueUid);
    void setCancelToken(std::shared_ptr<NvHttpCancelToken> cancelToken);

    NvAddress address();

    QSslCertificate serverCert();

    uint16_t httpPort();

    uint16_t httpsPort();

    static
    uint16_t
    inferHttpsPort(uint16_t httpPort, uint16_t httpsPort);

    static
    QVector<int>
    parseQuad(QString quad);

    static
    bool
    parseSdsStreamResolution(const QString& xml,
                             int& outWidth,
                             int& outHeight,
                             bool allowOddDimensions = false);

    void
    quitApp();

    void
    startApp(QString verb,
             bool isGfe,
             int appId,
             PSTREAM_CONFIGURATION streamConfig,
             bool sops,
             bool localAudio,
             int gamepadMask,
             bool persistGameControllersOnDisconnect,
             QString& rtspSessionUrl,
             const QString& sdsChromaMode = QString(),
             QString extraQueryParams = QString(),
             bool sdsTileRefinement = false,
             bool sdsLosslessMode = false,
             const QString& sdsLosslessHash = QString(),
             const QString& sdsLosslessEncoder = QString(),
             int sdsTileRefinementThreshold = 10,
             const QString& sdsKemCt = QString());

    QVector<NvApp>
    getAppList();

    // Parses an <applist> response; app names are sanitized for display.
    static
    QVector<NvApp>
    parseAppList(const QString& appxml);

    QImage
    getBoxArt(int appId);

    static
    QVector<NvDisplayMode>
    getDisplayModeList(QString serverInfo);

    QUrl m_BaseUrlHttp;
    QUrl m_BaseUrlHttps;
private:
    QNetworkReply*
    openConnection(QUrl baseUrl,
                   QString command,
                   QString arguments,
                   int timeoutMs,
                   NvLogLevel logLevel);

    QNetworkReply*
    openConnectionInternal(QUrl baseUrl,
                           QString command,
                           QString arguments,
                           int timeoutMs,
                           NvLogLevel logLevel,
                           bool allowUnpinnedPairing,
                           bool requireCnsa2,
                           QSslCertificate* outPeerCert);

    NvAddress m_Address;
    QNetworkAccessManager* m_Nam;
    QSslCertificate m_ServerCert;
    bool m_UseTrueUid;
    std::shared_ptr<NvHttpCancelToken> m_CancelToken;
};
