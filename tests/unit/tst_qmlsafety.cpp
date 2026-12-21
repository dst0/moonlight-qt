// Host-controlled strings in the UI (security review finding 4): host names are sanitized at
// ingestion, and the QML engine can never load remote content, even from markup.

#include <QtTest>

#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSettings>
#include <QCryptographicHash>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <cstdio>

#include <memory>

#include "backend/nvaddress.h"
#include "backend/nvapp.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"
#include "gui/qmlnetworkpolicy.h"
#include "settings/streamingpreferences.h"
#include "tests.h"

namespace {

// Local TCP listener that records whether anything tried to connect.
class ConnectionProbe
{
public:
    bool listen() { return m_Server.listen(QHostAddress::LocalHost, 0); }
    quint16 port() const { return m_Server.serverPort(); }
    QString url(const char* path) const
    {
        return QStringLiteral("http://127.0.0.1:%1/%2").arg(port()).arg(QString::fromLatin1(path));
    }

    // Waits up to timeoutMs (pumping events) and returns true if a connection arrived.
    bool sawConnection(int timeoutMs)
    {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < timeoutMs) {
            if (m_Server.hasPendingConnections() || m_Server.waitForNewConnection(10)) {
                while (QTcpSocket* s = m_Server.nextPendingConnection()) {
                    s->abort();
                    s->deleteLater();
                }
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        return false;
    }

private:
    QTcpServer m_Server;
};

std::unique_ptr<QObject> createQml(QQmlEngine& engine, const QByteArray& qml)
{
    QQmlComponent component(&engine);
    component.setData(qml, QUrl(QStringLiteral("qrc:/sds-qmlsafety-test.qml")));
    std::unique_ptr<QObject> obj(component.create());
    if (!obj) {
        qWarning().noquote() << component.errorString();
    }
    return obj;
}

const QString kImgMarkup = QStringLiteral("<img src=\"%1\">Evil PC");

QString sourceRoot()
{
    const QString root = qEnvironmentVariable("SDS_SOURCE_ROOT");
    if (!root.isEmpty()) {
        return root;
    }
    const QString source = QFINDTESTDATA("tst_qmlsafety.cpp");
    return source.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(source).absolutePath() + "/../..");
}

} // namespace

// Minimal stand-ins for the C++ singletons/types AutoResizingComboBox.qml and StreamSegue.qml import
class SdsTestStubGamepadNavigation : public QObject
{
    Q_OBJECT
public:
    Q_INVOKABLE void setUiNavMode(bool) {}
    Q_INVOKABLE void enable() {}
    Q_INVOKABLE void disable() {}
    Q_INVOKABLE int getConnectedGamepads() { return 0; }
};

class SdsTestStubSystemProperties : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool usesMaterial3Theme READ usesMaterial3Theme CONSTANT)
public:
    bool usesMaterial3Theme() const { return false; }
    Q_INVOKABLE void waitForAsyncLoad() {}
};

class SdsTestStubSession : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString computerName READ computerName CONSTANT)
    Q_PROPERTY(QStringList launchWarnings READ launchWarnings NOTIFY launchWarningsChanged)
public:
    using QObject::QObject;
    QString computerName() const { return QStringLiteral("TestHost"); }
    QStringList launchWarnings() const { return {}; }
    bool initResult = true;
    int finishPickerCalls = 0;
    QList<QUrl> lastSentFiles;

    Q_INVOKABLE bool initialize(QObject*) { return initResult; }
    Q_INVOKABLE void start() {}
    Q_INVOKABLE void finishSdsFilePicker() { ++finishPickerCalls; }
    Q_INVOKABLE void sendFilesToHost(const QList<QUrl>& urls) { lastSentFiles = urls; }

signals:
    void stageStarting(QString stage);
    void stageFailed(QString stage, int errorCode, QString failingPorts);
    void connectionStarted();
    void sdsFilePickerRequested();
    void displayLaunchError(QString text);
    void quitStarting();
    void sessionFinished(int portTestResult);
    void readyForDeletion();
    void launchWarningsChanged();
};

class SdsTestStubComputerModel : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
};

class SdsTestStubAppModel : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
};

class SdsTestStubComputerManager : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
signals:
    void quitAppCompleted(QVariant error);
};

class SdsTestStubStreamSessionManager : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    QStringList streamingUuids;
    QStringList stoppedUuids;
    QStringList launchedArgs;

    void reset()
    {
        streamingUuids.clear();
        stoppedUuids.clear();
        launchedArgs.clear();
    }

    Q_INVOKABLE bool isComputerStreaming(const QString& uuid) const
    {
        return streamingUuids.contains(uuid);
    }

    Q_INVOKABLE bool stopStream(const QString& uuid, bool = false)
    {
        stoppedUuids.append(uuid);
        return streamingUuids.contains(uuid);
    }

    Q_INVOKABLE bool launchStream(const QString& uuid, const QString& name, const QString& app)
    {
        launchedArgs.append(uuid + QLatin1Char('|') + name + QLatin1Char('|') + app);
        return true;
    }

signals:
    void activeStreamsChanged();
};

class SdsTestStubSingletonObject : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
};

class SdsTestStubShortcutConflictsController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int activeFixableCount READ activeFixableCount NOTIFY conflictsChanged)
    Q_PROPERTY(QVariantList conflictsModel READ conflictsModel NOTIFY conflictsChanged)
    Q_PROPERTY(bool accessibilityGranted READ accessibilityGranted NOTIFY conflictsChanged)
    Q_PROPERTY(bool isAdHocSigned READ isAdHocSigned NOTIFY conflictsChanged)
    Q_PROPERTY(bool secureEventInputActive READ secureEventInputActive NOTIFY conflictsChanged)
    Q_PROPERTY(QString clientOs READ clientOs CONSTANT)
    Q_PROPERTY(QString hostOs READ hostOs NOTIFY conflictsChanged)
    Q_PROPERTY(int effectiveMode READ effectiveMode NOTIFY conflictsChanged)
public:
    int activeFixableCount() const { return 0; }
    QVariantList conflictsModel() const { return {}; }
    bool accessibilityGranted() const { return false; }
    bool isAdHocSigned() const { return false; }
    bool secureEventInputActive() const { return false; }
    QString clientOs() const { return QStringLiteral("macos"); }
    QString hostOs() const { return QStringLiteral("linux"); }
    int effectiveMode() const { return 1; }
    Q_INVOKABLE void refresh(const QString& = QString(), const QString& = QString()) {}
    Q_INVOKABLE bool hasUnsnoozedLaunchConflicts(const QString&, const QString&) { return false; }
    Q_INVOKABLE bool applyFix(const QString&) { return false; }
    Q_INVOKABLE void setConflictIgnored(const QString&, const QString&, bool) {}
    Q_INVOKABLE void setMacCaptureCmdTab(bool) {}
    Q_INVOKABLE void setMacCaptureCmdSpace(bool) {}
    Q_INVOKABLE void startLivePolling() {}
    Q_INVOKABLE void stopLivePolling() {}
signals:
    void conflictsChanged();
};

