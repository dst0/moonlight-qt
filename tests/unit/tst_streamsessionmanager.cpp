#include "backend/nvaddress.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"
#include "backend/processmetrics.h"
#include "backend/streamsessionmanager.h"
#include "backend/streamwindowlaunch.h"
#include "streaming/sessionquitfilter.h"
#include "startuphardening.h"
#include "testcerts.h"
#include "tests.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCloseEvent>
#include <QRegularExpression>
#include <QScreen>
#include <QSignalSpy>
#include <QSslEllipticCurve>
#include <QSslServer>
#include <QSslSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QWindow>

#include <memory>

namespace {

class MetricsTlsServer : public QObject
{
    Q_OBJECT

public:
    enum GroupMode {
        PqGroup,
        ClassicalOnlyGroup,
        DefaultGroup,
    };

    MetricsTlsServer(const TestCert& serverId,
                     const QSslCertificate& expectedClientCert,
                     int responseStatus,
                     QByteArray responseBody,
                     GroupMode groupMode = PqGroup,
                     QByteArray extraHeaders = QByteArray())
        : m_ResponseStatus(responseStatus),
          m_ResponseBody(std::move(responseBody)),
          m_ExtraHeaders(std::move(extraHeaders))
    {
        QSslConfiguration config = QSslConfiguration::defaultConfiguration();
        config.setLocalCertificate(serverId.cert());
        config.setPrivateKey(serverId.key());
        config.setProtocol(QSsl::TlsV1_3OrLater);
        if (!expectedClientCert.isNull()) {
            config.setCaCertificates({expectedClientCert});
            config.setPeerVerifyMode(QSslSocket::VerifyPeer);
        } else {
            config.setPeerVerifyMode(QSslSocket::VerifyNone);
        }
        if (groupMode == PqGroup) {
            config.setEllipticCurves(QVector<QSslEllipticCurve>());
            config.setBackendConfigurationOption("Groups", "MLKEM1024:X25519MLKEM768");
            config.setBackendConfigurationOption("Ciphersuites", "TLS_AES_256_GCM_SHA384");
        } else if (groupMode == ClassicalOnlyGroup) {
            config.setEllipticCurves(QVector<QSslEllipticCurve>());
            config.setBackendConfigurationOption("Groups", "X25519:P-256");
        }
        m_Server.setSslConfiguration(config);
        connect(&m_Server, &QSslServer::pendingConnectionAvailable, this, &MetricsTlsServer::acceptPending);
        listening = m_Server.listen(QHostAddress::LocalHost, 0);
    }

    void setResponse(int status, const QByteArray& body, const QByteArray& extraHeaders = QByteArray())
    {
        m_ResponseStatus = status;
        m_ResponseBody = body;
        m_ExtraHeaders = extraHeaders;
    }

    quint16 port() const { return m_Server.serverPort(); }

    bool listening = false;
    int acceptedConnections = 0;
    int requestCount = 0;
    int stallFirstRequests = 0;
    bool keepAlive = false;
    QString lastRequestLine;
    bool clientCertMatched = false;

private slots:
    void acceptPending()
    {
        while (QTcpSocket* socket = m_Server.nextPendingConnection()) {
            acceptedConnections++;
            auto* sslSock = qobject_cast<QSslSocket*>(socket);
            auto connBuf = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::readyRead, this, [this, socket, sslSock, connBuf]() {
                connBuf->append(socket->readAll());
                if (connBuf->contains("\r\n\r\n")) {
                    const int eol = connBuf->indexOf("\r\n");
                    if (eol > 0) {
                        lastRequestLine = QString::fromUtf8(connBuf->left(eol));
                    }
                    if (sslSock && !sslSock->peerCertificate().isNull()) {
                        clientCertMatched = true;
                    }
                    connBuf->clear();
                    requestCount++;
                    if (requestCount <= stallFirstRequests) {
                        return;
                    }
                    QByteArray statusText = QByteArrayLiteral("200 OK");
                    if (m_ResponseStatus == 404) {
                        statusText = QByteArrayLiteral("404 Not Found");
                    } else if (m_ResponseStatus == 409) {
                        statusText = QByteArrayLiteral("409 Conflict");
                    } else if (m_ResponseStatus == 302) {
                        statusText = QByteArrayLiteral("302 Found");
                    }
                    QByteArray resp = "HTTP/1.1 " + statusText +
                            "\r\nContent-Type: application/json"
                            "\r\nCache-Control: no-store" +
                            m_ExtraHeaders +
                            "\r\nContent-Length: " + QByteArray::number(m_ResponseBody.size()) +
                            (keepAlive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n") +
                            m_ResponseBody;
                    socket->write(resp);
                    if (!keepAlive) {
                        socket->disconnectFromHost();
                    }
                }
            });
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    }

private:
    QSslServer m_Server;
    int m_ResponseStatus = 200;
    QByteArray m_ResponseBody;
    QByteArray m_ExtraHeaders;
};

void configureTestLaunchCommand(StreamSessionManager& manager,
                                const QString& unixCmd,
                                const QString& winReadyDir = QString(),
                                const QString& winStdoutCmd = QString())
{
#ifdef Q_OS_WIN
    QString readyPart;
    if (!winReadyDir.isEmpty()) {
        readyPart = QStringLiteral("[System.IO.File]::WriteAllText((Join-Path '%1' ($args[2] + '.ready')), 'ok'); ").arg(winReadyDir);
    }
    const QString winScript = QStringLiteral(
        "Add-Type -AssemblyName System.Windows.Forms; "
        "$f = New-Object System.Windows.Forms.Form; "
        "$f.ShowInTaskbar = $false; "
        "$f.WindowState = 'Minimized'; "
        "$f.add_Shown({ %1%2}); "
        "[System.Windows.Forms.Application]::Run($f) #").arg(readyPart, winStdoutCmd);
    manager.setExecutableOverrideForTest(QStringLiteral("powershell.exe"),
                                         {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"), QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"),
                                          QStringLiteral("-Command"), winScript});
#else
    Q_UNUSED(winReadyDir);
    Q_UNUSED(winStdoutCmd);
    manager.setExecutableOverrideForTest(QStringLiteral("/bin/sh"),
                                         {QStringLiteral("-c"), unixCmd});
#endif
}

// Accepts TCP connections and never answers (no TLS handshake, no HTTP response)
class StalledServer : public QObject
{
    Q_OBJECT

public:
    StalledServer()
    {
        connect(&m_Server, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket* socket = m_Server.nextPendingConnection()) {
                ++accepted;
                m_Sockets.append(socket);
            }
        });
        listening = m_Server.listen(QHostAddress::LocalHost, 0);
    }

    quint16 port() const { return m_Server.serverPort(); }

    bool listening = false;
    int accepted = 0;

private:
    QTcpServer m_Server;
    QList<QTcpSocket*> m_Sockets;
};

class MockComputerManager : public QObject
{
    Q_OBJECT

public:
    QVariantMap nextTarget;

    Q_INVOKABLE QVariantMap sdsMetricsTarget(const QString&)
    {
        return nextTarget;
    }
};

// Lines "<key>=<value>" written by runStreamWindowProbe()
QStringList probeValues(const QString& path, const QString& key)
{
    QFile f(path);
    QStringList out;
    if (!f.open(QIODevice::ReadOnly)) {
        return out;
    }
    const QString prefix = key + QLatin1Char('=');
    const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        if (line.startsWith(prefix)) {
            out.append(line.mid(prefix.size()));
        }
    }
    return out;
}

QString serverInfoXml(const QString& hostName, const QString& uuid)
{
    return QStringLiteral("<root status_code=\"200\"><hostname>%1</hostname><uniqueid>%2</uniqueid>"
                          "<HttpsPort>47984</HttpsPort><PairStatus>1</PairStatus></root>")
        .arg(hostName, uuid);
}

} // namespace

