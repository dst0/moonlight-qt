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

// Turns Qt's on-disk code caches off for this process. QML: compiled units are never read
// from or written to disk (Qt validates a cached unit only by its URL and an MD5 of the QML
// source, so a planted unit would run inside the app); QML_FORCE_DISK_CACHE, which would
// override the switch, and the cache path are cleared. Qt Quick: the automatic graphics
// pipeline cache (qtpipelinecache-*/qqpc_metal, handed to Metal as a binary archive after
// checking only the QRhi version, device name and OS version) is disabled, and the explicit
// pipeline cache load/save files are cleared. Call before the first QQmlEngine or Qt Quick
// window is created.
void disableDiskCache();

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