namespace {

SdsTestStubComputerManager* testStubComputerManager()
{
    static SdsTestStubComputerManager instance;
    return &instance;
}

SdsTestStubStreamSessionManager* testStubStreamSessionManager()
{
    static SdsTestStubStreamSessionManager instance;
    return &instance;
}

void ensureQmlTestStubsRegistered()
{
    static bool registered = false;
    static SdsTestStubGamepadNavigation nav;
    static SdsTestStubSystemProperties props;
    static SdsTestStubSingletonObject updateMgr;
    static SdsTestStubShortcutConflictsController shortcutConflictsCtrl;
    if (!registered) {
        auto registerCppSingleton = [](const char* uri, const char* name, auto* instance) {
            using T = std::remove_pointer_t<decltype(instance)>;
            QQmlEngine::setObjectOwnership(instance, QQmlEngine::CppOwnership);
            qmlRegisterSingletonType<T>(uri, 1, 0, name,
                                        [instance](QQmlEngine*, QJSEngine*) -> QObject* {
                                            QQmlEngine::setObjectOwnership(instance, QQmlEngine::CppOwnership);
                                            return instance;
                                        });
        };
        registerCppSingleton("SdlGamepadKeyNavigation", "SdlGamepadKeyNavigation", &nav);
        registerCppSingleton("SystemProperties", "SystemProperties", &props);
        registerCppSingleton("StreamingPreferences", "StreamingPreferences", StreamingPreferences::get());
        registerCppSingleton("ComputerManager", "ComputerManager", testStubComputerManager());
        registerCppSingleton("StreamSessionManager", "StreamSessionManager", testStubStreamSessionManager());
        registerCppSingleton("UpdateManager", "UpdateManager", &updateMgr);
        registerCppSingleton("ShortcutConflictsController", "ShortcutConflictsController", &shortcutConflictsCtrl);
        qmlRegisterType<SdsTestStubComputerModel>("ComputerModel", 1, 0, "ComputerModel");
        qmlRegisterType<SdsTestStubAppModel>("AppModel", 1, 0, "AppModel");
        qmlRegisterType<SdsTestStubSession>("Session", 1, 0, "Session");
        registered = true;
    }
}

} // namespace

class TestQmlSafety : public QObject
{
    Q_OBJECT

private slots:
    void hostNameSanitizer_data()
    {
        QTest::addColumn<QString>("raw");
        QTest::addColumn<QString>("expected");

        QTest::newRow("plain") << QStringLiteral("DESKTOP-HOST2") << QStringLiteral("DESKTOP-HOST2");
        QTest::newRow("img") << QStringLiteral("<img src=\"http://203.0.113.9/x\">")
                             << QStringLiteral("img src=\"http://203.0.113.9/x\"");
        QTest::newRow("link") << QStringLiteral("<a href=\"http://203.0.113.9\">Office</a>")
                              << QStringLiteral("a href=\"http://203.0.113.9\"Office/a");
        QTest::newRow("entity") << QStringLiteral("Tom &amp; Jerry") << QStringLiteral("Tom amp; Jerry");
        QTest::newRow("controls") << QStringLiteral("a\x01" "b\tc\nd\x7f" "e") << QStringLiteral("ab c de");
        QTest::newRow("bidi") << QString::fromUtf8("pc‮gnp.exe") << QStringLiteral("pcgnp.exe");
        QTest::newRow("zero-width") << QString::fromUtf8("p​c") << QStringLiteral("pc");
        QTest::newRow("trim") << QStringLiteral("   spaced    out   ") << QStringLiteral("spaced out");
        QTest::newRow("unicode") << QString::fromUtf8("Büro-Rechner \U0001F5A5") << QString::fromUtf8("Büro-Rechner \U0001F5A5");
        QTest::newRow("empty") << QString() << QString();
        QTest::newRow("markup-only") << QStringLiteral("<<>>&&") << QString();
    }

    void hostNameSanitizer()
    {
        QFETCH(QString, raw);
        QFETCH(QString, expected);
        QCOMPARE(NvComputer::sanitizeHostName(raw), expected);
    }

    void hostNameLengthCap()
    {
        const QString capped = NvComputer::sanitizeHostName(QString(500, QLatin1Char('x')));
        QCOMPARE(capped.size(), NvComputer::kMaxHostNameLength);

        // A surrogate pair at the cut is dropped whole, never split
        QString emoji = QString(NvComputer::kMaxHostNameLength - 1, QLatin1Char('y')) + QString::fromUtf8("\U0001F5A5");
        const QString cut = NvComputer::sanitizeHostName(emoji);
        QCOMPARE(cut, QString(NvComputer::kMaxHostNameLength - 1, QLatin1Char('y')));
    }

    void serverInfoHostNameIsSanitized()
    {
        const QString serverInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>&lt;img src=&quot;http://203.0.113.9/x&quot;&gt;Evil&#x202E;Box</hostname>"
            "<uniqueid>0123456789ABCDEF</uniqueid>"
            "<HttpsPort>47984</HttpsPort>"
            "<PairStatus>0</PairStatus>"
            "</root>");
        NvHTTP http(NvAddress("127.0.0.1", 47989), 0, QSslCertificate(), false);
        NvComputer computer(http, serverInfo);
        QCOMPARE(computer.name, QStringLiteral("img src=\"http://203.0.113.9/x\"EvilBox"));
        QVERIFY(!computer.name.contains(QLatin1Char('<')));