class TestStreamSessionManager : public QObject
{
    Q_OBJECT

private slots:
    void launchesMultipleStreamsAndStopsIndependently()
    {
        StreamSessionManager manager;
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        configureTestLaunchCommand(manager,
                                   QStringLiteral("exec sleep 30"),
                                   readyDir.path());

        QSignalSpy activeSpy(&manager, &StreamSessionManager::activeStreamsChanged);
        QSignalSpy duplicateSpy(&manager, &StreamSessionManager::streamAlreadyRunning);
        QSignalSpy failedSpy(&manager, &StreamSessionManager::streamLaunchFailed);

        // Missing inputs fail cleanly
        QVERIFY(!manager.launchStream(QString(), QStringLiteral("PC-A"), QStringLiteral("Desktop")));
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(manager.activeStreamCount(), 0);

        // Launch two simultaneous streams for two different hosts
        QVERIFY(manager.launchStream(QStringLiteral("uuid-pc-1"), QStringLiteral("Workstation 1"), QStringLiteral("Desktop")));
        QVERIFY(manager.launchStream(QStringLiteral("uuid-host-b"), QStringLiteral("Workstation 2"), QStringLiteral("Desktop")));
        QCOMPARE(manager.activeStreamCount(), 2);
        QVERIFY(manager.isComputerStreaming(QStringLiteral("uuid-pc-1")));
        QVERIFY(manager.isComputerStreaming(QStringLiteral("uuid-host-b")));
        QCOMPARE(activeSpy.count(), 2);

        // Duplicate launch for an already-streaming host is rejected
        QVERIFY(!manager.launchStream(QStringLiteral("uuid-pc-1"), QStringLiteral("Workstation 1"), QStringLiteral("Desktop")));
        QCOMPARE(duplicateSpy.count(), 1);
        QCOMPARE(manager.activeStreamCount(), 2);

#ifdef Q_OS_WIN
        // Wait until both WinForms message loops have created an HWND that responds to WM_CLOSE.
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyDir.path() + QStringLiteral("/uuid-pc-1.ready")), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyDir.path() + QStringLiteral("/uuid-host-b.ready")), 10000);
#endif

        // Stop only the first stream; the second keeps running
        QVERIFY(manager.stopStream(QStringLiteral("uuid-pc-1")));
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 1, 5000);
        QVERIFY(!manager.isComputerStreaming(QStringLiteral("uuid-pc-1")));
        QVERIFY(manager.isComputerStreaming(QStringLiteral("uuid-host-b")));

        // User-initiated stop must not report a launch failure
        QCOMPARE(failedSpy.count(), 1);

        // Stop all remaining streams cleanly
        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
        QVERIFY(!manager.isComputerStreaming(QStringLiteral("uuid-host-b")));
        QCOMPARE(failedSpy.count(), 1);
    }

    void processMetricsSamplerAndParsersWorkCorrectly()
    {
        ProcessMetrics::SampleState state;
        const auto s1 = ProcessMetrics::sampleProcess(QCoreApplication::applicationPid(), state);
        QVERIFY(s1.valid);
        QVERIFY(s1.ramBytes > 0);
        QCOMPARE(s1.cpuPercent, -1.0); // First sample only seeds baseline

        QTest::qWait(80);
        volatile qint64 busy = 0;
        for (int i = 0; i < 200000; ++i) {
            busy += i;
        }
        Q_UNUSED(busy);
        const auto s2 = ProcessMetrics::sampleProcess(QCoreApplication::applicationPid(), state);
        QVERIFY(s2.valid);
        QVERIFY(s2.ramBytes > 0);
        QVERIFY(s2.cpuPercent >= 0.0 && s2.cpuPercent <= 100.0);

        // Invalid PID returns invalid snapshot cleanly
        ProcessMetrics::SampleState badState;
        const auto bad = ProcessMetrics::sampleProcess(-1, badState);
        QVERIFY(!bad.valid);

        // Linux procfs / DRM fdinfo pure parser checks
        QCOMPARE(ProcessMetrics::parseProcStatusRssBytes("VmRSS:\t  4096 kB\n"), std::optional<quint64>(4096ULL * 1024ULL));
        QCOMPARE(ProcessMetrics::parseProcStatTicks("100 (Moonlight) S 1 1 1 0 -1 0 0 0 0 0 15 5 0 0"), std::optional<quint64>(20ULL));
        const auto drm = ProcessMetrics::parseLinuxDrmFdinfoEntries({
            "drm-driver:\tamdgpu\ndrm-client-id:\t9\ndrm-resident-vram:\t32 MiB\ndrm-engine-gfx:\t100 ns\n",
            "drm-driver:\tamdgpu\ndrm-client-id:\t9\ndrm-resident-vram:\t32 MiB\ndrm-engine-gfx:\t100 ns\n",
            "drm-driver:\ti915\ndrm-client-id:\t2\ndrm-memory-vram:\t1024 KiB\ndrm-engine-render:\t50 ns\n"
        });
        QCOMPARE(drm.vramBytes, std::optional<quint64>(32ULL * 1024ULL * 1024ULL + 1024ULL * 1024ULL));
        QCOMPARE(drm.engineTimeNs, std::optional<quint64>(150ULL));
    }

    void parsesClientGpuAndHostMetricsJsonSafely()
    {
        double gpu = -1.0;
        qint64 vram = -1;
        QVERIFY(StreamSessionManager::parseClientGpuMetricsLine(
            "SDS_CLIENT_GPU {\"gpu_percent\":12.34,\"vram_bytes\":268435456}", gpu, vram));
        QCOMPARE(gpu, 12.3);
        QCOMPARE(vram, qint64(268435456));

        QVERIFY(StreamSessionManager::parseClientGpuMetricsLine(
            "SDS_CLIENT_GPU {\"gpu_percent\":0.0,\"vram_bytes\":-1}", gpu, vram));
        QCOMPARE(gpu, 0.0);
        QCOMPARE(vram, qint64(-1));

        QVERIFY(!StreamSessionManager::parseClientGpuMetricsLine("not a metric line", gpu, vram));
        QVERIFY(!StreamSessionManager::parseClientGpuMetricsLine(
            "SDS_CLIENT_GPU {\"gpu_percent\":105.0,\"vram_bytes\":10}", gpu, vram));

        double hCpu = -1.0;
        double hGpu = -1.0;
        qint64 hRam = -1;
        qint64 hVram = -1;
        QVERIFY(StreamSessionManager::parseHostMetricsJson(
            "{\"cpu_percent\":24.6,\"gpu_percent\":null,\"ram_bytes\":536870912,\"vram_bytes\":null}",
            hCpu, hGpu, hRam, hVram));
        QCOMPARE(hCpu, 24.6);
        QCOMPARE(hGpu, -1.0);
        QCOMPARE(hRam, qint64(536870912));
        QCOMPARE(hVram, qint64(-1));

        QVERIFY(!StreamSessionManager::parseHostMetricsJson("{bad json", hCpu, hGpu, hRam, hVram));
        QVERIFY(!StreamSessionManager::parseHostMetricsJson(
            "{\"cpu_percent\":150,\"ram_bytes\":100}", hCpu, hGpu, hRam, hVram));
        QVERIFY(!StreamSessionManager::parseHostMetricsJson(
            "{\"cpu_percent\":10,\"ram_bytes\":-1}", hCpu, hGpu, hRam, hVram));

        QString conflictId;
        QVERIFY(StreamSessionManager::parseShortcutConflictLine("SDS_SHORTCUT_CONFLICT macos.sym_79\n", conflictId));
        QCOMPARE(conflictId, QStringLiteral("macos.sym_79"));
        QVERIFY(!StreamSessionManager::parseShortcutConflictLine("SDS_SHORTCUT_CONFLICT bad id!\n", conflictId));
        QVERIFY(!StreamSessionManager::parseShortcutConflictLine("SDS_SHORTCUT_CONFLICT <script>\n", conflictId));
        QVERIFY(!StreamSessionManager::parseShortcutConflictLine("SDS_SHORTCUT_CONFLICT \n", conflictId));
    }

    void recoversFromOversizedStdoutLineBeforeValidClientMetric()
    {
        StreamSessionManager manager;
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        const QString metricLine = QStringLiteral("SDS_CLIENT_GPU {\"gpu_percent\":22.5,\"vram_bytes\":67108864}");
        const QString unixCmd = QStringLiteral(
            "python3 -c 'import sys; sys.stdout.write(\"X\" * 5000 + \"\\n%1\\n\"); sys.stdout.flush()' 2>/dev/null || "
            "{ printf '%5000s\\n' '' | tr ' ' 'X'; printf '%1\\n'; }; exec sleep 30")
            .arg(metricLine);
        const QString winStdout = QStringLiteral(
            "[Console]::Out.WriteLine(('X' * 5000)); [Console]::Out.WriteLine('%1'); [Console]::Out.Flush(); ").arg(metricLine);
        configureTestLaunchCommand(manager, unixCmd, readyDir.path(), winStdout);

        QVERIFY(manager.launchStream(QStringLiteral("uuid-oversize-out"), QStringLiteral("Host"), QStringLiteral("Desktop")));
#ifdef Q_OS_WIN
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyDir.path() + QStringLiteral("/uuid-oversize-out.ready")), 10000);
#endif
        QTRY_COMPARE_WITH_TIMEOUT(manager.streamMetrics(QStringLiteral("uuid-oversize-out")).value(QStringLiteral("clientGpu")).toDouble(), 22.5, 5000);
        QCOMPARE(manager.streamMetrics(QStringLiteral("uuid-oversize-out")).value(QStringLiteral("clientVramBytes")).toLongLong(), qint64(67108864));

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void pollsHostMetricsOverPqPinnedMtlsAndEnforcesSecurityGuards()
    {
        const TestCert hostA = TestCerts::makeSelfSigned("sds-host-a");
        const TestCert hostB = TestCerts::makeSelfSigned("sds-host-b");
        const TestCert clientId = TestCerts::makeSelfSigned("sds-client");
        QVERIFY(!hostA.cert().isNull() && !hostB.cert().isNull() && !clientId.cert().isNull());

        // Expected TLS pinning / group rejection warnings in negative subtests
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("Rejecting TLS connection:|does not match the pinned certificate")));

        MetricsTlsServer pinnedServer(
            hostA,
            clientId.cert(),
            200,
            R"({"cpu_percent":33.4,"gpu_percent":18.2,"ram_bytes":419430400,"vram_bytes":1073741824})",
            MetricsTlsServer::PqGroup);
        QVERIFY(pinnedServer.listening);

        // Wrong server cert presented when pin expects hostA.cert() -> must be rejected
        MetricsTlsServer impostorServer(
            hostB,
            clientId.cert(),
            200,
            R"({"cpu_percent":99.0,"gpu_percent":99.0,"ram_bytes":999999999,"vram_bytes":999999999})",
            MetricsTlsServer::DefaultGroup);
        QVERIFY(impostorServer.listening);

        // Correctly pinned cert, but server offers ONLY classical TLS groups (no X25519MLKEM768) -> must fail PQ handshake
        MetricsTlsServer classicalOnlyServer(
            hostA,
            clientId.cert(),
            200,
            R"({"cpu_percent":77.0,"gpu_percent":77.0,"ram_bytes":77777777,"vram_bytes":77777777})",
            MetricsTlsServer::ClassicalOnlyGroup);
        QVERIFY(classicalOnlyServer.listening);

        // Legacy host returning 404
        MetricsTlsServer legacyServer(
            hostB,
            clientId.cert(),
            404,
            R"({"error":"not_found"})",
            MetricsTlsServer::PqGroup);
        QVERIFY(legacyServer.listening);

        // Host returning 302 redirect -> must not follow & must reject
        MetricsTlsServer redirectServer(
            hostA,
            clientId.cert(),
            302,
            R"({})",
            MetricsTlsServer::PqGroup,
            "\r\nLocation: https://127.0.0.1:1/steal");
        QVERIFY(redirectServer.listening);

        // Host returning >16 KiB body -> must abort cleanly before reading arbitrary payload
        const QByteArray hugeBody(32768, 'A');
        MetricsTlsServer hugeBodyServer(
            hostA,
            clientId.cert(),
            200,
            hugeBody,
            MetricsTlsServer::PqGroup);
        QVERIFY(hugeBodyServer.listening);

        StreamSessionManager manager;
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        const QString stdoutMetric = QStringLiteral("SDS_CLIENT_GPU {\"gpu_percent\":9.5,\"vram_bytes\":134217728}");
        const QString winStdout = QStringLiteral("[Console]::Out.WriteLine('%1'); [Console]::Out.Flush(); ").arg(stdoutMetric);
        configureTestLaunchCommand(
            manager,
            QStringLiteral("printf '%1\\n'; exec sleep 30").arg(stdoutMetric),
            readyDir.path(),
            winStdout);

        StreamSessionManager::HostMetricsTarget validTarget;
        validTarget.host = QStringLiteral("127.0.0.1");
        validTarget.httpsPort = pinnedServer.port();
        validTarget.serverCert = hostA.cert();
        validTarget.clientCert = clientId.cert();
        validTarget.clientKey = clientId.key();
        manager.setHostMetricsTargetForTest(QStringLiteral("uuid-pinned"), validTarget);

        auto addTarget = [&](const QString& uuid, quint16 port, const QSslCertificate& cert) {
            StreamSessionManager::HostMetricsTarget t = validTarget;
            t.httpsPort = port;
            t.serverCert = cert;
            manager.setHostMetricsTargetForTest(uuid, t);
        };
        addTarget(QStringLiteral("uuid-impostor"), impostorServer.port(), hostA.cert());
        addTarget(QStringLiteral("uuid-classical"), classicalOnlyServer.port(), hostA.cert());
        addTarget(QStringLiteral("uuid-legacy"), legacyServer.port(), hostB.cert());
        addTarget(QStringLiteral("uuid-redirect"), redirectServer.port(), hostA.cert());
        addTarget(QStringLiteral("uuid-huge"), hugeBodyServer.port(), hostA.cert());

        for (const char* u : {"uuid-pinned", "uuid-impostor", "uuid-classical", "uuid-legacy", "uuid-redirect", "uuid-huge"}) {
            QVERIFY(manager.launchStream(QString::fromLatin1(u), QString::fromLatin1(u), QStringLiteral("Desktop")));
        }

#ifdef Q_OS_WIN
        for (const char* u : {"uuid-pinned", "uuid-impostor", "uuid-classical", "uuid-legacy", "uuid-redirect", "uuid-huge"}) {
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyDir.path() + QStringLiteral("/%1.ready").arg(QString::fromLatin1(u))), 10000);
        }
