#include "qmlnetworkpolicy.h"

#include <QMetaObject>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQmlEngine>
#include <QUrl>

namespace {

// A reply that fails asynchronously (like a real network error) and never touches the network.
class DeniedNetworkReply final : public QNetworkReply
{
public:
    DeniedNetworkReply(QNetworkAccessManager::Operation op, const QNetworkRequest& request, QObject* parent)
        : QNetworkReply(parent)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        setError(QNetworkReply::ContentAccessDenied,
                 QStringLiteral("Remote content is disabled in this client"));
        QMetaObject::invokeMethod(this, [this]() {
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
            emit errorOccurred(QNetworkReply::ContentAccessDenied);
#else
            // Qt before 5.15 (the Steam Link SDK ships 5.14.1) names this signal error()
            emit error(QNetworkReply::ContentAccessDenied);
#endif
            setFinished(true);
            emit finished();
        }, Qt::QueuedConnection);
    }

    void abort() override {}
    qint64 bytesAvailable() const override { return 0; }
    bool isSequential() const override { return true; }

protected:
    qint64 readData(char*, qint64) override { return -1; }
};

} // namespace

bool QmlNetworkPolicy::isAllowedUrl(const QUrl& url)
{
    const QString scheme = url.scheme().toLower();
    return scheme == QLatin1String("qrc") || scheme == QLatin1String("file") || scheme == QLatin1String("data");
}

void QmlNetworkPolicy::disableDiskCache()
{
    qunsetenv("QML_FORCE_DISK_CACHE");
    qunsetenv("QML_DISK_CACHE");
    qunsetenv("QML_DISK_CACHE_PATH");
    qputenv("QML_DISABLE_DISK_CACHE", "1");

    qunsetenv("QSG_RHI_PIPELINE_CACHE_LOAD");
    qunsetenv("QSG_RHI_PIPELINE_CACHE_SAVE");
    qputenv("QSG_RHI_DISABLE_DISK_CACHE", "1");
}

void QmlNetworkPolicy::install(QQmlEngine& engine)
{
    static LocalOnlyNetworkAccessManagerFactory factory;
    engine.setNetworkAccessManagerFactory(&factory);
}

LocalOnlyNetworkAccessManager::LocalOnlyNetworkAccessManager(QObject* parent)
    : QNetworkAccessManager(parent)
{
    // Belt and braces: even an allowed scheme never goes through a proxy.
    setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
}

QNetworkReply* LocalOnlyNetworkAccessManager::createRequest(Operation op, const QNetworkRequest& request,
                                                            QIODevice* outgoingData)
{
    if (op != GetOperation && op != HeadOperation) {
        return new DeniedNetworkReply(op, request, this);
    }
    if (!QmlNetworkPolicy::isAllowedUrl(request.url())) {
        return new DeniedNetworkReply(op, request, this);
    }
    return QNetworkAccessManager::createRequest(op, request, outgoingData);
}

QNetworkAccessManager* LocalOnlyNetworkAccessManagerFactory::create(QObject* parent)
{
    return new LocalOnlyNetworkAccessManager(parent);
}