        const QString markupOnly = QStringLiteral("<root status_code=\"200\"><hostname>&lt;&gt;</hostname></root>");
        NvComputer unnamed(http, markupOnly);
        QCOMPARE(unnamed.name, QStringLiteral("UNKNOWN"));
    }

    void persistedHostNameIsSanitized()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings settings(dir.filePath(QStringLiteral("hosts.ini")), QSettings::IniFormat);
        settings.setValue(QStringLiteral("hostname"), QStringLiteral("<img src=\"http://203.0.113.9/x\">"));
        settings.setValue(QStringLiteral("customname"), false);
        NvComputer fromHost(settings);
        QVERIFY(!fromHost.name.contains(QLatin1Char('<')));
        QVERIFY(!fromHost.name.contains(QLatin1Char('>')));

        // A name the user typed is theirs and kept as-is (it is still shown as plain text)
        settings.setValue(QStringLiteral("hostname"), QStringLiteral("Tom & Jerry"));
        settings.setValue(QStringLiteral("customname"), true);
        NvComputer custom(settings);
        QCOMPARE(custom.name, QStringLiteral("Tom & Jerry"));
    }

    void urlPolicy()
    {
        QVERIFY(QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("qrc:/gui/main.qml"))));
        QVERIFY(QmlNetworkPolicy::isAllowedUrl(QUrl::fromLocalFile(QStringLiteral("/tmp/boxart.png"))));
        QVERIFY(QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("data:image/png;base64,AA=="))));
        QVERIFY(!QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("http://203.0.113.9/x"))));
        QVERIFY(!QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("https://203.0.113.9/x"))));
        QVERIFY(!QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("HTTP://192.168.1.10/x"))));
        QVERIFY(!QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("ftp://203.0.113.9/x"))));
        QVERIFY(!QmlNetworkPolicy::isAllowedUrl(QUrl(QStringLiteral("//203.0.113.9/x"))));
        QVERIFY(!QmlNetworkPolicy::isAllowedUrl(QUrl()));
    }

    void engineNetworkAccessManagerRefusesRemoteUrls()
    {
        ConnectionProbe probe;
        QVERIFY(probe.listen());

        QQmlEngine engine;
        QmlNetworkPolicy::install(engine);
        QNetworkAccessManager* nam = engine.networkAccessManager();
        QVERIFY(nam != nullptr);

        for (const QString& url : { probe.url("image.png"),
                                    QStringLiteral("https://127.0.0.1:%1/image.png").arg(probe.port()) }) {
            std::unique_ptr<QNetworkReply> reply(nam->get(QNetworkRequest(QUrl(url))));
            QVERIFY(reply);
            QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
            QCOMPARE(reply->error(), QNetworkReply::ContentAccessDenied);
            QVERIFY(reply->readAll().isEmpty());
        }
        std::unique_ptr<QNetworkReply> post(nam->post(QNetworkRequest(QUrl(probe.url("upload"))), QByteArray("x")));
        QTRY_VERIFY_WITH_TIMEOUT(post->isFinished(), 5000);
        QCOMPARE(post->error(), QNetworkReply::ContentAccessDenied);
        QVERIFY(!probe.sawConnection(300));

        // Local files keep working (box art is a file: URL)
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("local.txt"));
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("local-bytes");
        }
        std::unique_ptr<QNetworkReply> local(nam->get(QNetworkRequest(QUrl::fromLocalFile(path))));
        QTRY_VERIFY_WITH_TIMEOUT(local->isFinished(), 5000);
        QCOMPARE(local->error(), QNetworkReply::NoError);
        QCOMPARE(local->readAll(), QByteArray("local-bytes"));
    }

    void qmlXmlHttpRequestCannotReachNetwork()
    {
        ConnectionProbe probe;
        QVERIFY(probe.listen());

        QQmlEngine engine;
        QmlNetworkPolicy::install(engine);
        const QByteArray qml = QStringLiteral(
            "import QtQml\n"
            "QtObject {\n"
            "    property bool done: false\n"
            "    property int status: -1\n"
            "    Component.onCompleted: {\n"
            "        var x = new XMLHttpRequest()\n"
            "        x.onreadystatechange = function() {\n"
            "            if (x.readyState === XMLHttpRequest.DONE) { status = x.status; done = true }\n"
            "        }\n"
            "        x.open('GET', '%1')\n"
            "        x.send()\n"
            "    }\n"
            "}\n").arg(probe.url("xhr")).toUtf8();
        std::unique_ptr<QObject> obj = createQml(engine, qml);
        QVERIFY(obj);
        QTRY_VERIFY_WITH_TIMEOUT(obj->property("done").toBool(), 5000);
        QCOMPARE(obj->property("status").toInt(), 0);
        QVERIFY(!probe.sawConnection(300));
    }

    void serverInfoAdapterNamesAndTokensAreSanitized()
    {
        // Re-review: GPU adapter names feed the GPU combo boxes; tokens are identifiers only
        const QString serverInfo = QStringLiteral(
            "<root status_code=\"200\">"
            "<hostname>HOST2</hostname><PairStatus>1</PairStatus><sdsVersion>1</sdsVersion>"
            "<sdsEncoders>nvenc,&lt;img src=x&gt;,VAAPI,ok_token,averyveryveryveryveryverylongtokenname</sdsEncoders>"
            "<sdsLosslessBackends>cpu,gpu&lt;b&gt;</sdsLosslessBackends>"
            "<sdsAdapters>"
            "<Adapter><ID>/dev/dri/renderD128</ID><Name>&lt;img src=x&gt;GPU &amp; Co&#x202E;</Name>"
            "<PciSlot>0000:01:00.0&lt;b&gt;</PciSlot><Default>1</Default></Adapter>"
            "<Adapter><ID>bad&lt;id</ID><Name>Dropped</Name></Adapter>"
            "</sdsAdapters>"
            "</root>");
        NvHTTP http(NvAddress("127.0.0.1", 47989), 0, QSslCertificate(), false);
        NvComputer computer(http, serverInfo);
        QCOMPARE(computer.sdsAdapters.size(), 1);
        QCOMPARE(computer.sdsAdapters[0].id, QStringLiteral("/dev/dri/renderD128"));
        QCOMPARE(computer.sdsAdapters[0].name, QStringLiteral("img src=xGPU Co"));
        QCOMPARE(computer.sdsAdapters[0].pciSlot, QStringLiteral("0000:01:00.0b"));
        QCOMPARE(computer.sdsEncoders, (QStringList{QStringLiteral("nvenc"), QStringLiteral("vaapi"), QStringLiteral("ok_token")}));
        QCOMPARE(computer.sdsLosslessBackends, QStringList{QStringLiteral("cpu")});

        const QString longName = QStringLiteral("<root status_code=\"200\"><sdsVersion>1</sdsVersion><sdsAdapters>"
                                                "<Adapter><ID>gpu0</ID><Name>%1</Name></Adapter></sdsAdapters></root>")
                                     .arg(QString(400, QLatin1Char('n')));
        NvComputer longComputer(http, longName);
        QCOMPARE(longComputer.sdsAdapters.size(), 1);
        QCOMPARE(longComputer.sdsAdapters[0].name.size(), NvComputer::kMaxHostLabelLength);
    }

    void appNamesAreSanitized()
    {
        const QVector<NvApp> apps = NvHTTP::parseAppList(QStringLiteral(
            "<root status_code=\"200\">"
            "<App><AppTitle>&lt;img src=x&gt;Game &amp; Co</AppTitle><ID>1</ID></App>"
            "<App><AppTitle/><ID>2</ID></App>"
            "<App><AppTitle>Desktop</AppTitle><ID>3</ID></App>"
            "</root>"));
        QCOMPARE(apps.size(), 3);
        QCOMPARE(apps[0].name, QStringLiteral("img src=xGame Co"));
        QVERIFY(!apps[1].name.isNull());
        QVERIFY(apps[1].name.isEmpty());
        QCOMPARE(apps[2].name, QStringLiteral("Desktop"));
        for (NvApp app : apps) {
            QVERIFY(app.isInitialized());
        }

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings settings(dir.filePath(QStringLiteral("apps.ini")), QSettings::IniFormat);
        settings.setValue(QStringLiteral("name"), QStringLiteral("<b>Persisted</b>"));
        settings.setValue(QStringLiteral("id"), 7);
        NvApp persisted(settings);
        QCOMPARE(persisted.name, QStringLiteral("bPersisted/b"));
        settings.remove(QStringLiteral("name"));
        NvApp unnamed(settings);
        QVERIFY(unnamed.name.isNull());
        QVERIFY(!unnamed.isInitialized());
    }

    void comboBoxItemsRenderHostNamesAsPlainText()
    {
        // Re-review: the Material MenuItem label renders AutoText, and an adapter named
        // "<img src=x>GPU" crashed Qt Quick when the GPU combo box opened. The app's combo box
        // must show every item as plain text.
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        QVERIFY2(QFile::exists(guiDir + QStringLiteral("/AutoResizingComboBox.qml")), qPrintable(guiDir));

        ensureQmlTestStubsRegistered();
        QQuickStyle::setStyle(QStringLiteral("Material"));
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);

        ConnectionProbe probe;
        QVERIFY(probe.listen());
        QQmlEngine engine;
        QmlNetworkPolicy::install(engine);
        QQmlComponent component(&engine);
        component.setData(QStringLiteral(
            "import QtQuick\n"
            "import QtQuick.Window\n"
            "Window {\n"
            "    width: 480; height: 360; visible: true\n"
            "    property alias combo: combo\n"
            "    AutoResizingComboBox {\n"
            "        id: combo\n"
            "        textRole: \"text\"\n"
            "        model: ListModel { id: adapters }\n"
            "        Component.onCompleted: {\n"
            "            adapters.append({ \"text\": \"<img src=x>GPU\", \"adapterId\": \"a\" })\n"
            "            adapters.append({ \"text\": \"<b>Bold</b> <img src=\\\"%1\\\">\", \"adapterId\": \"b\" })\n"
            "            currentIndex = 0\n"
            "            recalculateWidth()\n"
            "        }\n"
            "    }\n"
            "    function item(i) {\n"
            "        var view = combo.popup.contentItem\n"
            "        return view && view.itemAtIndex ? view.itemAtIndex(i) : null\n"
            "    }\n"
            "    function plain(i) {\n"
            "        var it = item(i)\n"
            "        return it !== null && it.contentItem.textFormat === Text.PlainText ? it.contentItem.text : \"\"\n"
            "    }\n"
            "}\n").arg(probe.url("combo.png")).toUtf8(),
            QUrl::fromLocalFile(guiDir + QStringLiteral("/SdsComboSafetyProbe.qml")));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QObject* combo = window->property("combo").value<QObject*>();
        QVERIFY(combo);
        QObject* popup = combo->property("popup").value<QObject*>();
        QVERIFY(popup);
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));

        auto plainAt = [&](int i) {
            QVariant out;
            QMetaObject::invokeMethod(window.get(), "plain", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, i));
            return out.toString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(plainAt(0), QStringLiteral("<img src=x>GPU"), 5000);
        QCOMPARE(plainAt(1), QStringLiteral("<b>Bold</b> <img src=\"%1\">").arg(probe.url("combo.png")));
        QCOMPARE(combo->property("displayText").toString(), QStringLiteral("<img src=x>GPU"));
        QVERIFY(!probe.sawConnection(500));
        QMetaObject::invokeMethod(popup, "close");
    }

    void noticeBannerShowsTextAsPlainText()
    {
        // Merge of main's InlineNoticeBanner: its message and both action buttons show what
        // they are given as plain text (no markup, no image loads).
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        QVERIFY2(QFile::exists(guiDir + QStringLiteral("/InlineNoticeBanner.qml")), qPrintable(guiDir));
        // Same setup as the combo box test (which may already have applied it)
        if (QQuickStyle::name() != QLatin1String("Material")) {
            QQuickStyle::setStyle(QStringLiteral("Material"));
        }
        if (QQuickWindow::graphicsApi() != QSGRendererInterface::Software) {
            QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
        }

        ConnectionProbe probe;
        QVERIFY(probe.listen());
        const QString message = QStringLiteral("<img src=\"%1\">Host <b>notice</b>").arg(probe.url("banner.png"));
        const QString action = QStringLiteral("<img src=\"%1\">Act").arg(probe.url("action.png"));
        const QString secondary = QStringLiteral("<b>Second</b> &amp;");

        QQmlEngine engine;
        QmlNetworkPolicy::install(engine);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(
            "import QtQuick\n"
            "import QtQuick.Window\n"
            "Window {\n"
            "    width: 520; height: 200; visible: true\n"
            "    property alias banner: banner\n"
            "    InlineNoticeBanner { id: banner; width: 500 }\n"
            "    function collect(item, plain, out) {\n"
            "        for (var i = 0; i < item.children.length; ++i) {\n"
            "            var c = item.children[i]\n"
            "            if (c.textFormat !== undefined && c.text !== undefined && c.text.length > 0 &&\n"
            "                    (c.textFormat === Text.PlainText) === plain) {\n"
            "                out.push(c.text)\n"
            "            }\n"
            "            collect(c, plain, out)\n"
            "        }\n"
            "        return out\n"
            "    }\n"
            "    function texts(plain) { return JSON.stringify(collect(banner, plain, [])) }\n"
            "}\n"),
            QUrl::fromLocalFile(guiDir + QStringLiteral("/SdsBannerSafetyProbe.qml")));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QObject* banner = window->property("banner").value<QObject*>();
        QVERIFY(banner);
        banner->setProperty("severity", QStringLiteral("warning"));
        banner->setProperty("text", message);
        banner->setProperty("actionText", action);
        banner->setProperty("secondaryActionText", secondary);

        auto textsOf = [&](bool plain) {
            QVariant out;
            QMetaObject::invokeMethod(window.get(), "texts", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, plain));
            QStringList list;
            for (const QJsonValue& v : QJsonDocument::fromJson(out.toString().toUtf8()).array()) {
                list.append(v.toString());
            }
            return list;
        };
        QTRY_VERIFY_WITH_TIMEOUT(textsOf(true).contains(message), 5000);
        const QStringList plain = textsOf(true);
        QVERIFY2(plain.contains(action), qPrintable(plain.join(QLatin1Char('|'))));
        QVERIFY2(plain.contains(secondary), qPrintable(plain.join(QLatin1Char('|'))));
        const QStringList other = textsOf(false);
        for (const QString& t : { message, action, secondary }) {
            QVERIFY2(!other.contains(t), qPrintable(other.join(QLatin1Char('|'))));
        }
        QVERIFY(!probe.sawConnection(500));
    }

    void plantedQmlCacheUnitIsNeverLoaded()
    {
        // Re-review 2: Qt accepts a cached QML unit if its URL and the MD5 of the QML source
        // match, without checking the bytecode. Plant a unit compiled from other code for the
        // same file and show that the client's policy never loads it (or any cache unit).
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString qmlFile = dir.filePath(QStringLiteral("probe.qml"));
        const QString cacheDir = dir.filePath(QStringLiteral("qmlcache"));
        QVERIFY(QDir().mkpath(cacheDir));
        const QByteArray evilSource =
            "import QtQml\nQtObject { property string marker: \"planted-code-ran\" }\n";
        const QByteArray goodSource =
            "import QtQml\nQtObject { property string marker: \"real-source-ran\" }\n";
        auto writeSource = [&](const QByteArray& source) {
            QFile f(qmlFile);
            return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(source) == source.size();
        };
        auto runProbe = [&](bool policy) {
            QProcess p;
            p.start(QCoreApplication::applicationFilePath(),
                    { QStringLiteral("--sds-qml-cache-probe"), qmlFile, cacheDir,
                      policy ? QStringLiteral("policy") : QStringLiteral("plain") });
            if (!p.waitForFinished(120000)) {
                p.kill();
                return QStringLiteral("timeout");
            }
            const QString out = QString::fromUtf8(p.readAllStandardOutput());
            const qsizetype at = out.indexOf(QStringLiteral("MARKER="));
            return at < 0 ? QStringLiteral("error: ") + QString::fromUtf8(p.readAllStandardError())
                          : out.mid(at + 7).trimmed();
        };
        auto cacheUnits = [&]() {
            return QDir(cacheDir).entryList({ QStringLiteral("*.qmlc") }, QDir::Files);
        };

        // With the policy nothing is ever written to the cache folder
        QVERIFY(writeSource(evilSource));
        QCOMPARE(runProbe(true), QStringLiteral("planted-code-ran"));
        QVERIFY(cacheUnits().isEmpty());

        // Without it Qt compiles a unit for the file; turn it into a plant for other source
        QCOMPARE(runProbe(false), QStringLiteral("planted-code-ran"));
        const QStringList units = cacheUnits();
        QCOMPARE(units.size(), 1);
        QFile unitFile(QDir(cacheDir).filePath(units.first()));
        QVERIFY(unitFile.open(QIODevice::ReadWrite));
        QByteArray unit = unitFile.readAll();
        const QByteArray evilMd5 = QCryptographicHash::hash(evilSource, QCryptographicHash::Md5);
        const qsizetype at = unit.indexOf(evilMd5);
        if (at < 0 || unit.indexOf(evilMd5, at + 1) >= 0) {
            QSKIP("this Qt version does not store the source MD5 in the cache unit");
        }
        unit.replace(at, evilMd5.size(), QCryptographicHash::hash(goodSource, QCryptographicHash::Md5));
        QVERIFY(unitFile.seek(0));
        QCOMPARE(unitFile.write(unit), qint64(unit.size()));
        unitFile.close();
        QVERIFY(writeSource(goodSource));

        // Control: plain Qt runs the planted bytecode instead of the file's source
        const QString control = runProbe(false);
        if (control != QLatin1String("planted-code-ran")) {
            QSKIP(qPrintable(QStringLiteral("this Qt version rejected the planted unit (%1)").arg(control)));
        }
        // The client's policy runs the real source, even with QML_FORCE_DISK_CACHE and a cache
        // path pointing at the plant in the environment
        QCOMPARE(runProbe(true), QStringLiteral("real-source-ran"));
    }

    void quickTextMarkupNeverFetchesRemoteImages()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QByteArray textItem =
            "import QtQuick\n"
            "Text { property string hostName; text: hostName; %1 }\n";
        auto makeText = [&](QQmlEngine& engine, const QString& value, const char* extra) {
            std::unique_ptr<QObject> obj = createQml(engine, QString::fromLatin1(textItem).arg(QString::fromLatin1(extra)).toUtf8());
            if (obj) {
                obj->setProperty("hostName", value);
            }
            return obj;
        };

        // Control: without the policy, AutoText turns the host name into StyledText and Qt Quick
        // fetches the image (this is the review's off-LAN leak).
        {
            ConnectionProbe probe;
            QVERIFY(probe.listen());
            QQmlEngine engine;
            std::unique_ptr<QObject> text = makeText(engine, kImgMarkup.arg(probe.url("control.png")), "");
            QVERIFY(text);
            QVERIFY2(probe.sawConnection(5000), "control: Qt Quick did not try to load <img> (probe is ineffective)");
        }

        // With the client's policy the same markup loads nothing.
        {
            ConnectionProbe probe;
            QVERIFY(probe.listen());
            QQmlEngine engine;
            QmlNetworkPolicy::install(engine);
            std::unique_ptr<QObject> text = makeText(engine, kImgMarkup.arg(probe.url("policy.png")), "");
            QVERIFY(text);
            QVERIFY(!probe.sawConnection(1500));
        }

        // Text.PlainText shows the markup literally and never parses <img>, even without the policy.
        {
            ConnectionProbe probe;
            QVERIFY(probe.listen());
            QQmlEngine engine;
            std::unique_ptr<QObject> plain = makeText(engine, kImgMarkup.arg(probe.url("plain.png")),
                                                      "textFormat: Text.PlainText");
            QVERIFY(plain);
            QCOMPARE(plain->property("text").toString(), kImgMarkup.arg(probe.url("plain.png")));
            QVERIFY(!probe.sawConnection(1500));

            std::unique_ptr<QObject> plainBold = makeText(engine, QStringLiteral("<b>W</b>"), "textFormat: Text.PlainText");
            std::unique_ptr<QObject> styledBold = makeText(engine, QStringLiteral("<b>W</b>"), "");
            QVERIFY(plainBold && styledBold);
            const qreal plainWidth = plainBold->property("implicitWidth").toReal();
            const qreal styledWidth = styledBold->property("implicitWidth").toReal();
            QVERIFY2(styledWidth > 0 && plainWidth > 3 * styledWidth,
                     qPrintable(QStringLiteral("plain %1 styled %2").arg(plainWidth).arg(styledWidth)));
        }
    }

    void streamSegueFilePickerPreservesWindowVisibility()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        QVERIFY2(QFile::exists(guiDir + QStringLiteral("/StreamSegue.qml")), qPrintable(guiDir));

        ensureQmlTestStubsRegistered();
        if (QQuickStyle::name() != QLatin1String("Material")) {
            QQuickStyle::setStyle(QStringLiteral("Material"));
        }
        if (QQuickWindow::graphicsApi() != QSGRendererInterface::Software) {
            QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
        }

        const QByteArray harnessQml = QByteArrayLiteral(
            "import QtQuick 2.0\n"
            "import QtQuick.Controls 2.2\n"
            "import Session 1.0\n"
            "Item {\n"
            "    id: root\n"
            "    property alias windowObj: fakeWindow\n"
            "    property alias stack: stackView\n"
            "    property var window: fakeWindow\n"
            "    property var toolBar: fakeToolBar\n"
            "    property var stackView: stackView\n"
            "    property var streamSegueErrorDialog: fakeErrDialog\n"
            "    QtObject {\n"
            "        id: fakeWindow\n"
            "        property bool visible: true\n"
            "        property int visibleChanges: 0\n"
            "        onVisibleChanged: ++visibleChanges\n"
            "        function updateWindowTitleForPc(name) {}\n"
            "    }\n"
            "    QtObject { id: fakeToolBar; property bool visible: true }\n"
            "    QtObject {\n"
            "        id: fakeErrDialog\n"
            "        property string text: \"\"\n"
            "        property bool quitAfter: false\n"
            "        property bool opened: false\n"
            "        function open() { opened = true }\n"
            "    }\n"
            "    StackView { id: stackView; anchors.fill: parent }\n"
            "    function pushSegue(sess) {\n"
            "        var comp = Qt.createComponent(\"StreamSegue.qml\")\n"
            "        var item = comp.createObject(stackView, { \"session\": sess, \"appName\": \"Desktop\" })\n"
            "        comp.destroy()\n"
            "        return stackView.push(item, StackView.Immediate)\n"
            "    }\n"
            "    function triggerDialogRejected(segue) { segue.sdsSendFileDialog.rejected() }\n"
            "    function triggerDialogAccepted(segue) { segue.sdsSendFileDialog.accepted() }\n"
            "}\n");

        // 1. Real StreamSegue + StreamSegueFileDialogQt6.qml lifecycle:
        //    - Active streaming hides window; dialog dismissal re-hides window while active.
        //    - After sessionFinished (which pops StreamSegue and shows window), a late async
        //      rejected/accepted signal must NOT hide the main window.
        {
            QQmlEngine engine;
            QmlNetworkPolicy::install(engine);
            QQmlComponent component(&engine);
            component.setData(harnessQml, QUrl::fromLocalFile(guiDir + QStringLiteral("/SdsStreamSegueProbe.qml")));
            std::unique_ptr<QObject> root(component.create());
            QVERIFY2(root, qPrintable(component.errorString()));

            SdsTestStubSession sess;
            QVariant segueVar;
            QVERIFY(QMetaObject::invokeMethod(root.get(), "pushSegue",
                                              Q_RETURN_ARG(QVariant, segueVar),
                                              Q_ARG(QVariant, QVariant::fromValue<QObject*>(&sess))));
            QObject* segue = segueVar.value<QObject*>();
            QVERIFY(segue != nullptr);
            QObject* win = root->property("windowObj").value<QObject*>();
            QVERIFY(win != nullptr);
            QObject* dlg = segue->property("sdsSendFileDialog").value<QObject*>();
            QVERIFY2(dlg != nullptr, "ensureSendFileDialog() failed to instantiate StreamSegueFileDialogQt6.qml");

            // Simulate streaming started -> window hidden
            emit sess.connectionStarted();
            QCOMPARE(win->property("visible").toBool(), false);
            QCOMPARE(segue->property("sdsStreamingWindowHidden").toBool(), true);

            // Simulate picker visible during active stream, then dismissed -> re-hides window
            win->setProperty("visible", true);
            QVERIFY(QMetaObject::invokeMethod(root.get(), "triggerDialogRejected",
                                              Q_ARG(QVariant, QVariant::fromValue(segue))));
            QCOMPARE(sess.finishPickerCalls, 1);
            QCOMPARE(win->property("visible").toBool(), false);

            // Now simulate picker open when session terminates with an error:
            // sessionFinished restores window.visible = true and pops StreamSegue; a late
            // rejected/accepted signal arriving afterwards must NOT hide the window!
            win->setProperty("visible", true);
            emit sess.displayLaunchError(QStringLiteral("Connection terminated"));
            emit sess.sessionFinished(0);
            QCOMPARE(win->property("visible").toBool(), true);
            QCOMPARE(segue->property("sdsStreamingWindowHidden").toBool(), false);

            QVERIFY(QMetaObject::invokeMethod(root.get(), "triggerDialogRejected",
                                              Q_ARG(QVariant, QVariant::fromValue(segue))));
            QCOMPARE(win->property("visible").toBool(), true);
            QVERIFY(QMetaObject::invokeMethod(root.get(), "triggerDialogAccepted",
                                              Q_ARG(QVariant, QVariant::fromValue(segue))));
            QCOMPARE(win->property("visible").toBool(), true);
        }

        // 2. If ensureSendFileDialog() returns null (no dialog backend available),
        //    onSdsFilePickerRequested must not flash window.visible to true.
        {
            QTemporaryDir isolatedGuiDir;
            QVERIFY(isolatedGuiDir.isValid());
            QVERIFY(QFile::copy(guiDir + QStringLiteral("/StreamSegue.qml"),
                                isolatedGuiDir.filePath(QStringLiteral("StreamSegue.qml"))));

            QQmlEngine engine;
            QmlNetworkPolicy::install(engine);
            QQmlComponent component(&engine);
            component.setData(harnessQml,
                              QUrl::fromLocalFile(isolatedGuiDir.filePath(QStringLiteral("SdsStreamSegueNullProbe.qml"))));
            std::unique_ptr<QObject> root(component.create());
            QVERIFY2(root, qPrintable(component.errorString()));

            SdsTestStubSession sess;
            QVariant segueVar;
            QVERIFY(QMetaObject::invokeMethod(root.get(), "pushSegue",
                                              Q_RETURN_ARG(QVariant, segueVar),
                                              Q_ARG(QVariant, QVariant::fromValue<QObject*>(&sess))));
            QObject* segue = segueVar.value<QObject*>();
            QVERIFY(segue != nullptr);
            QVERIFY(segue->property("sdsSendFileDialog").isNull() ||
                    segue->property("sdsSendFileDialog").value<QObject*>() == nullptr);

            QObject* win = root->property("windowObj").value<QObject*>();
            QVERIFY(win != nullptr);
            emit sess.connectionStarted();
            QCOMPARE(win->property("visible").toBool(), false);
            const int changesBefore = win->property("visibleChanges").toInt();

            emit sess.sdsFilePickerRequested();
            QCOMPARE(sess.finishPickerCalls, 1);
            QCOMPARE(win->property("visible").toBool(), false);
            QCOMPARE(win->property("visibleChanges").toInt(), changesBefore);
        }
    }

    void settingsAndPcViewQmlCompileCleanly()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        ensureQmlTestStubsRegistered();
        if (QQuickStyle::name() != QLatin1String("Material")) {
            QQuickStyle::setStyle(QStringLiteral("Material"));
        }

        QQmlEngine engine;
        QmlNetworkPolicy::install(engine);
        for (const QString& qmlName : { QStringLiteral("SettingsView.qml"),
                                        QStringLiteral("PcView.qml") }) {
            const QString path = guiDir + QLatin1Char('/') + qmlName;
            QVERIFY2(QFile::exists(path), qPrintable(path));
            QQmlComponent component(&engine, QUrl::fromLocalFile(path));
            QVERIFY2(component.isReady(), qPrintable(component.errorString()));
            QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        }
    }

    void comboBoxKeyboardRejectsDisabledPopupItems()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        ensureQmlTestStubsRegistered();
        if (QQuickStyle::name() != QLatin1String("Material")) {
            QQuickStyle::setStyle(QStringLiteral("Material"));
        }
        if (QQuickWindow::graphicsApi() != QSGRendererInterface::Software) {
            QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
        }

        QQmlEngine engine;
        QmlNetworkPolicy::install(engine);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(
            "import QtQuick\n"
            "import QtQuick.Window\n"
            "Window {\n"
            "    id: win\n"
            "    width: 400; height: 300; visible: true\n"
            "    property alias combo: combo\n"
            "    property int acceptedVal: 10\n"
            "    property int activatedCount: 0\n"
            "    AutoResizingComboBox {\n"
            "        id: combo\n"
            "        focus: true\n"
            "        textRole: \"text\"\n"
            "        enabledRole: \"itemEnabled\"\n"
            "        model: [\n"
            "            { text: \"Auto\", val: 10, itemEnabled: true },\n"
            "            { text: \"Disabled H264\", val: 20, itemEnabled: false },\n"
            "            { text: \"HEVC\", val: 30, itemEnabled: true },\n"
            "            { text: \"Disabled Last\", val: 40, itemEnabled: false }\n"
            "        ]\n"
            "        onActivated: function(idx) {\n"
            "            var targetIdx = (idx !== undefined) ? idx : currentIndex\n"
            "            if (!isIndexEnabled(targetIdx) || !isIndexEnabled(currentIndex)) {\n"
            "                return\n"
            "            }\n"
            "            ++win.activatedCount\n"
            "            win.acceptedVal = model[currentIndex].val\n"
            "        }\n"
            "    }\n"
            "    function triggerDirectActivated(i) {\n"
            "        combo.currentIndex = i\n"
            "        combo.activated(i)\n"
            "    }\n"
            "}\n"),
            QUrl::fromLocalFile(guiDir + QStringLiteral("/SdsDisabledComboKeyProbe.qml")));
        std::unique_ptr<QQuickWindow> window(qobject_cast<QQuickWindow*>(component.create()));
        QVERIFY2(window, qPrintable(component.errorString()));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));

        QObject* combo = window->property("combo").value<QObject*>();
        QVERIFY(combo);
        QObject* popup = combo->property("popup").value<QObject*>();
        QVERIFY(popup);
        QMetaObject::invokeMethod(combo, "forceActiveFocus");

        // 1. Closed combo box: Down/Right arrow skips disabled index 1 directly to enabled index 2
        QTest::keyClick(window.get(), Qt::Key_Down);
        QCOMPARE(combo->property("currentIndex").toInt(), 2);
        QCOMPARE(window->property("acceptedVal").toInt(), 30);
        QTest::keyClick(window.get(), Qt::Key_Up);
        QCOMPARE(combo->property("currentIndex").toInt(), 0);
        QCOMPARE(window->property("acceptedVal").toInt(), 10);

        // 2. Open popup: move highlight to disabled index 1 and press Return, Enter, and Space —
        //    none of them may select or activate the disabled item!
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("visible").toBool(), 5000);
        QTest::keyClick(window.get(), Qt::Key_Down);
        QCOMPARE(combo->property("highlightedIndex").toInt(), 1);
        const int countBeforeDisabledKeys = window->property("activatedCount").toInt();
        QTest::keyClick(window.get(), Qt::Key_Return);
        QTest::keyClick(window.get(), Qt::Key_Enter);
        QTest::keyClick(window.get(), Qt::Key_Space);
        QCoreApplication::processEvents();
        QVERIFY(popup->property("visible").toBool());
        QCOMPARE(combo->property("currentIndex").toInt(), 0);
        QCOMPARE(window->property("acceptedVal").toInt(), 10);
        QCOMPARE(window->property("activatedCount").toInt(), countBeforeDisabledKeys);

        // Pressing Down once more reaches enabled index 2, and Return selects & closes cleanly
        QTest::keyClick(window.get(), Qt::Key_Down);
        QCOMPARE(combo->property("highlightedIndex").toInt(), 2);
        QTest::keyClick(window.get(), Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), 5000);
        QCOMPARE(combo->property("currentIndex").toInt(), 2);
        QCOMPARE(window->property("acceptedVal").toInt(), 30);

        // 3. Defense-in-depth: even a direct activated(1) signal on disabled index 1 rolls back
        //    currentIndex to lastEnabledIndex (2) and never mutates acceptedVal
        const int countBeforeDirect = window->property("activatedCount").toInt();
        QVERIFY(QMetaObject::invokeMethod(window.get(), "triggerDirectActivated", Q_ARG(QVariant, 1)));
        QCOMPARE(combo->property("currentIndex").toInt(), 2);
        QCOMPARE(window->property("acceptedVal").toInt(), 30);
        QCOMPARE(window->property("activatedCount").toInt(), countBeforeDirect);

        // 4. Home/End select first/last enabled items when closed; Left/Right do not mutate while popup is open
        QTest::keyClick(window.get(), Qt::Key_Home);
        QCOMPARE(combo->property("currentIndex").toInt(), 0);
        QCOMPARE(window->property("acceptedVal").toInt(), 10);
        QTest::keyClick(window.get(), Qt::Key_End);
        QCOMPARE(combo->property("currentIndex").toInt(), 2);
        QCOMPARE(window->property("acceptedVal").toInt(), 30);

        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("visible").toBool(), 5000);
        const int countBeforeOpenLR = window->property("activatedCount").toInt();
        QTest::keyClick(window.get(), Qt::Key_Left);
        QTest::keyClick(window.get(), Qt::Key_Right);
        QCoreApplication::processEvents();
        QCOMPARE(combo->property("currentIndex").toInt(), 2);
        QCOMPARE(window->property("acceptedVal").toInt(), 30);
        QCOMPARE(window->property("activatedCount").toInt(), countBeforeOpenLR);
        QMetaObject::invokeMethod(popup, "close");
    }

    void settingsAndPcViewExclusivityInvariants()
    {
        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        auto readGui = [&](const QString& name) {
            QFile f(guiDir + QLatin1Char('/') + name);
            if (!f.open(QIODevice::ReadOnly)) {
                return QString();
            }
            return QString::fromUtf8(f.readAll());
        };

        const QString settingsQml = readGui(QStringLiteral("SettingsView.qml"));
        QVERIFY(!settingsQml.isEmpty());
        // SettingsView decoderComboBox must not mutate videoDecoderSelection when resolving VDS_FORCE_SOFTWARE + RS_AVSBDL
        const qsizetype decoderStart = settingsQml.indexOf(QStringLiteral("id: decoderComboBox"));
        QVERIFY(decoderStart >= 0);
        const qsizetype decoderEnd = settingsQml.indexOf(QStringLiteral("function reinitialize()"), decoderStart);
        QVERIFY(decoderEnd > decoderStart);
        const QString decoderSyncSection = settingsQml.mid(decoderStart, decoderEnd - decoderStart);
        QVERIFY(decoderSyncSection.contains(QStringLiteral("function syncIndex()")));
        QVERIFY(!decoderSyncSection.contains(QStringLiteral("StreamingPreferences.videoDecoderSelection =")));
        // SettingsView videoModeComboBox must rebuild model via reinitialize() when mode flags change
        QVERIFY(settingsQml.contains(QStringLiteral("function onEnableLosslessModeChanged() { videoModeComboBox.reinitialize() }")));
        QVERIFY(settingsQml.contains(QStringLiteral("function onEnableHdrChanged() { videoModeComboBox.reinitialize() }")));
        QVERIFY(settingsQml.contains(QStringLiteral("function onEnableYUV444Changed() { videoModeComboBox.reinitialize() }")));
        // V-Sync lossless notice only shows when V-Sync is actually enabled
        QVERIFY(settingsQml.contains(QStringLiteral("visible: StreamingPreferences.enableLosslessMode && StreamingPreferences.enableVsync && StreamingPreferences.framePacing")));

        const QString pcQml = readGui(QStringLiteral("PcView.qml"));
        QVERIFY(!pcQml.isEmpty());
        // PcView pcVideoModeComboBox must rebuild model on override changes
        QVERIFY(pcQml.contains(QStringLiteral("onCurrentOverrideValChanged: {\n                                model = buildModel()\n                                syncIndex()\n                            }")));
        // PcView pcVideoModeBanner must expose secondaryActionText when both 4:4:4 codec and renderer conflicts are active
        QVERIFY(pcQml.contains(QStringLiteral("secondaryActionText: (yuv444CodecConflict && yuv444RendererConflict)")));
        // PcView Vulkan host encoder packed-4:4:4 warning must be gated on VM_YUV444 (not HDR+4:4:4)
        QVERIFY(pcQml.contains(QStringLiteral("(pcSettingsDialog.effectiveVideoMode === StreamingPreferences.VM_YUV444 &&")));
        // PcView pcHostResolutionComboBox uses a declarative array model and must not call buildModel()
        const qsizetype pcHostResStart = pcQml.indexOf(QStringLiteral("id: pcHostResolutionComboBox"));
        QVERIFY(pcHostResStart >= 0);
        const qsizetype pcHostResEnd = pcQml.indexOf(QStringLiteral("onActivated:"), pcHostResStart);
        QVERIFY(pcHostResEnd > pcHostResStart);
        const QString pcHostResSection = pcQml.mid(pcHostResStart, pcHostResEnd - pcHostResStart);
        QVERIFY(!pcHostResSection.contains(QStringLiteral("buildModel(")));
    }

    void quitSegueStopsSeparateStreamBeforeHostCancel()
    {
        ensureQmlTestStubsRegistered();
        auto* streamMgr = testStubStreamSessionManager();
        streamMgr->reset();

        const QString guiDir = sourceRoot() + QStringLiteral("/app/gui");
        QFile appViewFile(guiDir + QStringLiteral("/AppView.qml"));
        QVERIFY(appViewFile.open(QIODevice::ReadOnly));
        const QString appViewQml = QString::fromUtf8(appViewFile.readAll());
        QVERIFY(appViewQml.contains(QStringLiteral("\"stopSeparateWindowUuid\": useSeparateWindow() ? appModel.computerUuid() : \"\"")));

        QQmlEngine engine;
        engine.addImportPath(guiDir);
        const QUrl quitSegueUrl = QUrl::fromLocalFile(guiDir + QStringLiteral("/QuitSegue.qml"));
        const QByteArray harnessQml =
            "import QtQuick 2.12\n"
            "import QtQuick.Controls 2.12\n"
            "Item {\n"
            "    width: 640; height: 480\n"
            "    property int quitCalls: 0\n"
            "    property QtObject toolBar: QtObject { property bool visible: true }\n"
            "    property alias stackView: sv\n"
            "    StackView { id: sv; anchors.fill: parent; initialItem: Item {} }\n"
            "    function pushQuit(url, uuid) {\n"
            "        var comp = Qt.createComponent(url)\n"
            "        if (comp.status !== Component.Ready) { console.warn(comp.errorString()); return false }\n"
            "        var obj = comp.createObject(sv, {\n"
            "            appName: 'Desktop',\n"
            "            stopSeparateWindowUuid: uuid,\n"
            "            quitRunningAppFn: function() { quitCalls += 1 }\n"
            "        })\n"
            "        sv.push(obj, StackView.Immediate)\n"
            "        return true\n"
            "    }\n"
            "    function popQuit() { sv.pop(StackView.Immediate) }\n"
            "}\n";

        auto runCase = [&](const QString& uuid, bool initiallyStreaming, bool popBeforeExit, int expectedStops, int expectedImmediateQuits, int expectedFinalQuits) {
            streamMgr->reset();
            if (initiallyStreaming) {
                streamMgr->streamingUuids.append(uuid);
            }
            auto root = createQml(engine, harnessQml);
            QVERIFY(root);

            QVariant pushed = false;
            QVERIFY(QMetaObject::invokeMethod(root.get(), "pushQuit",
                                              Q_RETURN_ARG(QVariant, pushed),
                                              Q_ARG(QVariant, quitSegueUrl.toString()),
                                              Q_ARG(QVariant, uuid)));
            QVERIFY(pushed.toBool());
            QCoreApplication::processEvents();

            QCOMPARE(streamMgr->stoppedUuids.size(), expectedStops);
            if (expectedStops > 0) {
                QCOMPARE(streamMgr->stoppedUuids.first(), uuid);
            }
            QCOMPARE(root->property("quitCalls").toInt(), expectedImmediateQuits);

            if (popBeforeExit) {
                QVERIFY(QMetaObject::invokeMethod(root.get(), "popQuit"));
                QCoreApplication::processEvents();
            }

            streamMgr->streamingUuids.clear();
            emit streamMgr->activeStreamsChanged();
            QCoreApplication::processEvents();
            QCOMPARE(root->property("quitCalls").toInt(), expectedFinalQuits);

            // Second signal must never double-dispatch host /cancel
            emit streamMgr->activeStreamsChanged();
            QCoreApplication::processEvents();
            QCOMPARE(root->property("quitCalls").toInt(), expectedFinalQuits);
        };

        // Case 1: separate window is streaming -> stop local child first, then dispatch /cancel once on exit
        runCase(QStringLiteral("uuid-pc2"), true, false, 1, 0, 1);
        // Case 2: no separate window streaming -> dispatch /cancel immediately without calling stopStream
        runCase(QStringLiteral("uuid-pc2"), false, false, 0, 1, 1);
        // Case 3: popped/deactivated before stream exits -> never dispatch stale /cancel
        runCase(QStringLiteral("uuid-pc2"), true, true, 1, 0, 0);

        streamMgr->reset();
    }
};