#endif

        QTRY_COMPARE_WITH_TIMEOUT(manager.streamMetrics(QStringLiteral("uuid-pinned")).value(QStringLiteral("clientGpu")).toDouble(), 9.5, 5000);
        QCOMPARE(manager.streamMetrics(QStringLiteral("uuid-pinned")).value(QStringLiteral("clientVramBytes")).toLongLong(), qint64(134217728));

        manager.pollMetricsNowForTest();
        for (const char* u : {"uuid-pinned", "uuid-impostor", "uuid-classical", "uuid-legacy", "uuid-redirect", "uuid-huge"}) {
            QTRY_VERIFY_WITH_TIMEOUT(!manager.isHostMetricsRequestInFlightForTest(QString::fromLatin1(u)), 5000);
        }

        // Valid PQ pinned mTLS host delivers metrics
        const QVariantMap mPinned = manager.streamMetrics(QStringLiteral("uuid-pinned"));
        QVERIFY(mPinned.value(QStringLiteral("hasHostMetrics")).toBool());
        QCOMPARE(mPinned.value(QStringLiteral("hostCpu")).toDouble(), 33.4);
        QCOMPARE(mPinned.value(QStringLiteral("hostGpu")).toDouble(), 18.2);
        QCOMPARE(mPinned.value(QStringLiteral("hostRamBytes")).toLongLong(), qint64(419430400));
        QCOMPARE(mPinned.value(QStringLiteral("hostVramBytes")).toLongLong(), qint64(1073741824));
        QVERIFY(pinnedServer.clientCertMatched);
        QCOMPARE(pinnedServer.lastRequestLine, QStringLiteral("GET /sds/v1/metrics HTTP/1.1"));

        // Impostor, classical-only TLS (no X25519MLKEM768), redirect, and >16KB responses are all rejected
        QCOMPARE(impostorServer.requestCount, 0);
        QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-impostor")).value(QStringLiteral("hasHostMetrics")).toBool());
        QCOMPARE(classicalOnlyServer.requestCount, 0);
        QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-classical")).value(QStringLiteral("hasHostMetrics")).toBool());
        QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-redirect")).value(QStringLiteral("hasHostMetrics")).toBool());
        QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-huge")).value(QStringLiteral("hasHostMetrics")).toBool());

        // Legacy 404 host sets unsupported flag so second poll does not hit server again
        const int legacyCountAfterFirst = legacyServer.requestCount;
        QCOMPARE(legacyCountAfterFirst, 1);
        manager.pollMetricsNowForTest();
        QVERIFY(!manager.isHostMetricsRequestInFlightForTest(QStringLiteral("uuid-legacy")));
        QCOMPARE(legacyServer.requestCount, 1);

        // Returning 409 on a previously succeeding host clears stale host metrics immediately
        pinnedServer.setResponse(409, R"({"error":"no_active_stream"})");
        manager.pollMetricsNowForTest();
        QTRY_VERIFY_WITH_TIMEOUT(!manager.isHostMetricsRequestInFlightForTest(QStringLiteral("uuid-pinned")), 5000);
        QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-pinned")).value(QStringLiteral("hasHostMetrics")).toBool());
        QCOMPARE(manager.streamMetrics(QStringLiteral("uuid-pinned")).value(QStringLiteral("hostCpu")).toDouble(), -1.0);

        // Total client metrics aggregates across the 6 active streams
        const QVariantMap totals = manager.totalClientMetrics();
        QCOMPARE(totals.value(QStringLiteral("activeCount")).toInt(), 6);
        QVERIFY(totals.value(QStringLiteral("clientRamBytes")).toLongLong() > 0);
        QVERIFY(totals.value(QStringLiteral("clientVramBytes")).toLongLong() >= 134217728LL);

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void childErrorTextIsPlainAndCapped()
    {
        // The stderr tail of a failed stream window process reaches a dialog. It can contain
        // host-provided text (log lines): markup, controls and bidi/format characters are
        // removed, whitespace is collapsed and only the last 300 characters are kept.
        auto clean = [](const QByteArray& raw) { return StreamSessionManager::sanitizeChildErrorText(raw); };
        QCOMPARE(clean("<img src=\"http://203.0.113.9/x\">Evil &amp; Co"),
                 QStringLiteral("img src=\"http://203.0.113.9/x\"Evil amp; Co"));
        QCOMPARE(clean("line1\nline2\r\n\tline3  "), QStringLiteral("line1 line2 line3"));
        QCOMPARE(clean("abc\xE2\x80\xAE" "def\xE2\x80\x8B" "g"), QStringLiteral("abcdefg"));
        QCOMPARE(clean("\x1B[31mred\x1B[0m\x01\x7F"), QStringLiteral("[31mred[0m"));
        QCOMPARE(clean(QByteArray()), QString());
        QCOMPARE(clean("<>&"), QString());

        const QString longText = clean(QByteArray(1000, 'a') + "END");
        QCOMPARE(longText.size(), StreamSessionManager::kMaxShownErrorChars);
        QVERIFY(longText.endsWith(QStringLiteral("END")));

        // Only the last 2 KiB of stderr are considered
        const QString head = clean("HEAD " + QByteArray(4096, 'b'));
        QVERIFY(!head.contains(QStringLiteral("HEAD")));

        // The cut never leaves half of a surrogate pair at the start
        QByteArray emojis = "x";
        for (int i = 0; i < 200; ++i) {
            emojis += "\xF0\x9F\x96\xA5"; // U+1F5A5, two UTF-16 units
        }
        emojis += "z";
        const QString cut = clean(emojis);
        QVERIFY(cut.size() <= StreamSessionManager::kMaxShownErrorChars);
        QVERIFY(!cut.isEmpty() && cut.front().isHighSurrogate());
        QVERIFY(cut.endsWith(QStringLiteral("z")));
    }

    void failedStreamWindowShowsSanitizedError()
    {
        StreamSessionManager manager;
        QSignalSpy failedSpy(&manager, &StreamSessionManager::streamLaunchFailed);
        // A child that prints hostile text (markup, bidi override, terminal escapes, controls)
        // and a long tail to stderr, then fails
        configureTestLaunchCommand(
            manager,
            QStringLiteral("printf '<img src=x>\\342\\200\\256Evil\\033[31mHost\\001 ' >&2; i=0; "
                           "while [ $i -lt 100 ]; do printf 'tail-%03d ' $i >&2; i=$((i+1)); done; exit 3"));
        QVERIFY(manager.launchStream(QStringLiteral("uuid-hostile-stderr"), QStringLiteral("Host"), QStringLiteral("Desktop")));
#ifndef Q_OS_WIN
        QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 15000);
        const QString msg = failedSpy.at(0).at(1).toString();
        QVERIFY2(msg.size() <= StreamSessionManager::kMaxShownErrorChars, qPrintable(QString::number(msg.size())));
        QVERIFY(msg.endsWith(QStringLiteral("tail-099")));
        for (const QChar c : msg) {
            QVERIFY(c != QLatin1Char('<') && c != QLatin1Char('>') && c != QLatin1Char('&'));
            QVERIFY(c.category() != QChar::Other_Control && c.category() != QChar::Other_Format);
        }
        QCOMPARE(manager.activeStreamCount(), 0);
