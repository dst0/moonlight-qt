#include "backend/computermanager.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"
#include "backend/certpinning.h"
#include "backend/sdslaunchparams.h"
#ifdef Q_OS_DARWIN
#include "backend/keychain_mac.h"
#endif
#include "testcerts.h"

#include <Limelight.h>
#include <QMutex>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QSslServer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

// The unrelated launch path is linked but never exercised by these HTTP tests.
extern "C" const char* LiGetLaunchUrlQueryParameters() { return ""; }

namespace {
QMutex logLock;
QStringList observedLogs;

void collectHttpLogs(QtMsgType, const QMessageLogContext&, const QString& message)
{
    const QMutexLocker locker(&logLock);
    observedLogs.append(message);
}

class ScopedHttpLogCapture
{
public:
    ScopedHttpLogCapture()
    {
        const QMutexLocker locker(&logLock);
        observedLogs.clear();
        m_Previous = qInstallMessageHandler(collectHttpLogs);
    }
    ~ScopedHttpLogCapture() { qInstallMessageHandler(m_Previous); }
    QString text() const
    {
        const QMutexLocker locker(&logLock);
        return observedLogs.join(QLatin1Char('\n'));
    }

private:
    QtMessageHandler m_Previous;
};
}

class TestNvHttp : public QObject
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

    void localServerInfoWorks()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        respond(server, requests, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n"
                "<root status_code=\"200\"><HttpsPort>47984</HttpsPort></root>");
        NvHTTP http(NvAddress("127.0.0.1", server.serverPort()), 0, QSslCertificate(), false);
        QVERIFY(http.getServerInfo(NvHTTP::NVLL_ERROR).contains("HttpsPort"));
        QCOMPARE(requests, 1);
    }

    void verbosePairingRequestOmitsSensitiveQueryFromLog()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        respond(server, requests, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n"
                "<root status_code=\"200\"><paired>1</paired></root>");
        NvHTTP http(NvAddress("127.0.0.1", server.serverPort()), 0, QSslCertificate(), true);
        const QString marker = QStringLiteral("sds-test-only-challenge");
        QString response;
        QString logs;
        {
            const ScopedHttpLogCapture capture;
            response = http.openConnectionToString(http.m_BaseUrlHttp, QStringLiteral("pair"),
                                                   QStringLiteral("clientchallenge=") + marker, 2000,
                                                   NvHTTP::NVLL_VERBOSE);
            logs = capture.text();
        }
        QCOMPARE(requests, 1);
        QVERIFY(response.contains(QStringLiteral("<paired>1</paired>")));
        QVERIFY(logs.contains(QStringLiteral("Executing request:")));
        QVERIFY(!logs.contains(marker));
        QVERIFY(!logs.contains(QStringLiteral("uniqueid=")));
    }

    void redirectsAreRejectedWithoutContactingTheirDestination()
    {
        QTcpServer origin, destination;
        QVERIFY(origin.listen(QHostAddress::LocalHost));
        QVERIFY(destination.listen(QHostAddress::LocalHost));
        int originRequests = 0, destinationRequests = 0;
        respond(origin, originRequests, "HTTP/1.1 302 Found\r\nConnection: close\r\nLocation: http://127.0.0.1:"
                + QByteArray::number(destination.serverPort()) + "/redirect-target\r\n\r\n");
        respond(destination, destinationRequests, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n"
                "<root status_code=\"200\"><HttpsPort>47984</HttpsPort></root>");
        NvHTTP http(NvAddress("127.0.0.1", origin.serverPort()), 0, QSslCertificate(), false);
        bool refused = false;
        try { http.getServerInfo(NvHTTP::NVLL_ERROR); }
        catch (const GfeHttpResponseException&) { refused = true; }
        QCOMPARE(originRequests, 1);
        QCOMPARE(destinationRequests, 0);
        QVERIFY(refused);
    }

    void pinMismatchDoesNotFallbackToHttp()
    {
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("Rejecting TLS connection:.*valid hosts")));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("Rejecting TLS connection:.*self-signed")));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("\"serverinfo\" request failed with error: QNetworkReply::SslHandshakeFailedError")));
        const TestCert pinned = TestCerts::makeSelfSigned("Pinned Host");
        const TestCert impostor = TestCerts::makeSelfSigned("Impostor Host");

        QTcpServer httpServer;
        QVERIFY(httpServer.listen(QHostAddress::LocalHost));
        int httpRequests = 0;
        respond(httpServer, httpRequests, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n"
                "<root status_code=\"200\"><HttpsPort>47984</HttpsPort></root>");

        QSslServer httpsServer;
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setLocalCertificate(impostor.cert());
        sslCfg.setPrivateKey(impostor.key());
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        httpsServer.setSslConfiguration(sslCfg);
        QVERIFY(httpsServer.listen(QHostAddress::LocalHost));
        int httpsRequests = 0;
        connect(&httpsServer, &QSslServer::pendingConnectionAvailable, &httpsServer, [&]() {
            while (QTcpSocket* socket = httpsServer.nextPendingConnection()) {
                ++httpsRequests;
                socket->disconnectFromHost();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });

        NvHTTP http(NvAddress("127.0.0.1", httpServer.serverPort()),
                    httpsServer.serverPort(), pinned.cert(), false);
        int statusCode = 0;
        try {
            http.getServerInfo(NvHTTP::NVLL_ERROR);
        } catch (const GfeHttpResponseException& e) {
            statusCode = e.getStatusCode();
        }
        QTest::qWait(200);
        QCOMPARE(statusCode, 495);
        QCOMPARE(httpRequests, 0);
        QCOMPARE(httpsRequests, 0);
    }

    void rikeyErrorRedaction()
    {
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("\"launch\" request failed with error: QNetworkReply::InternalServerError")));
        const TestCert pinned = TestCerts::makeSelfSigned("Pinned Launch Host");
        QSslServer httpsServer;
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setLocalCertificate(pinned.cert());
        sslCfg.setPrivateKey(pinned.key());
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        httpsServer.setSslConfiguration(sslCfg);
        QVERIFY(httpsServer.listen(QHostAddress::LocalHost));
        connect(&httpsServer, &QSslServer::pendingConnectionAvailable, &httpsServer, [&]() {
            while (QTcpSocket* socket = httpsServer.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
                    if (socket->property("responded").toBool()) return;
                    const auto req = socket->property("req").toByteArray() + socket->readAll();
                    if (!req.contains("\r\n\r\n")) {
                        socket->setProperty("req", req);
                        return;
                    }
                    socket->setProperty("responded", true);
                    socket->write("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 4\r\nConnection: close\r\n\r\nfail");
                    socket->disconnectFromHost();
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });

        NvHTTP http(NvAddress("127.0.0.1", 47989), httpsServer.serverPort(), pinned.cert(), true);
        STREAM_CONFIGURATION cfg{};
        cfg.width = 1920;
        cfg.height = 1080;
        cfg.fps = 60;
        for (size_t i = 0; i < sizeof(cfg.remoteInputAesKey); ++i) {
            cfg.remoteInputAesKey[i] = static_cast<char>(0xAB);
        }
        const QString secretHex = QByteArray(cfg.remoteInputAesKey, sizeof(cfg.remoteInputAesKey)).toHex();

        QString rtspUrl;
        bool caught = false;
        QString errMsg;
        QString errWhat;
        try {
            http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        } catch (const QtNetworkReplyException& e) {
            caught = true;
            errMsg = e.toQString();
            errWhat = QString::fromUtf8(e.what());
        }
        QVERIFY(caught);
        QVERIFY(!errMsg.contains(secretHex, Qt::CaseInsensitive));
        QVERIFY(!errMsg.contains(QStringLiteral("rikey"), Qt::CaseInsensitive));
        QVERIFY(!errMsg.contains(QStringLiteral("uniqueid"), Qt::CaseInsensitive));
        QVERIFY(!errMsg.contains(QLatin1Char('?')));
        QVERIFY(!errWhat.contains(secretHex, Qt::CaseInsensitive));
        QVERIFY(!errWhat.contains(QStringLiteral("rikey"), Qt::CaseInsensitive));
        QVERIFY(!errWhat.contains(QLatin1Char('?')));
    }

    void parsesSdsEncodersAdaptersAndBuildsLaunchQuery()
    {
        const QString serverInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>sds-host-linux</hostname>"
            "<appversion>7.1.431.-1</appversion>"
            "<uniqueid>0123456789ABCDEF</uniqueid>"
            "<HttpsPort>47984</HttpsPort>"
            "<ExternalPort>47989</ExternalPort>"
            "<ServerCodecModeSupport>65793</ServerCodecModeSupport>"
            "<MaxLumaPixelsHEVC>1869449984</MaxLumaPixelsHEVC>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsHostOs>linux</sdsHostOs>"
            "<sdsFeatures>clipboard,files,file_clipboard,focus_context,input_locks,lazy_clipboard,xdnd_drop,host_encoder,host_capture_adapter,host_resolution,host_display_backend,adaptive_tile_refinement</sdsFeatures>"
            "<sdsEncoders>vaapi,vulkan,software</sdsEncoders>"
            "<sdsDisplayBackends>wayland,x11</sdsDisplayBackends>"
            "<sdsDefaultDisplayBackend>wayland</sdsDefaultDisplayBackend>"
            "<sdsSoftwareCodecModeSupport>786689</sdsSoftwareCodecModeSupport>"
            "<sdsAdapters>"
            "  <Adapter><ID>/dev/dri/by-path/pci-0000:01:00.0-render</ID><Name>Example Discrete GPU A (01:00.0)</Name><PciSlot>0000:01:00.0</PciSlot><Default>1</Default><CaptureDefault>0</CaptureDefault></Adapter>"
            "  <Adapter><ID>/dev/dri/by-path/pci-0000:02:00.0-render</ID><Name>Example Discrete GPU B (02:00.0)</Name><PciSlot>0000:02:00.0</PciSlot><Default>0</Default><CaptureDefault>1</CaptureDefault></Adapter>"
            "</sdsAdapters>"
            "</root>");

        NvHTTP http(NvAddress(QStringLiteral("127.0.0.1"), 47989), 47984, QSslCertificate(), true);
        NvComputer pc(http, serverInfo);
        QCOMPARE(pc.sdsVersion, 1);
        QCOMPARE(pc.sdsHostOs, QStringLiteral("linux"));
        QCOMPARE(pc.resolvedHostOs(), QStringLiteral("linux"));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("focus_context")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("input_locks")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("host_encoder")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("host_capture_adapter")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("host_resolution")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("host_display_backend")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("adaptive_tile_refinement")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("lazy_clipboard")));
        QVERIFY(pc.hasSdsFeature(QStringLiteral("xdnd_drop")));
        QCOMPARE(pc.sdsDisplayBackends, (QStringList{QStringLiteral("wayland"), QStringLiteral("x11")}));
        QCOMPARE(pc.sdsDefaultDisplayBackend, QStringLiteral("wayland"));
        QCOMPARE(pc.sdsEncoders, (QStringList{QStringLiteral("vaapi"), QStringLiteral("vulkan"), QStringLiteral("software")}));
        QCOMPARE(pc.sdsSoftwareCodecModeSupport, 786689);
        QCOMPARE(pc.sdsAdapters.size(), 2);
        QCOMPARE(pc.sdsAdapters[0].id, QStringLiteral("/dev/dri/by-path/pci-0000:01:00.0-render"));
        QCOMPARE(pc.sdsAdapters[0].pciSlot, QStringLiteral("0000:01:00.0"));
        QVERIFY(pc.sdsAdapters[0].isDefault);
        QVERIFY(!pc.sdsAdapters[0].isCaptureDefault);
        QCOMPARE(pc.sdsAdapters[1].name, QStringLiteral("Example Discrete GPU B (02:00.0)"));
        QCOMPARE(pc.sdsAdapters[1].pciSlot, QStringLiteral("0000:02:00.0"));
        QVERIFY(!pc.sdsAdapters[1].isDefault);
        QVERIFY(pc.sdsAdapters[1].isCaptureDefault);

        // Effective codec modes: software encoder uses sdsSoftwareCodecModeSupport (enabling H264 4:4:4 even if idle GPU had none)
        const int gpuOnlyModes = SCM_H264 | SCM_HEVC;
        QCOMPARE(SdsLaunch::effectiveServerCodecModeSupport(
                     false, true, gpuOnlyModes, SCM_H264 | SCM_H264_HIGH8_444,
                     StreamingPreferences::HEC_SOFTWARE),
                 SCM_H264 | SCM_H264_HIGH8_444);
        QCOMPARE(SdsLaunch::effectiveServerCodecModeSupport(
                     false, true, gpuOnlyModes, 0,
                     StreamingPreferences::HEC_SOFTWARE),
                 SCM_H264 | SCM_H264_HIGH8_444);
        QCOMPARE(SdsLaunch::effectiveServerCodecModeSupport(
                     false, true, gpuOnlyModes, SCM_H264 | SCM_H264_HIGH8_444,
                     StreamingPreferences::HEC_HARDWARE_VAAPI),
                 gpuOnlyModes);

        // Software HEVC support reflects sdsSoftwareCodecModeSupport SCM_MASK_HEVC rather than hardware maxLumaPixelsHEVC
        QVERIFY(!SdsLaunch::isHostHevcSupported(false, true, 1869449984, SCM_H264 | SCM_H264_HIGH8_444,
                                                StreamingPreferences::HEC_SOFTWARE));
        QVERIFY(SdsLaunch::isHostHevcSupported(false, true, 0, SCM_H264 | SCM_H264_HIGH8_444 | SCM_HEVC | SCM_HEVC_REXT8_444,
                                               StreamingPreferences::HEC_SOFTWARE));
        QVERIFY(SdsLaunch::shouldPreferSoftwareH264Yuv444(
                    false, true, StreamingPreferences::HEC_SOFTWARE,
                    StreamingPreferences::VCC_AUTO, true, SCM_H264 | SCM_H264_HIGH8_444));
        QVERIFY(!SdsLaunch::shouldPreferSoftwareH264Yuv444(
                    false, true, StreamingPreferences::HEC_SOFTWARE,
                    StreamingPreferences::VCC_FORCE_HEVC, true, SCM_H264 | SCM_H264_HIGH8_444));

        // Query parameters: default match/revert unchecked, valid adapter included, stale adapter dropped, mismatch guard on revert
        const QString defaultQuery = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), false, false, false);
        QCOMPARE(defaultQuery, QStringLiteral("&sdsEncoder=auto&sdsHevc=0&sdsMatchRes=0&sdsRevertRes=0"));

        // Stale revert=true with match=false must NEVER send sdsRevertRes=1
        const QString edgeRevertOff = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_HARDWARE_VULKAN,
                    pc.sdsAdapters, QStringLiteral("/dev/dri/by-path/pci-9999:00:00.0-render"), true, false, true);
        QCOMPARE(edgeRevertOff, QStringLiteral("&sdsEncoder=vulkan&sdsHevc=1&sdsMatchRes=0&sdsRevertRes=0"));

        // Valid adapter + independent capture adapter + match without revert
        const QString matchKeep = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_SOFTWARE,
                    pc.sdsAdapters, pc.sdsAdapters[1].id, true, true, false,
                    true, pc.sdsAdapters[0].id);
        QVERIFY(matchKeep.contains(QStringLiteral("&sdsEncoder=software")));
        QVERIFY(matchKeep.contains(QStringLiteral("&sdsAdapter=%2Fdev%2Fdri%2Fby-path%2Fpci-0000%3A02%3A00.0-render")));
        QVERIFY(matchKeep.contains(QStringLiteral("&sdsCaptureAdapter=%2Fdev%2Fdri%2Fby-path%2Fpci-0000%3A01%3A00.0-render")));
        QVERIFY(matchKeep.contains(QStringLiteral("&sdsHevc=1&sdsMatchRes=1&sdsRevertRes=0")));

        // Unknown capture adapter ID must be dropped fail-closed
        const QString unknownCaptureDropped = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), false, false, false,
                    true, QStringLiteral("/dev/dri/by-path/pci-9999:00:00.0-render"));
        QVERIFY(!unknownCaptureDropped.contains(QStringLiteral("sdsCaptureAdapter")));

        // Match + explicit revert checked
        const QString matchAndRevert = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_HARDWARE_VAAPI,
                    pc.sdsAdapters, QString(), false, true, true);
        QCOMPARE(matchAndRevert, QStringLiteral("&sdsEncoder=vaapi&sdsHevc=0&sdsMatchRes=1&sdsRevertRes=1"));

        // Nvidia GFE host receives zero sds query params
        QCOMPARE(SdsLaunch::buildLaunchExtraQueryParams(
                     true, true, true, StreamingPreferences::HEC_SOFTWARE,
                     pc.sdsAdapters, pc.sdsAdapters[0].id, true, true, true,
                     true, pc.sdsAdapters[1].id,
                     true, pc.sdsDisplayBackends, QStringLiteral("wayland")),
                 QString());

        // Linux dual-backend display selector: valid override included, unknown/empty omitted, non-advertising host omitted
        const QString wlLaunch = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), true, false, false,
                    false, QString(),
                    true, pc.sdsDisplayBackends, QStringLiteral("wayland"));
        QVERIFY(wlLaunch.contains(QStringLiteral("&sdsDisplayBackend=wayland")));

        const QString x11Launch = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), true, false, false,
                    false, QString(),
                    true, pc.sdsDisplayBackends, QStringLiteral("x11"));
        QVERIFY(x11Launch.contains(QStringLiteral("&sdsDisplayBackend=x11")));

        const QString badBackendDropped = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), true, false, false,
                    false, QString(),
                    true, pc.sdsDisplayBackends, QStringLiteral("cocoa"));
        QVERIFY(!badBackendDropped.contains(QStringLiteral("sdsDisplayBackend")));

        const QString nonLinuxHostOmitted = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), true, false, false,
                    false, QString(),
                    false, QStringList(), QStringLiteral("wayland"));
        QVERIFY(!nonLinuxHostOmitted.contains(QStringLiteral("sdsDisplayBackend")));

        const QString emptyBackendOmitted = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_AUTO,
                    pc.sdsAdapters, QString(), true, false, false,
                    false, QString(),
                    true, pc.sdsDisplayBackends, QString());
        QVERIFY(!emptyBackendOmitted.contains(QStringLiteral("sdsDisplayBackend")));

        // Host encoder capability filtering falls back unsupported saved encoders to auto
        const QStringList vaapiAndSw{QStringLiteral("vaapi"), QStringLiteral("software")};
        QCOMPARE(SdsLaunch::effectiveHostEncoder(StreamingPreferences::HEC_HARDWARE_VAAPI, vaapiAndSw),
                 StreamingPreferences::HEC_HARDWARE_VAAPI);
        QCOMPARE(SdsLaunch::effectiveHostEncoder(StreamingPreferences::HEC_HARDWARE_VULKAN, vaapiAndSw),
                 StreamingPreferences::HEC_AUTO);
        QCOMPARE(SdsLaunch::effectiveHostEncoder(StreamingPreferences::HEC_HARDWARE_VULKAN, QStringList()),
                 StreamingPreferences::HEC_HARDWARE_VULKAN);

        const QString supportedEncoderLaunch = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_HARDWARE_VAAPI,
                    pc.sdsAdapters, QString(), false, false, false,
                    false, QString(),
                    false, QStringList(), QString(),
                    vaapiAndSw);
        QVERIFY(supportedEncoderLaunch.contains(QStringLiteral("&sdsEncoder=vaapi")));

        const QString unsupportedEncoderFallback = SdsLaunch::buildLaunchExtraQueryParams(
                    false, true, true, StreamingPreferences::HEC_HARDWARE_VULKAN,
                    pc.sdsAdapters, QString(), false, false, false,
                    false, QString(),
                    false, QStringList(), QString(),
                    vaapiAndSw);
        QVERIFY(unsupportedEncoderFallback.contains(QStringLiteral("&sdsEncoder=auto")));

        // Default display backend not present in sdsDisplayBackends must be rejected
        const QString mismatchedDefaultInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>sds-host-x11-only</hostname>"
            "<appversion>7.1.431.-1</appversion>"
            "<uniqueid>0123456789ABCDEF</uniqueid>"
            "<HttpsPort>47984</HttpsPort>"
            "<ExternalPort>47989</ExternalPort>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsFeatures>host_display_backend</sdsFeatures>"
            "<sdsDisplayBackends>x11</sdsDisplayBackends>"
            "<sdsDefaultDisplayBackend>wayland</sdsDefaultDisplayBackend>"
            "</root>");
        NvComputer mismatchedDefaultPc(http, mismatchedDefaultInfo);
        QCOMPARE(mismatchedDefaultPc.sdsDisplayBackends, (QStringList{QStringLiteral("x11")}));
        QVERIFY(mismatchedDefaultPc.sdsDefaultDisplayBackend.isEmpty());

        // NvComputer::update() updates/clears sdsDisplayBackends & sdsDefaultDisplayBackend across host switches
        const QString singleBackendInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>sds-host-linux</hostname>"
            "<appversion>7.1.431.-1</appversion>"
            "<uniqueid>0123456789ABCDEF</uniqueid>"
            "<HttpsPort>47984</HttpsPort>"
            "<ExternalPort>47989</ExternalPort>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsFeatures>host_display_backend</sdsFeatures>"
            "<sdsDisplayBackends>x11</sdsDisplayBackends>"
            "<sdsDefaultDisplayBackend>x11</sdsDefaultDisplayBackend>"
            "</root>");
        NvComputer singleBackendPc(http, singleBackendInfo);
        QVERIFY(pc.update(singleBackendPc));
        QCOMPARE(pc.sdsDisplayBackends, (QStringList{QStringLiteral("x11")}));
        QCOMPARE(pc.sdsDefaultDisplayBackend, QStringLiteral("x11"));

        const QString nonLinuxInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>sds-host-windows</hostname>"
            "<appversion>7.1.431.-1</appversion>"
            "<uniqueid>0123456789ABCDEF</uniqueid>"
            "<HttpsPort>47984</HttpsPort>"
            "<ExternalPort>47989</ExternalPort>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsFeatures>clipboard,files</sdsFeatures>"
            "</root>");
        NvComputer nonLinuxPc(http, nonLinuxInfo);
        QVERIFY(pc.update(nonLinuxPc));
        QVERIFY(pc.sdsDisplayBackends.isEmpty());
        QVERIFY(pc.sdsDefaultDisplayBackend.isEmpty());
        QVERIFY(!pc.hasSdsFeature(QStringLiteral("host_display_backend")));
    }

    void startAppSdsChromaModeSignalsPacked444WithoutHdrMode()
    {
        const TestCert pinned = TestCerts::makeSelfSigned("Pinned Chroma Host");
        QSslServer httpsServer;
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setLocalCertificate(pinned.cert());
        sslCfg.setPrivateKey(pinned.key());
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        httpsServer.setSslConfiguration(sslCfg);
        QVERIFY(httpsServer.listen(QHostAddress::LocalHost));

        QStringList capturedRequests;
        connect(&httpsServer, &QSslServer::pendingConnectionAvailable, &httpsServer, [&]() {
            while (QTcpSocket* socket = httpsServer.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [socket, &capturedRequests]() {
                    if (socket->property("responded").toBool()) return;
                    const auto req = socket->property("req").toByteArray() + socket->readAll();
                    if (!req.contains("\r\n\r\n")) {
                        socket->setProperty("req", req);
                        return;
                    }
                    socket->setProperty("responded", true);
                    capturedRequests.append(QString::fromUtf8(req.split('\n').first()));
                    const QByteArray body = "<root status_code=\"200\"><sessionUrl0>rtsp://127.0.0.1:48010</sessionUrl0></root>";
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
                                  "\r\nConnection: close\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });

        NvHTTP http(NvAddress("127.0.0.1", 47989), httpsServer.serverPort(), pinned.cert(), true);
        STREAM_CONFIGURATION cfg{};
        cfg.width = 1920;
        cfg.height = 1080;
        cfg.fps = 60;
        cfg.supportedVideoFormats = VIDEO_FORMAT_H265_MAIN10;

        QString rtspUrl;
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QStringLiteral("ycocgr_p010_a1"));
        QCOMPARE(rtspUrl, QStringLiteral("rtsp://127.0.0.1:48010"));
        QCOMPARE(capturedRequests.size(), 1);
        QVERIFY(capturedRequests[0].contains(QStringLiteral("mode=1920x1080x60")));
        QVERIFY(capturedRequests[0].contains(QStringLiteral("sdsChromaMode=ycocgr_p010_a1")));
        QVERIFY(!capturedRequests[0].contains(QStringLiteral("hdrMode=1")));

        // Standard 10-bit HDR without sdsChromaMode still sends hdrMode=1
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        QCOMPARE(capturedRequests.size(), 2);
        QVERIFY(capturedRequests[1].contains(QStringLiteral("hdrMode=1")));
        QVERIFY(!capturedRequests[1].contains(QStringLiteral("sdsChromaMode")));
        QVERIFY(!capturedRequests[1].contains(QStringLiteral("sdsTileRefinement")));

        // Adaptive tile refinement sends sdsTileRefinement=1 and sdsTileRefinementThreshold, and suppresses hdrMode=1
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), true);
        QCOMPARE(capturedRequests.size(), 3);
        QVERIFY(capturedRequests[2].contains(QStringLiteral("sdsTileRefinement=1")));
        QVERIFY(capturedRequests[2].contains(QStringLiteral("sdsTileRefinementThreshold=10")));
        QVERIFY(!capturedRequests[2].contains(QStringLiteral("hdrMode=1")));
        QVERIFY(!capturedRequests[2].contains(QStringLiteral("sdsChromaMode")));

        // Custom thresholds (0, 26) and clamping (-5 -> 0, 99 -> 32)
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), true, false, QString(), QString(), 0);
        QCOMPARE(capturedRequests.size(), 4);
        QVERIFY(capturedRequests[3].contains(QStringLiteral("sdsTileRefinement=1&sdsTileRefinementThreshold=0")));

        http.startApp(QStringLiteral("resume"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), true, false, QString(), QString(), 26);
        QCOMPARE(capturedRequests.size(), 5);
        QVERIFY(capturedRequests[4].contains(QStringLiteral("sdsTileRefinement=1&sdsTileRefinementThreshold=26")));

        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), true, false, QString(), QString(), -5);
        QCOMPARE(capturedRequests.size(), 6);
        QVERIFY(capturedRequests[5].contains(QStringLiteral("sdsTileRefinementThreshold=0")));

        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), true, false, QString(), QString(), 99);
        QCOMPARE(capturedRequests.size(), 7);
        QVERIFY(capturedRequests[6].contains(QStringLiteral("sdsTileRefinementThreshold=32")));

        // Lossless mode suppresses both sdsTileRefinement and sdsTileRefinementThreshold
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false,
                      rtspUrl, QString(), QString(), true, true, QStringLiteral("crc32c"), QStringLiteral("auto"), 0);
        QCOMPARE(capturedRequests.size(), 8);
        QVERIFY(capturedRequests[7].contains(QStringLiteral("sdsLosslessMode=1")));
        QVERIFY(!capturedRequests[7].contains(QStringLiteral("sdsTileRefinement")));
        QVERIFY(!capturedRequests[7].contains(QStringLiteral("sdsTileRefinementThreshold")));
    }

    void startAppParsesBoundedEvenSdsStreamResolution()
    {
        int outW = 0, outH = 0;
        QVERIFY(NvHTTP::parseSdsStreamResolution(
            QStringLiteral("<root status_code=\"200\"><sdsStreamWidth>2560</sdsStreamWidth><sdsStreamHeight>1440</sdsStreamHeight></root>"),
            outW, outH));
        QCOMPARE(outW, 2560);
        QCOMPARE(outH, 1440);

        // Odd, missing, or out-of-bounds (< 64 or > 7680x4320) dimensions are rejected
        QVERIFY(!NvHTTP::parseSdsStreamResolution(
            QStringLiteral("<root status_code=\"200\"><sdsStreamWidth>2561</sdsStreamWidth><sdsStreamHeight>1440</sdsStreamHeight></root>"),
            outW, outH));
        QVERIFY(!NvHTTP::parseSdsStreamResolution(
            QStringLiteral("<root status_code=\"200\"><sdsStreamWidth>32</sdsStreamWidth><sdsStreamHeight>32</sdsStreamHeight></root>"),
            outW, outH));
        QVERIFY(!NvHTTP::parseSdsStreamResolution(
            QStringLiteral("<root status_code=\"200\"><sdsStreamWidth>16384</sdsStreamWidth><sdsStreamHeight>16384</sdsStreamHeight></root>"),
            outW, outH));
        QVERIFY(!NvHTTP::parseSdsStreamResolution(
            QStringLiteral("<root status_code=\"200\"><sessionUrl0>rtsp://127.0.0.1:48010</sessionUrl0></root>"),
            outW, outH));

        // End-to-end startApp updates STREAM_CONFIGURATION on Sunshine (!isGfe) and ignores GFE or invalid values
        const TestCert pinned = TestCerts::makeSelfSigned("Pinned StreamRes Host");
        QSslServer httpsServer;
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setLocalCertificate(pinned.cert());
        sslCfg.setPrivateKey(pinned.key());
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        httpsServer.setSslConfiguration(sslCfg);
        QVERIFY(httpsServer.listen(QHostAddress::LocalHost));

        QByteArray nextXmlBody = "<root status_code=\"200\"><sessionUrl0>rtsp://127.0.0.1:48010</sessionUrl0>"
                                 "<sdsStreamWidth>2560</sdsStreamWidth><sdsStreamHeight>1440</sdsStreamHeight></root>";
        connect(&httpsServer, &QSslServer::pendingConnectionAvailable, &httpsServer, [&]() {
            while (QTcpSocket* socket = httpsServer.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [socket, &nextXmlBody]() {
                    if (socket->property("responded").toBool()) return;
                    const auto req = socket->property("req").toByteArray() + socket->readAll();
                    if (!req.contains("\r\n\r\n")) {
                        socket->setProperty("req", req);
                        return;
                    }
                    socket->setProperty("responded", true);
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(nextXmlBody.size()) +
                                  "\r\nConnection: close\r\n\r\n" + nextXmlBody);
                    socket->disconnectFromHost();
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });

        NvHTTP http(NvAddress("127.0.0.1", 47989), httpsServer.serverPort(), pinned.cert(), true);
        STREAM_CONFIGURATION cfg{};
        cfg.width = 1920;
        cfg.height = 1080;
        cfg.fps = 60;
        cfg.supportedVideoFormats = VIDEO_FORMAT_H264;

        QString rtspUrl;
        http.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        QCOMPARE(cfg.width, 2560);
        QCOMPARE(cfg.height, 1440);

        // GFE responses never mutate cfg.width/cfg.height via sdsStreamWidth/Height
        cfg.width = 1920;
        cfg.height = 1080;
        http.startApp(QStringLiteral("launch"), true, 1, &cfg, false, false, 0, false, rtspUrl);
        QCOMPARE(cfg.width, 1920);
        QCOMPARE(cfg.height, 1080);

        // Out-of-bounds response leaves cfg.width/cfg.height untouched
        nextXmlBody = "<root status_code=\"200\"><sessionUrl0>rtsp://127.0.0.1:48010</sessionUrl0>"
                      "<sdsStreamWidth>16384</sdsStreamWidth><sdsStreamHeight>16384</sdsStreamHeight></root>";
        http.startApp(QStringLiteral("resume"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        QCOMPARE(cfg.width, 1920);
        QCOMPARE(cfg.height, 1080);
    }

    void sdsBuildCommitAndVersionParsing()
    {
        NvHTTP http(NvAddress(QStringLiteral("192.168.10.16"), 47989), 47984, QSslCertificate(), false);
        const QString serverInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>host-a</hostname>"
            "<uniqueid>01234567-89ab-cdef-0123-456789abcdef</uniqueid>"
            "<mac>00:11:22:33:44:55</mac>"
            "<PairStatus>1</PairStatus>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsBuildCommit>49339115ABCDEF0123456789ABCDEF0123456789</sdsBuildCommit>"
            "<sdsBuildVersion>2026.1207.100000</sdsBuildVersion>"
            "</root>");
        NvComputer pc(http, serverInfo);
        QCOMPARE(pc.sdsBuildCommit, QStringLiteral("49339115abcdef0123456789abcdef0123456789"));
        QCOMPARE(pc.sdsBuildVersion, QStringLiteral("2026.1207.100000"));

        // Invalid commit/version values must be ignored instead of stored
        const QString dirtyServerInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>host-a</hostname>"
            "<uniqueid>01234567-89ab-cdef-0123-456789abcdef</uniqueid>"
            "<mac>00:11:22:33:44:55</mac>"
            "<PairStatus>1</PairStatus>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsBuildCommit>not-a-hex-sha</sdsBuildCommit>"
            "<sdsBuildVersion>1.0;rm -rf /</sdsBuildVersion>"
            "</root>");
        NvComputer badPc(http, dirtyServerInfo);
        QVERIFY(badPc.sdsBuildCommit.isEmpty());
        QVERIFY(badPc.sdsBuildVersion.isEmpty());

        const QString leadingDashVerInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>host-a</hostname>"
            "<uniqueid>01234567-89ab-cdef-0123-456789abcdef</uniqueid>"
            "<mac>00:11:22:33:44:55</mac>"
            "<PairStatus>1</PairStatus>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsBuildVersion>-1.0.0</sdsBuildVersion>"
            "</root>");
        NvComputer dashVerPc(http, leadingDashVerInfo);
        QVERIFY(dashVerPc.sdsBuildVersion.isEmpty());

        // NvComputer::update propagates changed sdsBuildCommit and sdsBuildVersion
        const QString updatedServerInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>host-a</hostname>"
            "<uniqueid>01234567-89ab-cdef-0123-456789abcdef</uniqueid>"
            "<mac>00:11:22:33:44:55</mac>"
            "<PairStatus>1</PairStatus>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsBuildCommit>deadbeef00112233445566778899aabbccddeeff</sdsBuildCommit>"
            "<sdsBuildVersion>2026.1207.220000</sdsBuildVersion>"
            "</root>");
        NvComputer nextPc(http, updatedServerInfo);
        QVERIFY(pc.update(nextPc));
        QCOMPARE(pc.sdsBuildCommit, QStringLiteral("deadbeef00112233445566778899aabbccddeeff"));
        QCOMPARE(pc.sdsBuildVersion, QStringLiteral("2026.1207.220000"));
    }

    void sdsFleetHostsIncludesUnknownPairStateWithServerCertAndIpv6Fallback()
    {
        const TestCert pinned = TestCerts::makeSelfSigned("IPv6 Fleet Host");
        {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.beginWriteArray(QStringLiteral("hosts"));

            // Host 0: PS_UNKNOWN (persisted, not polled yet) with pinned serverCert and only IPv6 address
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("ipv6-host"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("11111111-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("ipv6address"), QStringLiteral("fd00::1234"));
            settings.setValue(QStringLiteral("ipv6port"), 47989);
            settings.setValue(QStringLiteral("srvcert"), pinned.cert().toPem());

            // Host 1: PS_UNKNOWN without serverCert -> must NOT be included
            settings.setArrayIndex(1);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("unpaired-host"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("22222222-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.99"));
            settings.setValue(QStringLiteral("localport"), 47989);

            settings.endArray();
            settings.sync();
        }

        ComputerManager cm(nullptr);
        const QVariantList fleet = cm.sdsFleetHosts();
        QCOMPARE(fleet.size(), 1);
        const QVariantMap item = fleet.at(0).toMap();
        QCOMPARE(item.value(QStringLiteral("uuid")).toString(), QStringLiteral("11111111-2222-3333-4444-555555555555"));
        QCOMPARE(item.value(QStringLiteral("hostIp")).toString(), QStringLiteral("fd00::1234"));
        QCOMPARE(item.value(QStringLiteral("paired")).toBool(), true);
        QVERIFY(!item.value(QStringLiteral("pinnedCertSha256")).toString().isEmpty());

        // Deleting host signals computerRemoved after removing from m_KnownHosts
        QSignalSpy removedSpy(&cm, &ComputerManager::computerRemoved);
        const QVector<NvComputer*> computers = cm.getComputers();
        NvComputer* ipv6Pc = nullptr;
        for (NvComputer* pc : computers) {
            if (pc && pc->uuid == QStringLiteral("11111111-2222-3333-4444-555555555555")) {
                ipv6Pc = pc;
                break;
            }
        }
        QVERIFY(ipv6Pc != nullptr);
        cm.deleteHost(ipv6Pc);
        QTRY_COMPARE_WITH_TIMEOUT(removedSpy.count(), 1, 5000);
        QCOMPARE(removedSpy.at(0).at(0).toString(), QStringLiteral("11111111-2222-3333-4444-555555555555"));
        QVERIFY(cm.sdsFleetHosts().isEmpty());

        QSettings settings;
        settings.remove(QStringLiteral("hosts"));
        settings.remove(QStringLiteral("hostsbackup"));
        settings.sync();
    }

    void quitCompletesWithoutPolling()
    {
        // The CLI 'quit' stops polling as soon as it has found the host. Quitting must still report
        // completion: before the fix it waited for a poll that never came, and the process hung.
        const TestCert pinned = TestCerts::makeSelfSigned("Quit Host");
        {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.beginWriteArray(QStringLiteral("hosts"));
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("quit-host"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("33333333-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.98"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("srvcert"), pinned.cert().toPem());
            settings.endArray();
            settings.sync();
        }

        ComputerManager cm(nullptr);
        NvComputer* pc = nullptr;
        for (NvComputer* candidate : cm.getComputers()) {
            if (candidate && candidate->uuid == QStringLiteral("33333333-2222-3333-4444-555555555555")) {
                pc = candidate;
            }
        }
        QVERIFY(pc != nullptr);
        QCOMPARE(pc->currentGameId, 0);  // nothing running: no request goes to the host

        QSignalSpy completedSpy(&cm, &ComputerManager::quitAppCompleted);
        cm.quitRunningApp(pc);
        QTRY_COMPARE_WITH_TIMEOUT(completedSpy.count(), 1, 5000);
        QVERIFY(!completedSpy.at(0).at(0).isValid());  // no error
        {
            QReadLocker lock(&pc->lock);
            QCOMPARE(pc->currentGameId, 0);
        }
        // A later state change must not report the same quit a second time.
        QTest::qWait(200);
        QCOMPARE(completedSpy.count(), 1);

        QSettings settings;
        settings.remove(QStringLiteral("hosts"));
        settings.remove(QStringLiteral("hostsbackup"));
        settings.sync();
    }

    void parseSdsStreamResolutionAllowsOddOnlyForLossless()
    {
        const QString oddXml = QStringLiteral(
            "<root status_code=\"200\">"
            "<sdsStreamWidth>1729</sdsStreamWidth>"
            "<sdsStreamHeight>1117</sdsStreamHeight>"
            "</root>");
        int w = 0, h = 0;
        QVERIFY(!NvHTTP::parseSdsStreamResolution(oddXml, w, h, false));
        QVERIFY(NvHTTP::parseSdsStreamResolution(oddXml, w, h, true));
        QCOMPARE(w, 1729);
        QCOMPARE(h, 1117);

        const QString outOfBoundsXml = QStringLiteral(
            "<root status_code=\"200\">"
            "<sdsStreamWidth>63</sdsStreamWidth>"
            "<sdsStreamHeight>1081</sdsStreamHeight>"
            "</root>");
        QVERIFY(!NvHTTP::parseSdsStreamResolution(outOfBoundsXml, w, h, true));
    }

    void sdsPairingVersionAndGcmAadNegotiation()
    {
        const TestCert p384 = TestCerts::makeSelfSignedP384("SdsHost");
        const QString xmlV2 = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>host</hostname>"
            "<uniqueid>12345678-1234-1234-1234-1234567890ab</uniqueid>"
            "<PairingVersion>2</PairingVersion>"
            "<sdsVersion>1</sdsVersion>"
            "<sdsPairingVersion>2</sdsPairingVersion>"
            "<sdsGcmAad>1</sdsGcmAad>"
            "</root>");
        NvHTTP http(NvAddress("127.0.0.1", 47989), 47984, p384.cert(), true);
        NvComputer comp(http, xmlV2);
        QCOMPARE(comp.sdsPairingVersion, 2);

        // Mixed-version host omitting sdsGcmAad rejects when requireCnsa2=true and disables AAD when requireCnsa2=false
        QSslServer httpsSrv;
        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(p384.cert());
        srvCfg.setPrivateKey(p384.key());
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        srvCfg.setProtocol(QSsl::TlsV1_3OrLater);
        httpsSrv.setSslConfiguration(srvCfg);
        QVERIFY(httpsSrv.listen(QHostAddress::LocalHost, 0));

        QString lastQuery;
        QByteArray replyBody = "<root status_code=\"200\"><sessionUrl0>rtspenc://127.0.0.1:48010</sessionUrl0><gamesession>1</gamesession></root>";
        connect(&httpsSrv, &QSslServer::pendingConnectionAvailable, &httpsSrv, [&]() {
            while (QTcpSocket* sock = httpsSrv.nextPendingConnection()) {
                auto* buf = new QByteArray();
                connect(sock, &QTcpSocket::readyRead, sock, [sock, buf, &lastQuery, &replyBody]() {
                    buf->append(sock->readAll());
                    if (!buf->contains("\r\n\r\n")) {
                        return;
                    }
                    const int lineEnd = buf->indexOf("\r\n");
                    lastQuery = QString::fromUtf8(buf->left(lineEnd));
                    const QByteArray wire =
                        "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(replyBody.size()) +
                        "\r\nConnection: close\r\n\r\n" + replyBody;
                    sock->write(wire);
                    sock->disconnectFromHost();
                    delete buf;
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });

        NvHTTP tlsHttp(NvAddress("127.0.0.1", 47989), httpsSrv.serverPort(), p384.cert(), true);
        STREAM_CONFIGURATION cfg{};
        cfg.width = 1920;
        cfg.height = 1080;
        cfg.fps = 60;
        cfg.remoteInputAesKeyLength = 32;
        memset(cfg.remoteInputAesKey256, 0x33, sizeof(cfg.remoteInputAesKey256));
        cfg.requireCnsa2 = true;
        cfg.enableGcmAad = true;

        QString rtspUrl;
        bool rejectedMissingAad = false;
        try {
            tlsHttp.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        } catch (const GfeHttpResponseException& e) {
            rejectedMissingAad = (e.getStatusCode() == 403);
        }
        QVERIFY(rejectedMissingAad);
        QVERIFY(lastQuery.contains(QStringLiteral("sdsGcmAad=1")));

        // Mixed-version compatibility when requireCnsa2=false disables enableGcmAad gracefully
        cfg.requireCnsa2 = false;
        cfg.enableGcmAad = true;
        tlsHttp.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        QVERIFY(!cfg.enableGcmAad);

        // When host returns <sdsGcmAad>1</sdsGcmAad>, requireCnsa2=true succeeds and keeps enableGcmAad=true
        replyBody = "<root status_code=\"200\"><sessionUrl0>rtspenc://127.0.0.1:48010</sessionUrl0><gamesession>1</gamesession><sdsGcmAad>1</sdsGcmAad></root>";
        cfg.requireCnsa2 = true;
        cfg.enableGcmAad = true;
        tlsHttp.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        QVERIFY(cfg.enableGcmAad);

        // When enableChannelKdf=true, startApp sends &sdsChannelKdf=1 and requires <sdsChannelKdf>1</sdsChannelKdf> under requireCnsa2
        cfg.enableChannelKdf = true;
        bool rejectedMissingKdf = false;
        try {
            tlsHttp.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        } catch (const GfeHttpResponseException& e) {
            rejectedMissingKdf = (e.getStatusCode() == 403);
        }
        QVERIFY(rejectedMissingKdf);
        QVERIFY(lastQuery.contains(QStringLiteral("sdsChannelKdf=1")));

        replyBody = "<root status_code=\"200\"><sessionUrl0>rtspenc://127.0.0.1:48010</sessionUrl0><gamesession>1</gamesession><sdsGcmAad>1</sdsGcmAad><sdsChannelKdf>1</sdsChannelKdf></root>";
        tlsHttp.startApp(QStringLiteral("launch"), false, 1, &cfg, false, false, 0, false, rtspUrl);
        QVERIFY(cfg.enableChannelKdf);
    }

    void unpinnedGetServerInfoPrefersCnsa2Tls13AndRejectsDowngrade()
    {
        const TestCert p384 = TestCerts::makeSelfSignedP384("TlsDiscoveryHost");
        QTcpServer httpServer;
        QVERIFY(httpServer.listen(QHostAddress::LocalHost));
        int httpRequests = 0;
        respond(httpServer, httpRequests, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n"
                "<root status_code=\"200\"><HttpsPort>47984</HttpsPort></root>");

        QSslServer httpsServer;
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setLocalCertificate(p384.cert());
        sslCfg.setPrivateKey(p384.key());
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        sslCfg.setProtocol(QSsl::TlsV1_3OrLater);
        sslCfg.setBackendConfigurationOption("Groups", CertPinning::cnsa2TlsGroups().toUtf8());
        httpsServer.setSslConfiguration(sslCfg);
        QVERIFY(httpsServer.listen(QHostAddress::LocalHost, 0));

        int httpsRequests = 0;
        QByteArray httpsReply =
            "<root status_code=\"200\">"
            "<hostname>DiscoveryHost</hostname>"
            "<uniqueid>abcdef01-2345-6789-abcd-ef0123456789</uniqueid>"
            "<PairStatus>0</PairStatus>"
            "<sdsPairingVersion>2</sdsPairingVersion>"
            "<sdsCnsa2Required>1</sdsCnsa2Required>"
            "<sdsChannelKdf>1</sdsChannelKdf>"
            "</root>";
        QByteArray httpsStatus = "200 OK";
        connect(&httpsServer, &QSslServer::pendingConnectionAvailable, &httpsServer, [&]() {
            while (QTcpSocket* sock = httpsServer.nextPendingConnection()) {
                auto* buf = new QByteArray();
                connect(sock, &QTcpSocket::readyRead, sock, [sock, buf, &httpsRequests, &httpsReply, &httpsStatus]() {
                    buf->append(sock->readAll());
                    if (!buf->contains("\r\n\r\n")) {
                        return;
                    }
                    ++httpsRequests;
                    const QByteArray wire =
                        "HTTP/1.1 " + httpsStatus + "\r\nContent-Length: " +
                        QByteArray::number(httpsReply.size()) + "\r\nConnection: close\r\n\r\n" + httpsReply;
                    sock->write(wire);
                    sock->disconnectFromHost();
                    delete buf;
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });

        NvHTTP http(NvAddress("127.0.0.1", httpServer.serverPort()), httpsServer.serverPort(), QSslCertificate(), true);
        const QString info = http.getServerInfo(NvHTTP::NVLL_ERROR);
        QCOMPARE(httpsRequests, 1);
        QCOMPARE(httpRequests, 0);
        QVERIFY(http.serverCert().isNull());  // Unpinned /serverinfo must NOT auto-pin without /pair-v2!
        NvComputer parsed(http, info);
        QCOMPARE(parsed.sdsPairingVersion, 2);
        QVERIFY(parsed.sdsCnsa2Required);
        QVERIFY(parsed.sdsChannelKdf);

        // HTTPS 403 refusal must NOT silently fall back to plain HTTP
        httpsReply = "<root status_code=\"403\" status_message=\"Client not compliant\"/>";
        httpsStatus = "403 Forbidden";
        int errCode = 0;
        try {
            http.getServerInfo(NvHTTP::NVLL_ERROR);
        } catch (const GfeHttpResponseException& e) {
            errCode = e.getStatusCode();
        }
        QCOMPARE(errCode, 403);
        QCOMPARE(httpRequests, 0);

        // Non-CNSA-2.0 RSA-2048 HTTPS server (fails TLS policy with 495) must NOT fall back to plain HTTP
        const TestCert rsa2048 = TestCerts::makeSelfSigned("WeakRsaDiscoveryHost");
        QSslServer rsaServer;
        QSslConfiguration rsaCfg = QSslConfiguration::defaultConfiguration();
        rsaCfg.setLocalCertificate(rsa2048.cert());
        rsaCfg.setPrivateKey(rsa2048.key());
        rsaCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
        rsaCfg.setProtocol(QSsl::TlsV1_3OrLater);
        rsaServer.setSslConfiguration(rsaCfg);
        QVERIFY(rsaServer.listen(QHostAddress::LocalHost, 0));
        connect(&rsaServer, &QSslServer::pendingConnectionAvailable, &rsaServer, [&]() {
            while (QTcpSocket* sock = rsaServer.nextPendingConnection()) {
                sock->disconnectFromHost();
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("Rejecting unpinned pairing TLS error:")));
        NvHTTP rsaHttp(NvAddress("127.0.0.1", httpServer.serverPort()), rsaServer.serverPort(), QSslCertificate(), true);
        int rsaErr = 0;
        try {
            rsaHttp.getServerInfo(NvHTTP::NVLL_ERROR);
        } catch (const GfeHttpResponseException& e) {
            rsaErr = e.getStatusCode();
        }
        QCOMPARE(rsaErr, 495);
        QCOMPARE(httpRequests, 0);
    }

    void rotatedLegacyPairedHostCountTracksClearedPairings()
    {
        auto clearHostSettings = []() {
            QSettings settings;
            settings.remove(QStringLiteral("hosts"));
            settings.remove(QStringLiteral("hostsbackup"));
            settings.sync();
        };
        auto guard = qScopeGuard(clearHostSettings);

        // 1. 0 hosts with rotated=true -> 0
        clearHostSettings();
        {
            ComputerManager cm(nullptr, true);
            QCOMPARE(cm.rotatedLegacyPairedHostCount(), 0);
            QVERIFY(cm.getComputers().isEmpty());
        }

        // 2. Unpaired host (empty srvcert) and corrupt-PEM srvcert with rotated=true -> 0
        clearHostSettings();
        {
            QSettings settings;
            settings.beginWriteArray(QStringLiteral("hosts"));
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("unpaired-only"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("44444444-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.100"));
            settings.setValue(QStringLiteral("localport"), 47989);

            settings.setArrayIndex(1);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("corrupt-pem"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("44444444-2222-3333-4444-666666666666"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.105"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("srvcert"),
                              QByteArrayLiteral("-----BEGIN CERTIFICATE-----\nnot-valid-pem\n-----END CERTIFICATE-----\n"));
            settings.endArray();
            settings.sync();
        }
        {
            ComputerManager cm(nullptr, true);
            QCOMPARE(cm.rotatedLegacyPairedHostCount(), 0);
            const QVector<NvComputer*> computers = cm.getComputers();
            QCOMPARE(computers.size(), 2);
            for (NvComputer* pc : computers) {
                QVERIFY(pc->serverCert.isNull());
            }
        }

        // 3. 2 paired hosts + 1 unpaired host with rotated=true -> 2, both srvcert cleared & PS_NOT_PAIRED
        const TestCert certA = TestCerts::makeSelfSigned("LegacyHostA");
        const TestCert certB = TestCerts::makeSelfSigned("LegacyHostB");
        clearHostSettings();
        {
            QSettings settings;
            settings.beginWriteArray(QStringLiteral("hosts"));
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("paired-a"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("55555555-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.101"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("srvcert"), certA.cert().toPem());

            settings.setArrayIndex(1);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("paired-b"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("66666666-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.102"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("srvcert"), certB.cert().toPem());

            settings.setArrayIndex(2);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("unpaired-c"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("77777777-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.103"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.endArray();
            settings.sync();
        }
        {
            ComputerManager cm(nullptr, true);
            QCOMPARE(cm.rotatedLegacyPairedHostCount(), 2);
            const QVector<NvComputer*> computers = cm.getComputers();
            QCOMPARE(computers.size(), 3);
            for (NvComputer* pc : computers) {
                QVERIFY(pc->serverCert.isNull());
                if (pc->uuid == QStringLiteral("55555555-2222-3333-4444-555555555555") ||
                    pc->uuid == QStringLiteral("66666666-2222-3333-4444-555555555555")) {
                    QCOMPARE(pc->pairState, NvComputer::PS_NOT_PAIRED);
                }
            }
        }
        {
            ComputerManager cmAfter(nullptr, true);
            QCOMPARE(cmAfter.rotatedLegacyPairedHostCount(), 0);
            const QVector<NvComputer*> computersAfter = cmAfter.getComputers();
            QCOMPARE(computersAfter.size(), 3);
            for (NvComputer* pc : computersAfter) {
                QVERIFY(pc->serverCert.isNull());
            }
        }

        // 4. Paired host with rotated=false -> 0 and srvcert preserved
        clearHostSettings();
        {
            QSettings settings;
            settings.beginWriteArray(QStringLiteral("hosts"));
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("hostname"), QStringLiteral("paired-keep"));
            settings.setValue(QStringLiteral("uuid"), QStringLiteral("88888888-2222-3333-4444-555555555555"));
            settings.setValue(QStringLiteral("localaddress"), QStringLiteral("192.168.10.104"));
            settings.setValue(QStringLiteral("localport"), 47989);
            settings.setValue(QStringLiteral("srvcert"), certA.cert().toPem());
            settings.endArray();
            settings.sync();
        }
        {
            ComputerManager cm(nullptr, false);
            QCOMPARE(cm.rotatedLegacyPairedHostCount(), 0);
            const QVector<NvComputer*> computers = cm.getComputers();
            QCOMPARE(computers.size(), 1);
            QCOMPARE(computers.at(0)->serverCert, certA.cert());
        }
    }

private:
    void respond(QTcpServer& server, int& count, const QByteArray& response)
    {
        connect(&server, &QTcpServer::newConnection, &server, [&server, &count, response]() {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket, &count, response]() {
                if (socket->property("responded").toBool()) return;
                const auto request = socket->property("request").toByteArray() + socket->readAll();
                if (!request.contains("\r\n\r\n")) {
                    socket->setProperty("request", request);
                    return;
                }
                socket->setProperty("responded", true);
                ++count;
                socket->write(response);
                socket->disconnectFromHost();
            });
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        });
    }
    QTemporaryDir m_Profile;
    QString m_Service;
};

int runNvHttpTests(int argc, char** argv)
{
    TestNvHttp tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_nvhttp.moc"