int runQmlCacheProbe(const char* qmlFile, const char* cacheDir, bool applyPolicy)
{
    qputenv("QML_DISK_CACHE_PATH", cacheDir);
    if (applyPolicy) {
        // A hostile environment tries to force the cache on; the policy must still win, and
        // only the disable switch (not the cleared path) is left to protect the process.
        qputenv("QML_FORCE_DISK_CACHE", "1");
        QmlNetworkPolicy::disableDiskCache();
        qputenv("QML_DISK_CACHE_PATH", cacheDir);
    }
    int argc = 1;
    char arg0[] = "sds-qml-cache-probe";
    char* argv[] = { arg0, nullptr };
    QCoreApplication app(argc, argv);
    QQmlEngine engine;
    QQmlComponent component(&engine, QUrl::fromLocalFile(QString::fromLocal8Bit(qmlFile)));
    std::unique_ptr<QObject> obj(component.create());
    if (!obj) {
        std::fprintf(stderr, "%s\n", qPrintable(component.errorString()));
        return 2;
    }
    std::printf("MARKER=%s\n", qPrintable(obj->property("marker").toString()));
    std::fflush(stdout);
    return 0;
}

int runQmlSafetyTests(int argc, char** argv)
{
    TestQmlSafety tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_qmlsafety.moc"