#endif
        manager.stopAllStreams();
    }

    void concurrentStreamWindowsAreCapped()
    {
        // Each stream window is a process with its own bounded client memory; the number of
        // windows is capped so the total stays bounded too.
        StreamSessionManager manager;
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        configureTestLaunchCommand(manager, QStringLiteral("exec sleep 30"), readyDir.path());
        QSignalSpy failedSpy(&manager, &StreamSessionManager::streamLaunchFailed);

        const int cap = StreamSessionManager::kMaxConcurrentStreams;
        QVERIFY(cap >= 2 && cap <= 16);
        for (int i = 0; i < cap; ++i) {
            QVERIFY(manager.launchStream(QStringLiteral("uuid-cap-%1").arg(i), QStringLiteral("PC %1").arg(i), QStringLiteral("Desktop")));
        }
        QCOMPARE(manager.activeStreamCount(), cap);
        QCOMPARE(failedSpy.count(), 0);

        QVERIFY(!manager.launchStream(QStringLiteral("uuid-cap-extra"), QStringLiteral("One too many"), QStringLiteral("Desktop")));
        QCOMPARE(manager.activeStreamCount(), cap);
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(failedSpy.at(0).at(0).toString(), QStringLiteral("One too many"));
        QVERIFY(!manager.isComputerStreaming(QStringLiteral("uuid-cap-extra")));

        // A freed slot can be used again
        QVERIFY(manager.stopStream(QStringLiteral("uuid-cap-0")));
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), cap - 1, 10000);
        QVERIFY(manager.launchStream(QStringLiteral("uuid-cap-extra"), QStringLiteral("One too many"), QStringLiteral("Desktop")));
        QCOMPARE(manager.activeStreamCount(), cap);

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 10000);
    }

    void hostMetricsStayOnTheLanAndTimeOut()
    {
        const TestCert host = TestCerts::makeSelfSigned("sds-host-lan");
        const TestCert clientId = TestCerts::makeSelfSigned("sds-client-lan");
        QVERIFY(!host.cert().isNull() && !clientId.cert().isNull());
        StalledServer stalled;
        QVERIFY(stalled.listening);

        StreamSessionManager manager;
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        configureTestLaunchCommand(manager, QStringLiteral("exec sleep 30"), readyDir.path());

        StreamSessionManager::HostMetricsTarget target;
        target.httpsPort = stalled.port();
        target.serverCert = host.cert();
        target.clientCert = clientId.cert();
        target.clientKey = clientId.key();

        // Targets off the LAN policy: a public IPv4 address, a public IPv6 address and a name
        // (only address literals are used, so no DNS lookup either)
        const QStringList offLan {
            QStringLiteral("203.0.113.9"),
            QStringLiteral("2001:db8::9"),
            QStringLiteral("metrics.example.invalid"),
        };
        for (int i = 0; i < offLan.size(); ++i) {
            StreamSessionManager::HostMetricsTarget t = target;
            t.host = offLan[i];
            manager.setHostMetricsTargetForTest(QStringLiteral("uuid-offlan-%1").arg(i), t);
            QVERIFY(manager.launchStream(QStringLiteral("uuid-offlan-%1").arg(i), offLan[i], QStringLiteral("Desktop")));
        }
        // Control: a permitted (loopback) target that never answers
        StreamSessionManager::HostMetricsTarget local = target;
        local.host = QStringLiteral("127.0.0.1");
        manager.setHostMetricsTargetForTest(QStringLiteral("uuid-stalled"), local);
        QVERIFY(manager.launchStream(QStringLiteral("uuid-stalled"), QStringLiteral("Stalled"), QStringLiteral("Desktop")));

        manager.pollMetricsNowForTest();
        // The request is created synchronously when the target is allowed
        QVERIFY(manager.isHostMetricsRequestInFlightForTest(QStringLiteral("uuid-stalled")));
        for (int i = 0; i < offLan.size(); ++i) {
            QVERIFY2(!manager.isHostMetricsRequestInFlightForTest(QStringLiteral("uuid-offlan-%1").arg(i)),
                     qPrintable(offLan[i]));
        }

        // The stalled request ends after its transfer timeout (3 s) instead of waiting for the
        // host. (Qt keeps the half-open connection pooled and reuses it for the next poll, so
        // the server sees one connection, not one per poll.)
        QElapsedTimer waited;
        waited.start();
        qint64 endedAfterMs = -1;
        while (waited.elapsed() < 30000) {
            if (!manager.isHostMetricsRequestInFlightForTest(QStringLiteral("uuid-stalled"))) {
                endedAfterMs = waited.elapsed();
                break;
            }
            QTest::qWait(20);
        }
        QVERIFY2(endedAfterMs >= 1000 && endedAfterMs < 20000, qPrintable(QString::number(endedAfterMs)));
        QVERIFY(stalled.accepted >= 1);
        QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-stalled")).value(QStringLiteral("hasHostMetrics")).toBool());
        for (int i = 0; i < offLan.size(); ++i) {
            QVERIFY(!manager.streamMetrics(QStringLiteral("uuid-offlan-%1").arg(i)).value(QStringLiteral("hasHostMetrics")).toBool());
        }

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 10000);
    }

    void streamWindowResolvesItsHostByUuidFirst()
    {
        // Stream window processes are started with the host's UUID (StreamWindowLaunch).
        // A host that names itself after another host's UUID must not capture that window.
        NvHTTP httpA(NvAddress(QStringLiteral("192.168.20.10"), 47989), 0, QSslCertificate(), false);
        NvHTTP httpB(NvAddress(QStringLiteral("192.168.20.11"), 47989), 0, QSslCertificate(), false);
        NvComputer impostor(httpA, serverInfoXml(QStringLiteral("0123456789ABCDEF"), QStringLiteral("AAAABBBBCCCCDDDD")));
        NvComputer office(httpB, serverInfoXml(QStringLiteral("Office"), QStringLiteral("0123456789ABCDEF")));
        QCOMPARE(impostor.name, QStringLiteral("0123456789ABCDEF"));
        QCOMPARE(office.uuid, QStringLiteral("0123456789ABCDEF"));

        QCOMPARE(int(impostor.seekMatch(QStringLiteral("0123456789abcdef"))), int(NvComputer::SM_NAME_OR_ADDRESS));
        // UUIDs match exactly (review F2): another case is not this host's UUID
        QCOMPARE(int(office.seekMatch(QStringLiteral("0123456789ABCDEF"))), int(NvComputer::SM_UUID));
        QCOMPARE(int(office.seekMatch(QStringLiteral("0123456789abcdef"))), int(NvComputer::SM_NONE));
        QCOMPARE(int(office.seekMatch(QStringLiteral("192.168.20.11"))), int(NvComputer::SM_NAME_OR_ADDRESS));
        QCOMPARE(int(office.seekMatch(QStringLiteral("nothing"))), int(NvComputer::SM_NONE));
        QCOMPARE(int(office.seekMatch(QString())), int(NvComputer::SM_NONE));

        for (const QVector<NvComputer*>& order : { QVector<NvComputer*>{&impostor, &office},
                                                   QVector<NvComputer*>{&office, &impostor} }) {
            QCOMPARE(NvComputer::bestSeekMatch(order, QStringLiteral("0123456789ABCDEF")), &office);
            QCOMPARE(NvComputer::bestSeekMatch(order, QStringLiteral("office")), &office);
            QCOMPARE(NvComputer::bestSeekMatch(order, QStringLiteral("AAAABBBBCCCCDDDD")), &impostor);
            QCOMPARE(NvComputer::bestSeekMatch(order, QStringLiteral("192.168.20.10")), &impostor);
            QCOMPARE(NvComputer::bestSeekMatch(order, QStringLiteral("unknown-host")), static_cast<NvComputer*>(nullptr));
        }
        // Without a UUID match, a name match still works (command-line use by name)...
        QCOMPARE(NvComputer::bestSeekMatch({&impostor}, QStringLiteral("0123456789ABCDEF")), &impostor);
        QCOMPARE(NvComputer::bestSeekMatch({nullptr, &office}, QStringLiteral("Office")), &office);
        // ...but never for a stream window, which resolves by exact UUID only
        QCOMPARE(NvComputer::bestSeekMatch({&impostor}, QStringLiteral("0123456789ABCDEF"), true), static_cast<NvComputer*>(nullptr));
        QCOMPARE(NvComputer::bestSeekMatch({&office}, QStringLiteral("Office"), true), static_cast<NvComputer*>(nullptr));
        QCOMPARE(NvComputer::bestSeekMatch({&office}, QStringLiteral("192.168.20.11"), true), static_cast<NvComputer*>(nullptr));
        QCOMPARE(NvComputer::bestSeekMatch({&impostor, &office}, QStringLiteral("0123456789ABCDEF"), true), &office);
    }

    void caseVariantUuidCannotTakeOverAStreamWindow()
    {
        // Review F2: a paired host reports the victim's UUID in another case and a name that
        // sorts first (getComputers() is sorted by name). The registry keeps both, because
        // its keys are case-sensitive; the stream window must still find the victim.
        NvHTTP httpV(NvAddress(QStringLiteral("192.168.20.11"), 47989), 0, QSslCertificate(), false);
        NvHTTP httpM(NvAddress(QStringLiteral("192.168.20.12"), 47989), 0, QSslCertificate(), false);
        NvComputer victim(httpV, serverInfoXml(QStringLiteral("Workstation"), QStringLiteral("ABCDEF01-2345-6789-ABCD-EF0123456789")));
        NvComputer impostor(httpM, serverInfoXml(QStringLiteral("AAA First"), QStringLiteral("abcdef01-2345-6789-abcd-ef0123456789")));
        QVERIFY(impostor.name < victim.name);
        QCOMPARE(int(impostor.seekMatch(victim.uuid)), int(NvComputer::SM_NONE));

        const QVector<NvComputer*> byName { &impostor, &victim };
        QCOMPARE(NvComputer::bestSeekMatch(byName, victim.uuid, true), &victim);
        QCOMPARE(NvComputer::bestSeekMatch(byName, victim.uuid), &victim);
        QCOMPARE(NvComputer::bestSeekMatch(byName, impostor.uuid, true), &impostor);
        // Through the stream-window command line as the child decodes it
        QString uuid, app;
        QVERIFY(StreamWindowLaunch::decode(StreamWindowLaunch::childArguments(victim.uuid, QStringLiteral("Desktop")).at(1), uuid, app));
        QCOMPARE(NvComputer::bestSeekMatch(byName, uuid, true), &victim);
    }

    void streamWindowArgvCarriesNoHostText()
    {
        // Review F1: a paired host reports the UUID "-platformpluginpath" and names an app
        // after a folder. Qt's QGuiApplication reads its own options anywhere in argv (also
        // after "--"), so neither value may reach the stream window's command line as it is.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString planted = dir.filePath(QStringLiteral("planted-plugins"));
        QVERIFY(QDir().mkpath(planted + QStringLiteral("/platforms")));
        const QString plantedCanonical = QFileInfo(planted).canonicalFilePath();
        QVERIFY(!plantedCanonical.isEmpty());
        const QString hostileUuid = QStringLiteral("-platformpluginpath");
        const QString probe = QCoreApplication::applicationFilePath();

        auto runControl = [&](const QString& mode) {
            const QString out = dir.filePath(QStringLiteral("control-%1.txt").arg(mode));
            QProcess control;
            control.start(probe, { QStringLiteral("--sds-stream-window-probe"), out, mode,
                                   QStringLiteral("stream"), QStringLiteral("--"), hostileUuid, planted });
            const bool ok = control.waitForFinished(120000) && control.exitCode() == 0;
            return ok ? out : QString();
        };
        // Control: Qt takes a plugin folder from argv when the host's values are on it as they
        // are (the command line main built before this fix) and Qt parses argv
        const QString controlOut = runControl(QStringLiteral("raw"));
        QVERIFY(!controlOut.isEmpty());
        auto mentionsPlanted = [&](const QStringList& lines) {
            for (const QString& line : lines) {
                if (line.contains(planted) || line.contains(plantedCanonical) ||
                        line.contains(QStringLiteral("planted-plugins"))) {
                    return true;
                }
            }
            return false;
        };
        const QStringList controlScanned = probeValues(controlOut, QStringLiteral("SCANNED"));
        QVERIFY2(!controlScanned.isEmpty(), "the probe records no plugin folder scans");
        QVERIFY2(mentionsPlanted(controlScanned), qPrintable(controlScanned.join(QLatin1Char('|'))));
        // Review F3 on its own: when Qt gets argv[0] only, even that old command line scans nothing
        const QString hardenedControl = runControl(QStringLiteral("hardened"));
        QVERIFY(!hardenedControl.isEmpty());
        QVERIFY(!probeValues(hardenedControl, QStringLiteral("SCANNED")).isEmpty());
        QVERIFY2(!mentionsPlanted(probeValues(hardenedControl, QStringLiteral("SCANNED"))),
                 qPrintable(probeValues(hardenedControl, QStringLiteral("SCANNED")).join(QLatin1Char('|'))));

        // Through StreamSessionManager: once with the hostile UUID, once with a valid UUID; the
        // app is named after the planted folder both times. "raw" lets Qt parse the whole
        // command line (as the app did before review F3), "hardened" is what main() does now.
        struct Case { QString uuid; bool decodes; QString mode; };
        const QString valid = QStringLiteral("12345678-9ABC-DEF0-1234-56789ABCDEF0");
        const QList<Case> cases { { hostileUuid, false, QStringLiteral("raw") },
                                  { valid, true, QStringLiteral("raw") },
                                  { hostileUuid, false, QStringLiteral("hardened") },
                                  { valid, true, QStringLiteral("hardened") } };
        for (const Case& c : cases) {
            StreamSessionManager manager;
            QSignalSpy failedSpy(&manager, &StreamSessionManager::streamLaunchFailed);
            const QString out = dir.filePath(QStringLiteral("child-%1-%2.txt").arg(c.decodes).arg(c.mode));
            manager.setExecutableOverrideForTest(probe, { QStringLiteral("--sds-stream-window-probe"), out, c.mode });
            QVERIFY(manager.launchStream(c.uuid, QStringLiteral("Host"), planted));
            QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 120000);
            QCOMPARE(failedSpy.count(), 0);

            const QStringList args = probeValues(out, QStringLiteral("ARG"));
            QCOMPARE(args.size(), 6); // executable, the probe's three, "stream", one encoded argument
            QCOMPARE(args.at(4), QStringLiteral("stream"));
            QVERIFY(StreamWindowLaunch::isEncoded(args.at(5)));
            for (int i = 4; i < args.size(); ++i) {
                QVERIFY2(!args.at(i).startsWith(QLatin1Char('-')), qPrintable(args.at(i)));
                QVERIFY(!args.at(i).contains(QStringLiteral("platformpluginpath")));
                QVERIFY(!args.at(i).contains(QLatin1Char('/')) && !args.at(i).contains(QLatin1Char('\\')));
            }
            // Qt neither scans nor adds the planted folder
            const QStringList scanned = probeValues(out, QStringLiteral("SCANNED"));
            QVERIFY(!scanned.isEmpty());
            QVERIFY2(!mentionsPlanted(scanned), qPrintable(scanned.join(QLatin1Char('|'))));
            const QStringList libraryPaths = probeValues(out, QStringLiteral("LIBPATH"));
            QVERIFY(!libraryPaths.isEmpty());
            QVERIFY2(!mentionsPlanted(libraryPaths), qPrintable(libraryPaths.join(QLatin1Char('|'))));

            // The child decodes the values exactly, and refuses a UUID that could be an option
            QCOMPARE(probeValues(out, QStringLiteral("DECODED")), QStringList { c.decodes ? QStringLiteral("1") : QStringLiteral("0") });
            if (c.decodes) {
                QCOMPARE(probeValues(out, QStringLiteral("UUID")), QStringList { c.uuid });
                QCOMPARE(probeValues(out, QStringLiteral("APP")), QStringList { planted });
            }
        }
    }

    void streamWindowArgumentCodec()
    {
        QString uuid, app;
        const QString valid = QStringLiteral("0123456789ABCDEF");
        const QString name = QString::fromUtf8("B\xC3\xBC" "ro <Desktop> & \"Games\" -NSDocumentRevisionsDebugMode");
        const QStringList args = StreamWindowLaunch::childArguments(valid, name);
        QCOMPARE(args.size(), 2);
        QCOMPARE(args.at(0), QStringLiteral("stream"));
        QVERIFY(StreamWindowLaunch::decode(args.at(1), uuid, app));
        QCOMPARE(uuid, valid);
        QCOMPARE(app, name);

        // Malformed or refused forms
        for (const QString& bad : { QStringLiteral("sdswindow."), QStringLiteral("sdswindow.3031"),
                                    QStringLiteral("sdswindow.3031.") , QStringLiteral("sdswindow..41"),
                                    QStringLiteral("sdswindow.3031.41.42"), QStringLiteral("sdswindow.3G31.41"),
                                    QStringLiteral("sdswindow.303.41"), QStringLiteral("sdswindow.3031.4A"),
                                    QStringLiteral("other.3031.41") }) {
            QVERIFY2(!StreamWindowLaunch::decode(bad, uuid, app), qPrintable(bad));
            QVERIFY(uuid.isEmpty() && app.isEmpty());
        }
        // A UUID that could be read as an option, and an overlong app name
        QVERIFY(!StreamWindowLaunch::decode(StreamWindowLaunch::childArguments(QStringLiteral("-platform"), name).at(1), uuid, app));
        QVERIFY(!StreamWindowLaunch::decode(StreamWindowLaunch::childArguments(valid, QString(StreamWindowLaunch::kMaxAppNameLength + 1, QLatin1Char('a'))).at(1), uuid, app));
        QVERIFY(StreamWindowLaunch::decode(StreamWindowLaunch::childArguments(valid, QString(StreamWindowLaunch::kMaxAppNameLength, QLatin1Char('a'))).at(1), uuid, app));

        // UUIDs: Sunshine and GameStream forms only, never a leading '-'
        for (const QString& ok : { QStringLiteral("0123456789ABCDEF"), QStringLiteral("12345678-9abc-def0-1234-56789abcdef0"),
                                   QStringLiteral("ABCDEF01-2345-6789-ABCD-EF0123456789") }) {
            QVERIFY2(NvComputer::isValidUuid(ok), qPrintable(ok));
        }
        for (const QString& bad : { QString(), QStringLiteral("-platformpluginpath"), QStringLiteral("-0123"),
                                    QStringLiteral("abc_def"), QStringLiteral("../evil"), QStringLiteral("uuid-pc-1"),
                                    QStringLiteral("0123 4567"), QString(65, QLatin1Char('a')) }) {
            QVERIFY2(!NvComputer::isValidUuid(bad), qPrintable(bad));
        }
    }

    void stalledHostMetricsReplyIsAbortedAndRecovers()
    {
        const TestCert hostA = TestCerts::makeSelfSigned("sds-host-stall");
        const TestCert hostB = TestCerts::makeSelfSigned("sds-host-healthy");
        const TestCert clientId = TestCerts::makeSelfSigned("sds-client-stall");
        QVERIFY(!hostA.cert().isNull() && !hostB.cert().isNull() && !clientId.cert().isNull());

        MetricsTlsServer serverA(
            hostA,
            clientId.cert(),
            200,
            R"({"cpu_percent":12.5,"gpu_percent":4.0,"ram_bytes":67108864,"vram_bytes":16777216})",
            MetricsTlsServer::PqGroup);
        serverA.stallFirstRequests = 1;
        QVERIFY(serverA.listening);

        MetricsTlsServer serverB(
            hostB,
            clientId.cert(),
            200,
            R"({"cpu_percent":44.0,"gpu_percent":9.5,"ram_bytes":134217728,"vram_bytes":33554432})",
            MetricsTlsServer::PqGroup);
        serverB.keepAlive = true;
        QVERIFY(serverB.listening);

        StreamSessionManager manager;
        manager.setMetricsPollIntervalMsForTest(60000);
        manager.setHostMetricsTimeoutMsForTest(60000);
        manager.setHostMetricsWatchdogMsForTest(250);

        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        configureTestLaunchCommand(manager, QStringLiteral("exec sleep 30"), readyDir.path());

        const QString uuidStall = QStringLiteral("uuid-watchdog-stall");
        const QString uuidHealthy = QStringLiteral("uuid-watchdog-healthy");

        auto makeTarget = [&clientId](quint16 port, const QSslCertificate& serverCert) {
            StreamSessionManager::HostMetricsTarget t;
            t.host = QStringLiteral("127.0.0.1");
            t.httpsPort = port;
            t.serverCert = serverCert;
            t.clientCert = clientId.cert();
            t.clientKey = clientId.key();
            return t;
        };
        manager.setHostMetricsTargetForTest(uuidStall, makeTarget(serverA.port(), hostA.cert()));
        manager.setHostMetricsTargetForTest(uuidHealthy, makeTarget(serverB.port(), hostB.cert()));

        QVERIFY(manager.launchStream(uuidStall, QStringLiteral("Watchdog PC"), QStringLiteral("Desktop")));
        QVERIFY(manager.launchStream(uuidHealthy, QStringLiteral("Healthy PC"), QStringLiteral("Desktop")));

        // First poll: serverB finishes over one pooled connection; serverA stalls.
        manager.pollMetricsNowForTest();
        QTRY_COMPARE_WITH_TIMEOUT(serverA.requestCount, 1, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(manager.streamMetrics(uuidHealthy).value(QStringLiteral("hasHostMetrics")).toBool(), 5000);
        QCOMPARE(serverB.requestCount, 1);
        QCOMPARE(serverB.acceptedConnections, 1);
        QVERIFY(manager.isHostMetricsRequestInFlightForTest(uuidStall));
        QVERIFY(!manager.streamMetrics(uuidStall).value(QStringLiteral("hasHostMetrics")).toBool());

        // Second poll past watchdog: serverA aborts and recovers; serverB reuses its pooled TLS socket.
        QTest::qWait(350);
        manager.pollMetricsNowForTest();

        QTRY_VERIFY_WITH_TIMEOUT(!manager.isHostMetricsRequestInFlightForTest(uuidStall), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(manager.streamMetrics(uuidStall).value(QStringLiteral("hasHostMetrics")).toBool(), 5000);
        QCOMPARE(manager.streamMetrics(uuidStall).value(QStringLiteral("hostCpu")).toDouble(), 12.5);
        QCOMPARE(serverA.requestCount, 2);

        QTRY_COMPARE_WITH_TIMEOUT(serverB.requestCount, 2, 5000);
        QCOMPARE(serverB.acceptedConnections, 1);

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void hostMetricsLogsSkipReasonsAndClearsStaleMetrics()
    {
        static QStringList* capturedLogs = nullptr;
        static QtMessageHandler prevHandler = nullptr;
        QStringList logs;
        struct HandlerGuard {
            explicit HandlerGuard(QStringList* out)
            {
                capturedLogs = out;
                prevHandler = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
                    if (capturedLogs && (type == QtWarningMsg || type == QtInfoMsg)) {
                        capturedLogs->append(msg);
                    }
                    if (prevHandler) {
                        prevHandler(type, ctx, msg);
                    }
                });
            }
            ~HandlerGuard()
            {
                qInstallMessageHandler(prevHandler);
                capturedLogs = nullptr;
                prevHandler = nullptr;
            }
        } guard(&logs);

        const TestCert host = TestCerts::makeSelfSigned("sds-host-skip");
        const TestCert clientId = TestCerts::makeSelfSigned("sds-client-skip");
        QVERIFY(!host.cert().isNull() && !clientId.cert().isNull());

        MetricsTlsServer server(
            host,
            clientId.cert(),
            200,
            R"({"cpu_percent":21.0,"gpu_percent":7.0,"ram_bytes":33554432,"vram_bytes":8388608})",
            MetricsTlsServer::PqGroup);
        QVERIFY(server.listening);

        StreamSessionManager manager;
        manager.setMetricsPollIntervalMsForTest(60000);
        MockComputerManager mockCm;
        manager.setComputerManager(&mockCm);

        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        configureTestLaunchCommand(manager, QStringLiteral("exec sleep 30"), readyDir.path());

        const QString uuid = QStringLiteral("uuid-skip-logs");
        StreamSessionManager::HostMetricsTarget validTarget;
        validTarget.host = QStringLiteral("127.0.0.1");
        validTarget.httpsPort = server.port();
        validTarget.serverCert = host.cert();
        validTarget.clientCert = clientId.cert();
        validTarget.clientKey = clientId.key();
        manager.setHostMetricsTargetForTest(uuid, validTarget);

        QVERIFY(manager.launchStream(uuid, QStringLiteral("SkipLog PC"), QStringLiteral("Desktop")));

        // Seed valid host metrics
        manager.pollMetricsNowForTest();
        QTRY_VERIFY_WITH_TIMEOUT(manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool(), 5000);

        // Remove test override so manager queries mockCm.sdsMetricsTarget()
        StreamSessionManager::HostMetricsTarget emptyTarget;
        manager.setHostMetricsTargetForTest(uuid, emptyTarget);
        mockCm.nextTarget = QVariantMap{ { QStringLiteral("skipReason"), QStringLiteral("offline") } };
        logs.clear();

        // 3 consecutive skips with same reason: logged once, stale metrics cleared on 3rd skip
        manager.pollMetricsNowForTest();
        manager.pollMetricsNowForTest();
        QVERIFY(manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool());
        manager.pollMetricsNowForTest();
        QVERIFY(!manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool());

        int offlineWarnings = 0;
        for (const QString& line : logs) {
            if (line.contains(QStringLiteral("Skipping host metrics poll")) && line.contains(QStringLiteral("offline"))) {
                offlineWarnings++;
            }
        }
        QCOMPARE(offlineWarnings, 1);

        // Transitioning to a new skip reason logs once for the new reason
        mockCm.nextTarget = QVariantMap{ { QStringLiteral("skipReason"), QStringLiteral("not_paired") } };
        manager.pollMetricsNowForTest();
        int notPairedWarnings = 0;
        for (const QString& line : logs) {
            if (line.contains(QStringLiteral("Skipping host metrics poll")) && line.contains(QStringLiteral("not_paired"))) {
                notPairedWarnings++;
            }
        }
        QCOMPARE(notPairedWarnings, 1);

        // Recovery logs once and restores hasHostMetrics
        manager.setHostMetricsTargetForTest(uuid, validTarget);
        manager.pollMetricsNowForTest();
        QTRY_VERIFY_WITH_TIMEOUT(manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool(), 5000);
        bool sawRecovered = false;
        for (const QString& line : logs) {
            if (line.contains(QStringLiteral("Host metrics recovered"))) {
                sawRecovered = true;
                break;
            }
        }
        QVERIFY(sawRecovered);

        // 3 consecutive invalid JSON replies also clear stale metrics
        server.setResponse(200, QByteArrayLiteral("{not-json"));
        for (int i = 0; i < 3; ++i) {
            manager.pollMetricsNowForTest();
            QTRY_VERIFY_WITH_TIMEOUT(!manager.isHostMetricsRequestInFlightForTest(uuid), 5000);
        }
        QVERIFY(!manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool());

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void stalledHostMetricsClearsStaleMetricsAfterThreeTimeouts()
    {
        const TestCert host = TestCerts::makeSelfSigned("sds-host-stall3");
        const TestCert clientId = TestCerts::makeSelfSigned("sds-client-stall3");
        QVERIFY(!host.cert().isNull() && !clientId.cert().isNull());

        MetricsTlsServer server(
            host,
            clientId.cert(),
            200,
            R"({"cpu_percent":30.0,"gpu_percent":10.0,"ram_bytes":67108864,"vram_bytes":16777216})",
            MetricsTlsServer::PqGroup);
        QVERIFY(server.listening);

        StreamSessionManager manager;
        manager.setMetricsPollIntervalMsForTest(60000);
        manager.setHostMetricsTimeoutMsForTest(60000);
        manager.setHostMetricsWatchdogMsForTest(150);

        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        configureTestLaunchCommand(manager, QStringLiteral("exec sleep 30"), readyDir.path());

        const QString uuid = QStringLiteral("uuid-watchdog-3stalls");
        StreamSessionManager::HostMetricsTarget target;
        target.host = QStringLiteral("127.0.0.1");
        target.httpsPort = server.port();
        target.serverCert = host.cert();
        target.clientCert = clientId.cert();
        target.clientKey = clientId.key();
        manager.setHostMetricsTargetForTest(uuid, target);

        QVERIFY(manager.launchStream(uuid, QStringLiteral("StallClear PC"), QStringLiteral("Desktop")));

        // Seed valid host metrics first
        manager.pollMetricsNowForTest();
        QTRY_VERIFY_WITH_TIMEOUT(manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool(), 5000);

        // Next 3 requests stall permanently
        server.stallFirstRequests = 100;
        for (int i = 0; i < 3; ++i) {
            const int expectedReq = server.requestCount + 1;
            manager.pollMetricsNowForTest();
            QTRY_COMPARE_WITH_TIMEOUT(server.requestCount, expectedReq, 5000);
            QTest::qWait(200);
        }
        // 3rd stall trips watchdog and clears stale host metrics
        manager.pollMetricsNowForTest();
        QVERIFY(!manager.streamMetrics(uuid).value(QStringLiteral("hasHostMetrics")).toBool());

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void sessionQuitFilterInterceptsQuitAndCloseEvents()
    {
        int triggerCount = 0;
        {
            QWindow dummyWindow;
            SessionQuitFilter filter(QCoreApplication::instance(), &dummyWindow, [&triggerCount]() {
                triggerCount++;
            });

            QEvent quitEv1(QEvent::Quit);
            quitEv1.accept();
            QCoreApplication::sendEvent(QCoreApplication::instance(), &quitEv1);
            QCOMPARE(triggerCount, 1);
            QVERIFY(!quitEv1.isAccepted());

            // Second Quit event is ignored too, without re-triggering the callback
            QEvent quitEv2(QEvent::Quit);
            quitEv2.accept();
            QCoreApplication::sendEvent(QCoreApplication::instance(), &quitEv2);
            QCOMPARE(triggerCount, 1);
            QVERIFY(!quitEv2.isAccepted());

            // Unrelated events pass through untouched
            QEvent userEv(QEvent::User);
            userEv.accept();
            QCoreApplication::sendEvent(QCoreApplication::instance(), &userEv);
            QVERIFY(userEv.isAccepted());
        }

        // QCloseEvent on the QWindow triggers once and clears cleanly when destroyed
        int closeCount = 0;
        QWindow win;
        {
            SessionQuitFilter filter(QCoreApplication::instance(), &win, [&closeCount]() {
                closeCount++;
            });
            QCloseEvent closeEv;
            closeEv.accept();
            QCoreApplication::sendEvent(&win, &closeEv);
            QCOMPARE(closeCount, 1);
            QVERIFY(!closeEv.isAccepted());
        }

        QCloseEvent afterDestroy;
        afterDestroy.accept();
        QCoreApplication::sendEvent(&win, &afterDestroy);
        QCOMPARE(closeCount, 1);
        QVERIFY(afterDestroy.isAccepted());
    }

#ifndef Q_OS_WIN
    void stopStreamEscalatesToKillForTermIgnoringChild()
    {
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        StreamSessionManager manager;

        // Part A: automatic timer escalation to SIGKILL after SIGTERM is demonstrably ignored
        const QString readyA = readyDir.path() + QStringLiteral("/auto.ready");
        const QString tmpA = readyDir.path() + QStringLiteral("/auto.tmp");
        configureTestLaunchCommand(
            manager,
            QStringLiteral("trap '' TERM; printf ok > '%1' && mv '%1' '%2'; exec sleep 30").arg(tmpA, readyA));
        manager.setStopKillEscalationMsForTest(900);

        const QString uuidAuto = QStringLiteral("uuid-kill-auto");
        QSignalSpy stoppingSpy(&manager, &StreamSessionManager::streamStoppingChanged);
        QVERIFY(manager.launchStream(uuidAuto, QStringLiteral("TermIgnoreAuto"), QStringLiteral("Desktop")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyA), 5000);

        QVERIFY(manager.stopStream(uuidAuto));
        QVERIFY(manager.isComputerStopping(uuidAuto));
        QVERIFY(manager.stoppingComputerUuids().contains(uuidAuto));
        QCOMPARE(stoppingSpy.count(), 1);

        // Child ignores SIGTERM so it stays alive until escalation timer fires
        QTest::qWait(150);
        QCOMPARE(manager.activeStreamCount(), 1);

        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
        QVERIFY(!manager.isComputerStopping(uuidAuto));
        QVERIFY(!manager.stoppingComputerUuids().contains(uuidAuto));

        // Part B: rapid duplicate stop within grace window is debounced; explicit force=true bypasses grace
        const QString readyB = readyDir.path() + QStringLiteral("/second.ready");
        const QString tmpB = readyDir.path() + QStringLiteral("/second.tmp");
        configureTestLaunchCommand(
            manager,
            QStringLiteral("trap '' TERM; printf ok > '%1' && mv '%1' '%2'; exec sleep 30").arg(tmpB, readyB));
        manager.setStopKillEscalationMsForTest(60000);
        manager.setForceKillGraceMsForTest(1200);

        const QString uuidSecond = QStringLiteral("uuid-kill-second");
        QVERIFY(manager.launchStream(uuidSecond, QStringLiteral("TermIgnoreSecond"), QStringLiteral("Desktop")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyB), 5000);

        QVERIFY(manager.stopStream(uuidSecond));
        QTest::qWait(50);
        // Within grace window: must NOT SIGKILL
        QVERIFY(manager.stopStream(uuidSecond));
        QTest::qWait(150);
        QCOMPARE(manager.activeStreamCount(), 1);

        // Explicit user confirmation (force=true) force-kills immediately even inside grace window
        QVERIFY(manager.stopStream(uuidSecond, true));
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 3000);

        // Part C: second stopStream(uuid, false) after grace window expires force-kills
        const QString readyC = readyDir.path() + QStringLiteral("/third.ready");
        const QString tmpC = readyDir.path() + QStringLiteral("/third.tmp");
        configureTestLaunchCommand(
            manager,
            QStringLiteral("trap '' TERM; printf ok > '%1' && mv '%1' '%2'; exec sleep 30").arg(tmpC, readyC));
        manager.setForceKillGraceMsForTest(250);

        const QString uuidThird = QStringLiteral("uuid-kill-third");
        QVERIFY(manager.launchStream(uuidThird, QStringLiteral("TermIgnoreThird"), QStringLiteral("Desktop")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyC), 5000);

        QVERIFY(manager.stopStream(uuidThird));
        QTest::qWait(350);
        QVERIFY(manager.stopStream(uuidThird));
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 3000);
    }

    void focusStreamWritesControlCommandAndRejectsStoppingOrUnknown()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString outFile = dir.path() + QStringLiteral("/focus.out");
        const QString tmpFile = dir.path() + QStringLiteral("/focus.tmp");

        StreamSessionManager manager;
        manager.setStopKillEscalationMsForTest(200);
        configureTestLaunchCommand(
            manager,
            QStringLiteral("trap '' TERM; IFS= read -r line; printf '%s' \"$line\" > '%1' && mv '%1' '%2'; exec sleep 30")
                .arg(tmpFile, outFile));

        QVERIFY(!manager.focusStream(QString()));
        QVERIFY(!manager.focusStream(QStringLiteral("unknown-uuid")));

        const QString uuid = QStringLiteral("uuid-focus-pipe");
        QVERIFY(manager.launchStream(uuid, QStringLiteral("Focus PC"), QStringLiteral("Desktop")));
        QVERIFY(manager.focusStream(uuid));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

        QFile f(outFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArrayLiteral("FOCUS"));

        // While stopping, focusStream must reject
        QVERIFY(manager.stopStream(uuid));
        QVERIFY(manager.isComputerStopping(uuid));
        QVERIFY(!manager.focusStream(uuid));

        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void destructorDoesNotSendSecondSigtermAfterStopAllStreams()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString readyFile = dir.path() + QStringLiteral("/ready");
        const QString tmpReadyFile = dir.path() + QStringLiteral("/ready.tmp");
        const QString termLog = dir.path() + QStringLiteral("/terms.log");
        const QString doneFile = dir.path() + QStringLiteral("/done");
        const QString tmpDoneFile = dir.path() + QStringLiteral("/done.tmp");

        auto manager = std::make_unique<StreamSessionManager>();
        manager->setStopKillEscalationMsForTest(5000);

        const QString script = QStringLiteral(
            "if command -v python3 >/dev/null 2>&1; then "
            "exec python3 -c '"
            "import os, signal, time\n"
            "count = 0\n"
            "stopping = False\n"
            "def on_term(signum, frame):\n"
            "    global count, stopping\n"
            "    count += 1\n"
            "    with open(\"%1\", \"a\") as f:\n"
            "        f.write(str(count) + \"\\n\")\n"
            "    if count >= 2:\n"
            "        os._exit(1)\n"
            "    stopping = True\n"
            "signal.signal(signal.SIGTERM, on_term)\n"
            "with open(\"%2\", \"w\") as f:\n"
            "    f.write(\"ok\")\n"
            "os.replace(\"%2\", \"%3\")\n"
            "while not stopping:\n"
            "    time.sleep(0.02)\n"
            "time.sleep(0.3)\n"
            "with open(\"%4\", \"w\") as f:\n"
            "    f.write(\"ok\")\n"
            "os.replace(\"%4\", \"%5\")\n"
            "'; fi; "
            "c=0; stopping=0; "
            "trap 'c=$((c+1)); printf \"%s\\n\" \"$c\" >> \"%1\"; [ \"$c\" -ge 2 ] && exit 1; stopping=1' TERM; "
            "printf ok > \"%2\" && mv \"%2\" \"%3\"; "
            "while [ \"$stopping\" = 0 ]; do sleep 0.05; done; "
            "sleep 0.3; "
            "printf ok > \"%4\" && mv \"%4\" \"%5\"; "
            "exit 0")
            .arg(termLog, tmpReadyFile, readyFile, tmpDoneFile, doneFile);

        configureTestLaunchCommand(*manager, script);

        const QString uuid = QStringLiteral("uuid-single-sigterm");
        QVERIFY(manager->launchStream(uuid, QStringLiteral("SingleTerm"), QStringLiteral("Desktop")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyFile), 5000);

        manager->stopAllStreams();
        // Destroying immediately while the child is gracefully shutting down must wait without
        // delivering a second SIGTERM that would trigger _exit(1).
        manager.reset();

        QVERIFY2(QFile::exists(doneFile), "Child did not complete graceful teardown (second SIGTERM likely killed it)");
        QFile f(termLog);
        QVERIFY(f.open(QIODevice::ReadOnly));
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
#else
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', QString::SkipEmptyParts);
#endif
        QCOMPARE(lines, QStringList{QStringLiteral("1")});
    }
