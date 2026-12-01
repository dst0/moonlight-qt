// Host-controlled strings in the UI (security review finding 4): host names are sanitized at
// ingestion, and the QML engine can never load remote content, even from markup.

#include <QtTest>

#include <QGuiApplication>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <memory>

#include "backend/nvaddress.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"
#include "gui/qmlnetworkpolicy.h"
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
};

int runQmlSafetyTests(int argc, char** argv)
{
    TestQmlSafety tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_qmlsafety.moc"
