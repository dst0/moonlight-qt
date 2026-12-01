#pragma once

// secure-desktop-stream: the client UI never loads remote content. Host-controlled strings
// (host names, app names, error messages) are shown in QML; if one of them were ever rendered
// as rich text, an <img src="http://..."> would make Qt Quick fetch it through the engine's
// network access manager and leak the client's public IP. This policy installs a QML
// network access manager that refuses every URL that is not compiled in or on local disk.

#include <QNetworkAccessManager>
#include <QQmlNetworkAccessManagerFactory>

class QQmlEngine;
class QUrl;

namespace QmlNetworkPolicy {

// True only for qrc:, file: and data: URLs.
bool isAllowedUrl(const QUrl& url);

// Installs the local-only factory on the engine. Call before loading any QML.
void install(QQmlEngine& engine);

} // namespace QmlNetworkPolicy

// Network access manager that answers every non-local request with an immediate
// ContentAccessDenied error without opening a connection.
class LocalOnlyNetworkAccessManager : public QNetworkAccessManager
{
    Q_OBJECT

public:
    explicit LocalOnlyNetworkAccessManager(QObject* parent = nullptr);

protected:
    QNetworkReply* createRequest(Operation op, const QNetworkRequest& request,
                                 QIODevice* outgoingData = nullptr) override;
};

class LocalOnlyNetworkAccessManagerFactory : public QQmlNetworkAccessManagerFactory
{
public:
    // Called by the QML engine, possibly from its image loader thread.
    QNetworkAccessManager* create(QObject* parent) override;
};