#endif

    void focusStreamSendsFocusCommandOverControlPipe()
    {
        StreamSessionManager manager;
        manager.setStopKillEscalationMsForTest(500);
        QTemporaryDir markerDir;
        QVERIFY(markerDir.isValid());

        const QString uuid1 = QStringLiteral("11111111-1111-1111-1111-111111111111");
        const QString uuid2 = QStringLiteral("22222222-2222-2222-2222-222222222222");
        const QString token1 = StreamWindowLaunch::childArguments(uuid1, QStringLiteral("Desktop")).at(1);
        const QString token2 = StreamWindowLaunch::childArguments(uuid2, QStringLiteral("Desktop")).at(1);

        QVERIFY(!manager.focusStream(QString()));
        QVERIFY(!manager.focusStream(QStringLiteral("unknown-uuid")));
#ifdef Q_OS_WIN
        const QString winScript = QStringLiteral(
            "if ($env:MOONLIGHT_CONTROL_PIPE -ne '1') { exit 2 }; "
            "$logPath = Join-Path '%1' ($args[1] + '.log'); "
            "[System.IO.File]::WriteAllText((Join-Path '%1' ($args[1] + '.ready')), 'ok'); "
            "while (($line = [Console]::In.ReadLine()) -ne $null) { "
            "  if ($line -eq 'FOCUS') { [System.IO.File]::AppendAllText($logPath, \"FOCUS`n\") } "
            "} #").arg(markerDir.path());
        manager.setExecutableOverrideForTest(QStringLiteral("powershell.exe"),
                                             {QStringLiteral("-NoProfile"),
                                              QStringLiteral("-NonInteractive"),
                                              QStringLiteral("-WindowStyle"),
                                              QStringLiteral("Hidden"),
                                              QStringLiteral("-Command"),
                                              winScript});
#else
        manager.setExecutableOverrideForTest(
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"),
             QStringLiteral("test \"$MOONLIGHT_CONTROL_PIPE\" = \"1\" || exit 2; "
                            "while IFS= read -r line; do "
                            "  if [ \"$line\" = \"FOCUS\" ]; then printf 'FOCUS\\n' >> \"$0/$2.log\"; fi; "
                            "done"),
             markerDir.path()});
#endif

        QVERIFY(manager.launchStream(uuid1, QStringLiteral("Workstation 1"), QStringLiteral("Desktop")));
        QVERIFY(manager.launchStream(uuid2, QStringLiteral("Workstation 2"), QStringLiteral("Desktop")));
        QCOMPARE(manager.activeStreamCount(), 2);

#ifdef Q_OS_WIN
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(markerDir.path() + QStringLiteral("/") + token1 + QStringLiteral(".ready")), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(markerDir.path() + QStringLiteral("/") + token2 + QStringLiteral(".ready")), 10000);
#endif

        auto readLines = [&markerDir](const QString& token) -> QStringList {
            QFile f(markerDir.path() + QStringLiteral("/") + token + QStringLiteral(".log"));
            if (!f.open(QIODevice::ReadOnly)) {
                return {};
            }
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
            return QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
#else
            return QString::fromUtf8(f.readAll()).split('\n', QString::SkipEmptyParts);
#endif
        };

        QVERIFY(manager.focusStream(uuid2));
        QTRY_COMPARE_WITH_TIMEOUT(readLines(token2).size(), 1, 5000);
        QCOMPARE(readLines(token2).at(0), QStringLiteral("FOCUS"));
        QVERIFY(!QFile::exists(markerDir.path() + QStringLiteral("/") + token1 + QStringLiteral(".log")));

        QVERIFY(manager.focusStream(uuid1));
        QTRY_COMPARE_WITH_TIMEOUT(readLines(token1).size(), 1, 5000);
        QCOMPARE(readLines(token1).at(0), QStringLiteral("FOCUS"));

        QVERIFY(manager.focusStream(uuid2));
        QTRY_COMPARE_WITH_TIMEOUT(readLines(token2).size(), 2, 5000);

        QVERIFY(manager.stopStream(uuid1));
        QVERIFY(!manager.focusStream(uuid1));
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 1, 5000);
        QVERIFY(!manager.focusStream(uuid1));

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void formatsPcWindowTitleAndPassesComputerNameToChild()
    {
        QCOMPARE(StreamSessionManager::formatWindowTitle(QString()), QString());
        QCOMPARE(StreamSessionManager::formatWindowTitle(QStringLiteral("   ")), QString());
#ifdef Q_OS_DARWIN
        QCOMPARE(StreamSessionManager::formatWindowTitle(QStringLiteral("  Host B Linux  ")),
                 QStringLiteral("Host B Linux"));
#else
        QCOMPARE(StreamSessionManager::formatWindowTitle(QStringLiteral("  Host B Linux  ")),
                 QStringLiteral("Host B Linux - Moonlight"));
#endif

        StreamSessionManager manager;
        QTemporaryDir outDir;
        QVERIFY(outDir.isValid());

        const QString uuid1 = QStringLiteral("33333333-3333-3333-3333-333333333333");
        const QString uuid2 = QStringLiteral("44444444-4444-4444-4444-444444444444");
        const QString token1 = StreamWindowLaunch::childArguments(uuid1, QStringLiteral("Desktop")).at(1);
        const QString token2 = StreamWindowLaunch::childArguments(uuid2, QStringLiteral("Desktop")).at(1);

#ifdef Q_OS_WIN
        const QString winScript = QStringLiteral(
            "Add-Type -AssemblyName System.Windows.Forms; "
            "$f = New-Object System.Windows.Forms.Form; "
            "$f.ShowInTaskbar = $false; "
            "$f.WindowState = 'Minimized'; "
            "$f.add_Shown({ [System.IO.File]::WriteAllText((Join-Path '%1' ($args[1] + '.name')), $env:MOONLIGHT_COMPUTER_NAME) }); "
            "[System.Windows.Forms.Application]::Run($f) #").arg(outDir.path());
        manager.setExecutableOverrideForTest(QStringLiteral("powershell.exe"),
                                             {QStringLiteral("-NoProfile"),
                                              QStringLiteral("-NonInteractive"),
                                              QStringLiteral("-WindowStyle"),
                                              QStringLiteral("Hidden"),
                                              QStringLiteral("-Command"),
                                              winScript});
#else
        manager.setExecutableOverrideForTest(
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"),
             QStringLiteral("printf '%s' \"$MOONLIGHT_COMPUTER_NAME\" > \"$0/$2.name\"; exec sleep 30"),
             outDir.path()});
#endif

        QVERIFY(manager.launchStream(uuid1, QStringLiteral("  Host A Linux  "), QStringLiteral("Desktop")));
        QVERIFY(manager.launchStream(uuid2, QString(), QStringLiteral("Desktop")));

        auto readFile = [&outDir](const QString& token) -> QString {
            QFile f(outDir.path() + QStringLiteral("/") + token + QStringLiteral(".name"));
            if (!f.open(QIODevice::ReadOnly)) {
                return QString();
            }
            return QString::fromUtf8(f.readAll());
        };

        QTRY_COMPARE_WITH_TIMEOUT(readFile(token1), QStringLiteral("Host A Linux"), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(readFile(token2), uuid2, 5000);

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void stopStreamSafeWhenStoppingSignalMutatesMap()
    {
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        const QString ready = readyDir.path() + QStringLiteral("/stop.ready");
        const QString tmp = readyDir.path() + QStringLiteral("/stop.tmp");

        StreamSessionManager manager;
        manager.setStopKillEscalationMsForTest(200);
        configureTestLaunchCommand(
            manager,
            QStringLiteral("trap '' TERM; printf ok > '%1' && mv '%1' '%2'; exec sleep 30").arg(tmp, ready));

        const QString uuidTarget = QStringLiteral("uuid-stop-mutate-target");
        QVERIFY(manager.launchStream(uuidTarget, QStringLiteral("TargetPC"), QStringLiteral("Desktop")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(ready), 5000);

        bool mutated = false;
        connect(&manager, &StreamSessionManager::streamStoppingChanged, &manager, [&]() {
            if (mutated) {
                return;
            }
            mutated = true;
            configureTestLaunchCommand(manager, QStringLiteral("exec sleep 30"));
            // Launch many extra streams inside the signal handler to force QHash rehash
            for (int i = 0; i < 32; ++i) {
                manager.launchStream(QStringLiteral("uuid-rehash-%1").arg(i),
                                     QStringLiteral("RehashPC %1").arg(i),
                                     QStringLiteral("Desktop"));
            }
        });

        QVERIFY(manager.stopStream(uuidTarget));
        QVERIFY(mutated);
        // Both target (via escalation timer) and rehash streams must exit cleanly without UAF
        QTRY_COMPARE_WITH_TIMEOUT(manager.isComputerStopping(uuidTarget), false, 5000);
        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }

    void destructorParallelizesHungChildren()
    {
#ifndef Q_OS_WIN
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());

        auto manager = std::make_unique<StreamSessionManager>();
        manager->setStopKillEscalationMsForTest(60000);
        constexpr int kChildCount = 4;
        for (int i = 0; i < kChildCount; ++i) {
            const QString ready = readyDir.path() + QStringLiteral("/hung-%1.ready").arg(i);
            const QString tmp = readyDir.path() + QStringLiteral("/hung-%1.tmp").arg(i);
            configureTestLaunchCommand(
                *manager,
                QStringLiteral("trap '' TERM; printf ok > '%1' && mv '%1' '%2'; exec sleep 30").arg(tmp, ready));
            QVERIFY(manager->launchStream(QStringLiteral("uuid-hung-%1").arg(i),
                                          QStringLiteral("HungPC %1").arg(i),
                                          QStringLiteral("Desktop")));
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(ready), 5000);
        }

        QElapsedTimer elapsed;
        elapsed.start();
        manager.reset();
        const qint64 ms = elapsed.elapsed();
        // Sequential teardown of 4 SIGTERM-ignoring children would take >= 12000 ms;
        // parallel teardown shares one 3000 ms TERM + 1000 ms KILL deadline (~3000-4000 ms total).
        QVERIFY2(ms < 7000, qPrintable(QStringLiteral("Destructor took too long: %1 ms").arg(ms)));
#else
        QSKIP("POSIX SIGTERM-ignoring teardown timing test");
#endif
    }

    void parsesTargetScreenOriginAndMatchesDisplayOrigin()
    {
        QPoint origin(42, 42);
        QVERIFY(StreamWindowLaunch::parseTargetScreenOrigin("1710", "-333", origin));
        QCOMPARE(origin, QPoint(1710, -333));
        QVERIFY(StreamWindowLaunch::parseTargetScreenOrigin("0", "0", origin));
        QCOMPARE(origin, QPoint(0, 0));
        QVERIFY(StreamWindowLaunch::parseTargetScreenOrigin("-100000", "100000", origin));
        QCOMPARE(origin, QPoint(-100000, 100000));
        QVERIFY(StreamWindowLaunch::parseTargetScreenOrigin("+120", "-45", origin));
        QCOMPARE(origin, QPoint(120, -45));

        const QPoint sentinel(7, 8);
        for (const QPair<QByteArray, QByteArray>& bad : {
                 QPair<QByteArray, QByteArray>("", "0"),
                 QPair<QByteArray, QByteArray>("0", ""),
                 QPair<QByteArray, QByteArray>("", ""),
                 QPair<QByteArray, QByteArray>(" 0", "0"),
                 QPair<QByteArray, QByteArray>("0 ", "0"),
                 QPair<QByteArray, QByteArray>("10px", "0"),
                 QPair<QByteArray, QByteArray>("0", "1.5"),
                 QPair<QByteArray, QByteArray>("-", "0"),
                 QPair<QByteArray, QByteArray>("+", "0"),
                 QPair<QByteArray, QByteArray>("0x10", "0"),
                 QPair<QByteArray, QByteArray>("--10", "0"),
                 QPair<QByteArray, QByteArray>("10 20", "0"),
                 QPair<QByteArray, QByteArray>("100001", "0"),
                 QPair<QByteArray, QByteArray>("0", "-100001"),
                 QPair<QByteArray, QByteArray>("99999999999999999999", "0"),
             }) {
            origin = sentinel;
            QVERIFY2(!StreamWindowLaunch::parseTargetScreenOrigin(bad.first, bad.second, origin),
                     qPrintable(QStringLiteral("accepted (%1, %2)")
                                    .arg(QString::fromLatin1(bad.first), QString::fromLatin1(bad.second))));
            QCOMPARE(origin, sentinel);
        }

        const QVector<QRect> empty;
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(1710, -333), empty, 0), 0);

        const QVector<QRect> multi {
            QRect(0, 0, 1710, 1112),
            QRect(1710, -333, 2560, 1440),
        };
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(1710, -333), multi, 0), 1);
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(0, 0), multi, 1), 0);
        // Interior point containment match
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(2500, 100), multi, 0), 1);
        // Unknown/disconnected display falls back cleanly (and clamps fallbackIndex)
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(9000, 9000), multi, 0), 0);
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(9000, 9000), multi, 99), 1);
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(9000, 9000), multi, -5), 0);

        // Failed SDL_GetDisplayBounds entries stored as empty QRect must not match (0, 0)
        const QVector<QRect> withGap {
            QRect(),
            QRect(0, 0, 1920, 1080),
        };
        QCOMPARE(StreamWindowLaunch::matchDisplayOrigin(QPoint(0, 0), withGap, 0), 1);
    }

    void propagatesTargetScreenOriginOnlyWhenWindowVisible()
    {
        struct EnvGuard
        {
            QByteArray oldX;
            QByteArray oldY;
            bool hadX = false;
            bool hadY = false;

            EnvGuard()
            {
                if (qEnvironmentVariableIsSet(StreamWindowLaunch::kTargetScreenXEnv)) {
                    hadX = true;
                    oldX = qgetenv(StreamWindowLaunch::kTargetScreenXEnv);
                }
                if (qEnvironmentVariableIsSet(StreamWindowLaunch::kTargetScreenYEnv)) {
                    hadY = true;
                    oldY = qgetenv(StreamWindowLaunch::kTargetScreenYEnv);
                }
            }

            ~EnvGuard()
            {
                if (hadX) {
                    qputenv(StreamWindowLaunch::kTargetScreenXEnv, oldX);
                } else {
                    qunsetenv(StreamWindowLaunch::kTargetScreenXEnv);
                }
                if (hadY) {
                    qputenv(StreamWindowLaunch::kTargetScreenYEnv, oldY);
                } else {
                    qunsetenv(StreamWindowLaunch::kTargetScreenYEnv);
                }
            }
        } envGuard;

        // Seed stale parent env values to verify omission removes them when no visible QWindow exists.
        qputenv(StreamWindowLaunch::kTargetScreenXEnv, "12345");
        qputenv(StreamWindowLaunch::kTargetScreenYEnv, "-6789");

        for (QWindow* existing : QGuiApplication::topLevelWindows()) {
            QVERIFY(existing == nullptr || !existing->isVisible());
        }

        StreamSessionManager manager;
        QTemporaryDir outDir;
        QVERIFY(outDir.isValid());

        const QString uuidNoWin = QStringLiteral("55555555-5555-5555-5555-555555555555");
        const QString uuidWithWin = QStringLiteral("66666666-6666-6666-6666-666666666666");
        const QString uuidHiddenWin = QStringLiteral("77777777-7777-7777-7777-777777777777");
        const QString tokenNoWin = StreamWindowLaunch::childArguments(uuidNoWin, QStringLiteral("Desktop")).at(1);
        const QString tokenWithWin = StreamWindowLaunch::childArguments(uuidWithWin, QStringLiteral("Desktop")).at(1);
        const QString tokenHiddenWin = StreamWindowLaunch::childArguments(uuidHiddenWin, QStringLiteral("Desktop")).at(1);

#ifdef Q_OS_WIN
        const QString winScript = QStringLiteral(
            "Add-Type -AssemblyName System.Windows.Forms; "
            "$f = New-Object System.Windows.Forms.Form; "
            "$f.ShowInTaskbar = $false; "
            "$f.WindowState = 'Minimized'; "
            "$f.add_Shown({ "
            "  $x = if (Test-Path Env:%1) { 'SET:' + $env:%1 } else { 'UNSET' }; "
            "  $y = if (Test-Path Env:%2) { 'SET:' + $env:%2 } else { 'UNSET' }; "
            "  [System.IO.File]::WriteAllText((Join-Path '%3' ($args[1] + '.env')), \"$x|$y\") "
            "}); "
            "[System.Windows.Forms.Application]::Run($f) #")
            .arg(QString::fromLatin1(StreamWindowLaunch::kTargetScreenXEnv),
                 QString::fromLatin1(StreamWindowLaunch::kTargetScreenYEnv),
                 outDir.path());
        manager.setExecutableOverrideForTest(QStringLiteral("powershell.exe"),
                                             {QStringLiteral("-NoProfile"),
                                              QStringLiteral("-NonInteractive"),
                                              QStringLiteral("-WindowStyle"),
                                              QStringLiteral("Hidden"),
                                              QStringLiteral("-Command"),
                                              winScript});
#else
        const QString unixScript = QStringLiteral(
            "x=${%1+SET:$%1}; y=${%2+SET:$%2}; "
            "printf '%s|%s' \"${x:-UNSET}\" \"${y:-UNSET}\" > \"$0/$2.env\"; "
            "exec sleep 30")
            .arg(QString::fromLatin1(StreamWindowLaunch::kTargetScreenXEnv),
                 QString::fromLatin1(StreamWindowLaunch::kTargetScreenYEnv));
        manager.setExecutableOverrideForTest(
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"), unixScript, outDir.path()});
#endif

        auto readEnvFile = [&outDir](const QString& token) -> QString {
            QFile f(outDir.path() + QStringLiteral("/") + token + QStringLiteral(".env"));
            if (!f.open(QIODevice::ReadOnly)) {
                return QString();
            }
            return QString::fromUtf8(f.readAll());
        };

        QVERIFY(manager.launchStream(uuidNoWin, QStringLiteral("NoWin"), QStringLiteral("Desktop")));
        QTRY_COMPARE_WITH_TIMEOUT(readEnvFile(tokenNoWin), QStringLiteral("UNSET|UNSET"), 5000);

        QWindow win;
        win.setGeometry(0, 0, 160, 120);
        win.show();
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(win.isVisible() && win.screen() != nullptr, 5000);
        const QRect screenGeo = win.screen()->geometry();
        const QString expectedSet = QStringLiteral("SET:%1|SET:%2").arg(screenGeo.x()).arg(screenGeo.y());

        QVERIFY(manager.launchStream(uuidWithWin, QStringLiteral("WithWin"), QStringLiteral("Desktop")));
        QTRY_COMPARE_WITH_TIMEOUT(readEnvFile(tokenWithWin), expectedSet, 5000);

        win.hide();
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(!win.isVisible(), 5000);

        QVERIFY(manager.launchStream(uuidHiddenWin, QStringLiteral("HiddenWin"), QStringLiteral("Desktop")));
        QTRY_COMPARE_WITH_TIMEOUT(readEnvFile(tokenHiddenWin), QStringLiteral("UNSET|UNSET"), 5000);

        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
    }
};

namespace {
QStringList g_ProbeScannedDirs;
void probeMessageHandler(QtMsgType, const QMessageLogContext& context, const QString& message)
{
    if (context.category != nullptr && qstrcmp(context.category, "qt.core.plugin.factoryloader") == 0 &&
            message.contains(QStringLiteral("checking directory path"))) {
        g_ProbeScannedDirs.append(message);
    }
}
} // namespace

int runStreamWindowProbe(int argc, char** argv)
{
    // argv: <exe> --sds-stream-window-probe <out file> <raw|hardened> <child arguments...>
    // raw: Qt parses the whole command line, as the app did before review F3.
    // hardened: what main() does now: Qt gets argv[0] only and the app's parsers read
    // StartupHardening::withoutToolkitOptions(processArguments()).
    // Every plugin folder Qt scans is recorded (QT_DEBUG_PLUGINS).
    qputenv("QT_DEBUG_PLUGINS", "1");
    qInstallMessageHandler(probeMessageHandler);
    QStringList original;
    for (int i = 0; i < argc; ++i) {
        original.append(QString::fromLocal8Bit(argv[i]));
    }
    const QString outPath = original.value(2);
    const bool hardened = original.value(3) == QLatin1String("hardened");
    static int qtArgc = 1;
    qtArgc = hardened ? 1 : argc;
    QGuiApplication app(qtArgc, argv);
    const QStringList appArgs = hardened
            ? StartupHardening::withoutToolkitOptions(StartupHardening::processArguments(argc, argv))
            : original;

    QString uuid;
    QString appName;
    const int stream = appArgs.indexOf(QStringLiteral("stream"), 4);
    const bool decoded = stream > 0 && stream + 1 < appArgs.size() &&
            StreamWindowLaunch::decode(appArgs.at(stream + 1), uuid, appName);

    QFile out(outPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return 2;
    }
    QString text;
    for (const QString& arg : original) {
        text += QStringLiteral("ARG=") + arg + QLatin1Char('\n');
    }
    for (const QString& path : QCoreApplication::libraryPaths()) {
        text += QStringLiteral("LIBPATH=") + path + QLatin1Char('\n');
    }
    for (const QString& scanned : g_ProbeScannedDirs) {
        text += QStringLiteral("SCANNED=") + scanned + QLatin1Char('\n');
    }
    text += QStringLiteral("DECODED=") + (decoded ? QStringLiteral("1") : QStringLiteral("0")) + QLatin1Char('\n');
    if (decoded) {
        text += QStringLiteral("UUID=") + uuid + QLatin1Char('\n') + QStringLiteral("APP=") + appName + QLatin1Char('\n');
    }
    out.write(text.toUtf8());
    return 0;
}

int runStreamSessionManagerTests(int argc, char** argv)
{
    TestStreamSessionManager test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_streamsessionmanager.moc"
