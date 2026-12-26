#include "backend/updatemanager.h"
#include "gui/qmlnetworkpolicy.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSet>
#include <QSGRendererInterface>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

namespace {

bool createSyntheticWorkspace(const QDir& root)
{
    if (!root.mkpath(QStringLiteral("sunshine")) ||
        !root.mkpath(QStringLiteral("moonlight-qt")) ||
        !root.mkpath(QStringLiteral("installer"))) {
        return false;
    }
    auto writeFile = [&root](const QString& rel, const QByteArray& data) {
        QFile f(root.filePath(rel));
        if (!f.open(QIODevice::WriteOnly)) {
            return false;
        }
        const qint64 n = f.write(data);
        f.close();
        return n == data.size();
    };
    return writeFile(QStringLiteral("sunshine/CMakeLists.txt"), "project(Sunshine)\n") &&
           writeFile(QStringLiteral("moonlight-qt/moonlight-qt.pro"), "TEMPLATE = subdirs\n") &&
           writeFile(QStringLiteral("FORKS.md"), "forks\n") &&
           writeFile(QStringLiteral("installer/Cargo.toml"), "[package]\nname = \"sds-installer\"\n");
}

QString testSourceRoot()
{
    const QString root = qEnvironmentVariable("SDS_SOURCE_ROOT");
    if (!root.isEmpty()) {
        return root;
    }
    const QString source = QFINDTESTDATA("tst_updatemanager.cpp");
    return source.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(source).absolutePath() + QStringLiteral("/../.."));
}

class MockComputerManager : public QObject
{
    Q_OBJECT
public:
    QVariantList hosts;

    Q_INVOKABLE QVariantList sdsFleetHosts() const
    {
        return hosts;
    }

signals:
    void computerStateChanged();
};

UpdateManager& sharedQmlUpdateManager()
{
    static UpdateManager s_Mgr;
    static bool s_Registered = false;
    if (!s_Registered) {
        qmlRegisterSingletonInstance("UpdateManager", 1, 0, "UpdateManager", &s_Mgr);
        s_Registered = true;
    }
    return s_Mgr;
}

std::unique_ptr<QObject> createFleetDialogWindow(QQmlEngine& engine, const QString& guiDir)
{
    QQmlComponent component(&engine);
    component.setData(QByteArrayLiteral(
        "import QtQuick 2.9\n"
        "import QtQuick.Window 2.2\n"
        "Window {\n"
        "    id: window\n"
        "    width: 960; height: 800; visible: true\n"
        "    property Item stackView: Item {}\n"
        "    readonly property QtObject theme: QtObject {\n"
        "        readonly property bool isDark: false\n"
        "        readonly property color bgSurface: \"#ffffff\"\n"
        "        readonly property color warningText: \"#9a6700\"\n"
        "        readonly property color textSecondary: \"#59636e\"\n"
        "        readonly property color infoText: \"#0550ae\"\n"
        "    }\n"
        "    property alias fleetDialog: dlg\n"
        "    FleetUpdateDialog { id: dlg }\n"
        "}\n"),
        QUrl::fromLocalFile(guiDir + QStringLiteral("/SdsFleetUpdateDialogProbe.qml")));
    if (component.isError()) {
        qWarning() << "QML errors:" << component.errorString();
        return nullptr;
    }
    return std::unique_ptr<QObject>(component.create());
}

QQmlEngine& sharedQmlEngine()
{
    static QQmlEngine s_Engine;
    static bool s_Initialized = false;
    if (!s_Initialized) {
        if (QQuickStyle::name() != QLatin1String("Material")) {
            QQuickStyle::setStyle(QStringLiteral("Material"));
        }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        if (QQuickWindow::graphicsApi() != QSGRendererInterface::Software &&
            QQuickWindow::sceneGraphBackend() != QLatin1String("software")) {
            QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
        }
#else
        if (QQuickWindow::sceneGraphBackend() != QLatin1String("software")) {
            QQuickWindow::setSceneGraphBackend(QSGRendererInterface::Software);
        }
#endif
        QmlNetworkPolicy::install(s_Engine);
        s_Initialized = true;
    }
    return s_Engine;
}

void collectNamedObjectsRecursive(QObject* root, const QString& objectName, QList<QObject*>& out, QSet<const QObject*>& seen)
{
    if (!root || seen.contains(root)) {
        return;
    }
    seen.insert(root);
    if (root->objectName() == objectName) {
        out.append(root);
    }
    for (QObject* child : root->children()) {
        collectNamedObjectsRecursive(child, objectName, out, seen);
    }
    if (auto* item = qobject_cast<QQuickItem*>(root)) {
        const QList<QQuickItem*> visualChildren = item->childItems();
        for (QQuickItem* childItem : visualChildren) {
            collectNamedObjectsRecursive(childItem, objectName, out, seen);
        }
    }
    if (QObject* contentObj = root->property("contentItem").value<QObject*>()) {
        collectNamedObjectsRecursive(contentObj, objectName, out, seen);
    }
}

QList<QObject*> findQmlObjects(QObject* root, const QString& objectName)
{
    QList<QObject*> out;
    QSet<const QObject*> seen;
    collectNamedObjectsRecursive(root, objectName, out, seen);
    return out;
}

} // namespace

class TestUpdateManager : public QObject
{
    Q_OBJECT

private slots:
    void validatorsRejectUnsafeInputs()
    {
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("host-a")));
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("user@192.168.10.16")));
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("[::1]")));
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("user@[fd00::1]")));
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("::1")));
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("user@fd00::1")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("fe80::1%en0")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("[fe80::1%eth0]")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("user@[fe80::1%eth0]")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("[host]")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("[192.168.1.1]")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("host:22")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("user@host-a:22")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("-oProxyCommand=sh")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("user@-oProxyCommand=sh")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("@")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("user@")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("@host")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("a@b@c")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("..")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral(":::")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("host:99999")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("host-a;id")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("Host A")));

        QVERIFY(UpdateManager::isSafeHostIpOrName(QStringLiteral("192.168.10.16")));
        QVERIFY(!UpdateManager::isSafeHostIpOrName(QStringLiteral("-oBad")));
        QVERIFY(UpdateManager::isSafeUuid(QStringLiteral("11111111-2222-3333-4444-555555555555")));
        QVERIFY(!UpdateManager::isSafeUuid(QStringLiteral("-u")));
        QVERIFY(UpdateManager::isSafeVersionToken(QStringLiteral("2026.1207.120000")));
        QVERIFY(!UpdateManager::isSafeVersionToken(QStringLiteral("-1.0.0")));
        QVERIFY(!UpdateManager::isSafeVersionToken(QStringLiteral("--version")));

        QVERIFY(UpdateManager::isSafeCommitHex(QStringLiteral("49339115")));
        QVERIFY(UpdateManager::isSafeCommitHex(QStringLiteral("04c50f7b93c1a7e51b7ff0d6ee1a1919721444b2")));
        QVERIFY(UpdateManager::commitsMatch(QStringLiteral("49339115"), QStringLiteral("49339115ABCDEF01")));
        QVERIFY(!UpdateManager::commitsMatch(QStringLiteral("49339115"), QStringLiteral("deadbeef0000")));
        QVERIFY(UpdateManager::versionsMatch(QStringLiteral("2026.1209.063122"), QStringLiteral(" 2026.1209.063122 ")));
        QVERIFY(!UpdateManager::versionsMatch(QStringLiteral("2026.1208.191005"), QStringLiteral("2026.1209.063122")));
        QVERIFY(!UpdateManager::versionsMatch(QString(), QStringLiteral("2026.1209.063122")));
        QVERIFY(!UpdateManager::versionsMatch(QStringLiteral("-1.0"), QStringLiteral("-1.0")));
        QVERIFY(!UpdateManager::isSafeCommitHex(QStringLiteral("abc")));
        QVERIFY(!UpdateManager::isSafeCommitHex(QStringLiteral("4933911z")));

        QCOMPARE(UpdateManager::shortCommit(QStringLiteral("49339115ABCDEF")), QStringLiteral("49339115"));
    }

    void resolveRepoRootAndInstallerFromSyntheticTree()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir root(tmp.path());
        QVERIFY(root.mkpath(QStringLiteral("sunshine")));
        QVERIFY(root.mkpath(QStringLiteral("installer/target/release")));
        QVERIFY(root.mkpath(QStringLiteral("wt/moonlight-fleet-update/sunshine")));

        QFile forks(root.filePath(QStringLiteral("FORKS.md")));
        QVERIFY(forks.open(QIODevice::WriteOnly));
        forks.write("forks\n");
        forks.close();

        QFile cargo(root.filePath(QStringLiteral("installer/Cargo.toml")));
        QVERIFY(cargo.open(QIODevice::WriteOnly));
        cargo.write("[package]\nname = \"sds-installer\"\n");
        cargo.close();

        // Bare sunshine/ directory without CMakeLists.txt or .git must NOT match as workspace root
        const QString wtPath = root.filePath(QStringLiteral("wt/moonlight-fleet-update"));
        QCOMPARE(UpdateManager::resolveRepoRoot(wtPath), QString());

        QFile cmakelists(root.filePath(QStringLiteral("sunshine/CMakeLists.txt")));
        QVERIFY(cmakelists.open(QIODevice::WriteOnly));
        cmakelists.write("project(Sunshine)\n");
        cmakelists.close();

        // Missing moonlight-qt/ must NOT match as workspace root
        QCOMPARE(UpdateManager::resolveRepoRoot(wtPath), QString());

        QVERIFY(root.mkpath(QStringLiteral("moonlight-qt")));
        QFile mqtPro(root.filePath(QStringLiteral("moonlight-qt/moonlight-qt.pro")));
        QVERIFY(mqtPro.open(QIODevice::WriteOnly));
        mqtPro.write("TEMPLATE = subdirs\n");
        mqtPro.close();

        const QString fakeBin = root.filePath(QStringLiteral("installer/target/release/sds-installer"));
        QFile bin(fakeBin);
        QVERIFY(bin.open(QIODevice::WriteOnly));
        bin.write("#!/bin/sh\nexit 0\n");
        bin.close();
        QVERIFY(bin.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        const QString resolvedRoot = UpdateManager::resolveRepoRoot(wtPath);
        QCOMPARE(QFileInfo(resolvedRoot).canonicalFilePath(), QFileInfo(tmp.path()).canonicalFilePath());

        const QString resolvedBin = UpdateManager::resolveInstallerExecutable(QString(), resolvedRoot, false);
        QCOMPARE(QFileInfo(resolvedBin).canonicalFilePath(), QFileInfo(fakeBin).canonicalFilePath());
        QCOMPARE(UpdateManager::resolveInstallerExecutable(QStringLiteral("/nonexistent/sds-installer"), resolvedRoot, true),
                 QString());
    }

    void mergesComputerManagerAndStatusReportAndStreamsNdjson()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(!mgr.installerAvailable());
        MockComputerManager cm;

        QVariantMap host1;
        host1.insert(QStringLiteral("uuid"), QStringLiteral("11111111-2222-3333-4444-555555555555"));
        host1.insert(QStringLiteral("name"), QStringLiteral("host-a"));
        host1.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.16"));
        host1.insert(QStringLiteral("httpsPort"), 47984);
        host1.insert(QStringLiteral("pinnedCertSha256"), QString(64, QLatin1Char('a')));
        host1.insert(QStringLiteral("online"), true);
        host1.insert(QStringLiteral("paired"), true);
        host1.insert(QStringLiteral("streaming"), true);
        host1.insert(QStringLiteral("currentCommit"), QStringLiteral("4933911500000000000000000000000000000000"));
        host1.insert(QStringLiteral("currentVersion"), QStringLiteral("2026.1201.0"));
        cm.hosts.append(host1);

        QVariantMap host2;
        host2.insert(QStringLiteral("uuid"), QStringLiteral("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));
        host2.insert(QStringLiteral("name"), QStringLiteral("host-b-linux"));
        host2.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.24"));
        host2.insert(QStringLiteral("httpsPort"), 47984);
        host2.insert(QStringLiteral("pinnedCertSha256"), QString(64, QLatin1Char('b')));
        host2.insert(QStringLiteral("online"), true);
        host2.insert(QStringLiteral("paired"), true);
        host2.insert(QStringLiteral("streaming"), false);
        cm.hosts.append(host2);

        mgr.setComputerManager(&cm);
        QCOMPARE(mgr.hosts().size(), 2);
        QVERIFY(mgr.hasRunningStream());

        const QByteArray statusJson = R"({
            "repo_root": "/tmp/fake-repo",
            "build_host_ssh": "host-a",
            "target_sunshine_commit": "deadbeef1234567890abcdef1234567890abcdef",
            "target_sunshine_short": "deadbeef",
            "target_sunshine_version": "2026.1207.120000",
            "target_sunshine_subject": "feat(sds): fleet telemetry",
            "target_client_commit": "cafe12341234567890abcdef1234567890abcdef",
            "target_client_short": "cafe1234",
            "hosts": [
                {
                    "uuid": "11111111-2222-3333-4444-555555555555",
                    "name": "host-a",
                    "host_ip": "192.168.10.16",
                    "ssh_target": "host-a",
                    "https_port": 47984,
                    "install_dir": "/opt/secure-desktop-stream-host-a",
                    "service_name": "sds-host-a-sunshine.service",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "4933911500000000000000000000000000000000",
                    "target_commit": "deadbeef1234567890abcdef1234567890abcdef",
                    "update_available": true
                },
                {
                    "uuid": "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee",
                    "name": "host-b-linux",
                    "host_ip": "192.168.10.24",
                    "ssh_target": "host-b-linux",
                    "https_port": 47984,
                    "install_dir": "/opt/secure-desktop-stream-host-b",
                    "service_name": "sds-host-b-sunshine.service",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "deadbeef1234567890abcdef1234567890abcdef",
                    "target_commit": "deadbeef1234567890abcdef1234567890abcdef",
                    "update_available": false
                }
            ],
            "client": {
                "installed_path": "/Users/user/Applications/Moonlight Secure Desktop.app",
                "current_commit": "04c50f7b93c1a7e51b7ff0d6ee1a1919721444b2",
                "target_commit": "cafe12341234567890abcdef1234567890abcdef",
                "client_dirty": false,
                "update_available": true
            },
            "errors": []
        })";

        QVERIFY(mgr.parseStatusReportJson(statusJson));
        QCOMPARE(mgr.targetSunshineCommitShort(), QStringLiteral("deadbeef"));
        QCOMPARE(mgr.targetClientCommitShort(), QStringLiteral("cafe1234"));
        QCOMPARE(mgr.outdatedHostCount(), 1);
        QVERIFY(mgr.updateAvailable());
        QVERIFY(mgr.hasRunningStream());

        // Selection filter produces expected FleetHostSpec JSON array
        mgr.setHostSelected(QStringLiteral("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"), false);
        const QByteArray payload = mgr.buildHostSpecsJson({QStringLiteral("11111111-2222-3333-4444-555555555555")});
        const QJsonArray specArr = QJsonDocument::fromJson(payload).array();
        QCOMPARE(specArr.size(), 1);
        QCOMPARE(specArr.at(0).toObject().value(QStringLiteral("ssh_target")).toString(), QStringLiteral("host-a"));
        QCOMPARE(specArr.at(0).toObject().value(QStringLiteral("install_dir")).toString(),
                 QStringLiteral("/opt/secure-desktop-stream-host-a"));

        // NDJSON update event handling
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":1,"phase":"build-host","target":"host-a","status":"running","progress_pct":35,"message":"Building host release..."})"));
        QCOMPARE(mgr.overallProgress(), 35);

        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":2,"phase":"deploy-host","target":"11111111-2222-3333-4444-555555555555","status":"updated","progress_pct":90,"message":"Verified host-a","host_result":{"uuid":"11111111-2222-3333-4444-555555555555","name":"host-a","host_ip":"192.168.10.16","ssh_target":"host-a","install_dir":"/opt/secure-desktop-stream-host-a","service_name":"sds-host-a-sunshine.service","status":"updated","new_commit":"deadbeef1234567890abcdef1234567890abcdef","pq_tls_verified":true,"rolled_back":false}})"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("currentCommitShort")).toString(),
                 QStringLiteral("deadbeef"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);

        // Stale ComputerManager state change must not overwrite freshly deployed commit
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("currentCommitShort")).toString(),
                 QStringLiteral("deadbeef"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);

        // Destroying ComputerManager must leave UpdateManager QPointer safely null
        {
            auto* ephemeralCm = new MockComputerManager();
            mgr.setComputerManager(ephemeralCm);
            delete ephemeralCm;
            mgr.checkForUpdates();
        }

        QSignalSpy restartSpy(&mgr, &UpdateManager::restartingForClientUpdate);
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":3,"phase":"client-swap","target":"client","status":"restarting_client","progress_pct":95,"message":"Restarting client..."})"));
        QTRY_COMPARE_WITH_TIMEOUT(restartSpy.count(), 1, 2000);
    }

#ifdef Q_OS_UNIX
    void executesFakeInstallerProcessForStatusAndUpdate()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString argsLog = dir.filePath(QStringLiteral("invocations.log"));
        const QString scriptPath = dir.filePath(QStringLiteral("fake-sds-installer.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh = QByteArrayLiteral("#!/bin/sh\nset -e\necho \"$@\" >> \"") +
                              argsLog.toUtf8() +
                              QByteArrayLiteral("\"\ncat >/dev/null || true\ncase \"$1\" in\n"
                                                "  fleet-status)\n"
                                                "    printf '%s\\n' '{\"build_host_ssh\":\"host-a\",\"target_sunshine_commit\":\"abcdef1234567890\",\"target_sunshine_short\":\"abcdef12\",\"target_client_commit\":\"fedcba9876543210\",\"target_client_short\":\"fedcba98\",\"hosts\":[{\"uuid\":\"u1\",\"name\":\"host-a\",\"host_ip\":\"192.168.10.16\",\"ssh_target\":\"host-a\",\"reachable\":true,\"service_active\":true,\"pq_tls_ok\":true,\"current_commit\":\"4933911500000000\",\"target_commit\":\"abcdef1234567890\",\"update_available\":true}],\"client\":{\"current_commit\":\"04c50f7b\",\"target_commit\":\"fedcba9876543210\",\"client_dirty\":false,\"update_available\":false},\"errors\":[\"nonfatal-warning\"]}'\n"
                                                "    exit 1\n"
                                                "    ;;\n"
                                                "  fleet-update)\n"
                                                "    printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":50,\"message\":\"Deploying...\"}'\n"
                                                "    printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Fleet update complete\",\"host_results\":[{\"uuid\":\"u1\",\"name\":\"host-a\",\"host_ip\":\"192.168.10.16\",\"ssh_target\":\"host-a\",\"install_dir\":\"/opt/secure-desktop-stream-host-a\",\"service_name\":\"sds-host-a-sunshine.service\",\"status\":\"updated\",\"new_commit\":\"abcdef1234567890\",\"pq_tls_verified\":true,\"rolled_back\":false}],\"client_swap_spawned\":false,\"errors\":[]}}'\n"
                                                "    exit 0\n"
                                                "    ;;\n"
                                                "  fleet-save-host)\n"
                                                "    exit 0\n"
                                                "    ;;\n"
                                                "esac\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.installerAvailable());

        QSignalSpy checkSpy(&mgr, &UpdateManager::checkingChanged);
        mgr.checkForUpdates();
        QTRY_VERIFY_WITH_TIMEOUT(!mgr.checking() && checkSpy.count() >= 2, 5000);

        // Parses status JSON even when fleet-status exits 1 due to non-fatal host warnings
        QCOMPARE(mgr.targetSunshineCommitShort(), QStringLiteral("abcdef12"));
        QCOMPARE(mgr.hosts().size(), 1);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), true);

        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, false, {QStringLiteral("u1")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), true);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("updated"));

        // Invalid SSH target must not invoke process
        mgr.saveHostSshTarget(QStringLiteral("u1"), QStringLiteral("192.168.10.16"), QStringLiteral("-oBad=1"));
        QVERIFY(!mgr.lastError().isEmpty());

        QFile logFile(argsLog);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString logContent = QString::fromUtf8(logFile.readAll());
        QVERIFY(logContent.contains(QStringLiteral("fleet-status --hosts-stdin --json")));
        QVERIFY(logContent.contains(QStringLiteral("fleet-update --hosts-stdin --ndjson")));
        QVERIFY(!logContent.contains(QStringLiteral("-oBad=1")));
    }

    void allHostsUncheckedHonorsSelectionAndRejectsEmptyTargets()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString argsLog = dir.filePath(QStringLiteral("invocations.log"));
        const QString stdinLog = dir.filePath(QStringLiteral("stdin.log"));
        const QString scriptPath = dir.filePath(QStringLiteral("fake-sds-installer.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh = QByteArrayLiteral("#!/bin/sh\nset -e\necho \"$@\" >> \"") +
                              argsLog.toUtf8() +
                              QByteArrayLiteral("\"\ncat > \"") + stdinLog.toUtf8() +
                              QByteArrayLiteral("\"\ncase \"$1\" in\n"
                                                "  fleet-update)\n"
                                                "    printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Client updated\",\"host_results\":[],\"client_swap_spawned\":true,\"errors\":[]}}'\n"
                                                "    exit 0\n"
                                                "    ;;\n"
                                                "esac\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);

        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "deadbeef12345678",
            "target_client_commit": "cafe1234567890ab",
            "hosts": [
                {"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "reachable": true, "pq_tls_ok": true, "update_available": true},
                {"uuid": "u2", "name": "host2", "host_ip": "192.168.10.11", "reachable": true, "pq_tls_ok": true, "update_available": true}
            ],
            "client": {"current_commit": "04c50f7b", "target_commit": "cafe1234567890ab", "update_available": true}
        })"));

        // Explicit filterByKeys=true with empty keys must produce an empty array, not all hosts
        QCOMPARE(mgr.buildHostSpecsJson(QStringList(), true), QByteArray("[]"));
        QCOMPARE(QJsonDocument::fromJson(mgr.buildHostSpecsJson()).array().size(), 2);

        mgr.setHostSelected(QStringLiteral("u1"), false);
        mgr.setHostSelected(QStringLiteral("u2"), false);

        // No hosts selected and includeClient=false must reject without launching installer
        mgr.startUpdate(true, false);
        QVERIFY(!mgr.updating());
        QVERIFY(!mgr.lastError().isEmpty());
        QVERIFY(!QFile::exists(argsLog));

        // No hosts selected and includeClient=true must pass --no-hosts and [] stdin
        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, true);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), true);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QString());
        QCOMPARE(mgr.hosts().at(1).toMap().value(QStringLiteral("deployStatus")).toString(), QString());

        QFile logFile(argsLog);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString logContent = QString::fromUtf8(logFile.readAll());
        QVERIFY(logContent.contains(QStringLiteral("--no-hosts")));
        QVERIFY(logContent.contains(QStringLiteral("--include-client")));

        QFile stdinFile(stdinLog);
        QVERIFY(stdinFile.open(QIODevice::ReadOnly));
        QCOMPARE(stdinFile.readAll().trimmed(), QByteArray("[]"));
    }

    void nonexistentSelectedKeysFlipToNoHostsAndRejectHostOnly()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString argsLog = dir.filePath(QStringLiteral("invocations.log"));
        const QString stdinLog = dir.filePath(QStringLiteral("stdin.log"));
        const QString scriptPath = dir.filePath(QStringLiteral("fake-sds-installer.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh = QByteArrayLiteral("#!/bin/sh\nset -e\necho \"$@\" >> \"") +
                              argsLog.toUtf8() +
                              QByteArrayLiteral("\"\ncat > \"") + stdinLog.toUtf8() +
                              QByteArrayLiteral("\"\ncase \"$1\" in\n"
                                                "  fleet-update)\n"
                                                "    printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Client updated\",\"host_results\":[],\"client_swap_spawned\":true,\"errors\":[]}}'\n"
                                                "    exit 0\n"
                                                "    ;;\n"
                                                "esac\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);

        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "deadbeef12345678",
            "target_client_commit": "cafe1234567890ab",
            "hosts": [
                {"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "update_available": true}
            ],
            "client": {"current_commit": "04c50f7b", "target_commit": "cafe1234567890ab", "update_available": true}
        })"));

        // Nonexistent key with includeClient=false must reject without launching sds-installer
        mgr.startUpdate(true, false, {QStringLiteral("nonexistent-uuid")}, false);
        QVERIFY(!mgr.updating());
        QCOMPARE(mgr.lastError(), QStringLiteral("Select at least one host or client target to update."));
        QVERIFY(!QFile::exists(argsLog));

        // Nonexistent key with includeClient=true must pass --no-hosts + --include-client and [] stdin
        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, true, {QStringLiteral("nonexistent-uuid")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), true);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QString());

        QFile logFile(argsLog);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString logContent = QString::fromUtf8(logFile.readAll());
        QVERIFY(logContent.contains(QStringLiteral("--no-hosts")));
        QVERIFY(logContent.contains(QStringLiteral("--include-client")));

        QFile stdinFile(stdinLog);
        QVERIFY(stdinFile.open(QIODevice::ReadOnly));
        QCOMPARE(stdinFile.readAll().trimmed(), QByteArray("[]"));
    }

    void nonFatalWriteErrorDoesNotAbortRunningUpdate()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        // Child closes stdin immediately before reading the large host payload (triggering EPIPE / WriteError),
        // then completes normally with final_result and exit 0.
        const QString scriptPath = dir.filePath(QStringLiteral("fake-epipe-installer.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n"
                     "exec <&-\n"
                     "sleep 0.1\n"
                     "printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Completed despite closed stdin\",\"host_results\":[],\"client_swap_spawned\":false,\"errors\":[]}}'\n"
                     "exit 0\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QJsonArray hosts;
        const QString bigDir = QString(2048, QLatin1Char('a'));
        for (int i = 0; i < 200; ++i) {
            QJsonObject h;
            h.insert(QStringLiteral("uuid"), QStringLiteral("11111111-1111-1111-1111-%1").arg(i, 12, 10, QLatin1Char('0')));
            h.insert(QStringLiteral("name"), QStringLiteral("host-%1").arg(i));
            h.insert(QStringLiteral("host_ip"), QStringLiteral("192.168.8.%1").arg((i % 200) + 10));
            h.insert(QStringLiteral("install_dir"), bigDir);
            h.insert(QStringLiteral("reachable"), true);
            h.insert(QStringLiteral("update_available"), true);
            hosts.append(h);
        }
        QJsonObject report;
        report.insert(QStringLiteral("target_sunshine_commit"), QStringLiteral("deadbeef12345678"));
        report.insert(QStringLiteral("target_client_commit"), QStringLiteral("cafe1234567890ab"));
        report.insert(QStringLiteral("hosts"), hosts);
        report.insert(QStringLiteral("client"), QJsonObject{{QStringLiteral("update_available"), false}});

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.parseStatusReportJson(QJsonDocument(report).toJson(QJsonDocument::Compact)));

        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), true);
        QVERIFY(!mgr.updating());
    }
#endif // Q_OS_UNIX

    void detectsMacAppBundlePathFromBundleExecutable()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir root(tmp.path());
        const QString bundleRel = QStringLiteral("Moonlight Secure Desktop.app");
        QVERIFY(root.mkpath(bundleRel + QStringLiteral("/Contents/MacOS")));

        const QString exePath = root.filePath(bundleRel + QStringLiteral("/Contents/MacOS/Moonlight"));
        QFile exe(exePath);
        QVERIFY(exe.open(QIODevice::WriteOnly));
        exe.write("bin");
        exe.close();

        // Missing Info.plist -> not a valid bundle
        QCOMPARE(UpdateManager::detectMacAppBundleFromExecutable(exePath), QString());

        const QString plistPath = root.filePath(bundleRel + QStringLiteral("/Contents/Info.plist"));
        QFile plist(plistPath);
        QVERIFY(plist.open(QIODevice::WriteOnly));
        plist.write("<plist/>");
        plist.close();

        const QString expectedBundle = QFileInfo(root.filePath(bundleRel)).canonicalFilePath();
        QCOMPARE(UpdateManager::detectMacAppBundleFromExecutable(exePath), expectedBundle);
        QCOMPARE(UpdateManager::detectMacAppBundleFromExecutable(QStringLiteral("/usr/local/bin/Moonlight")), QString());
        // Test binary itself runs outside a .app bundle
        QCOMPARE(UpdateManager::detectCurrentMacAppBundlePath(), QString());
    }

    void clientUpdateAvailableNotClearedPrematurelyOnBuildClientOk()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        const QByteArray statusJson = R"({
            "target_sunshine_commit": "deadbeef12345678",
            "target_client_commit": "cafe1234567890abcdef1234567890abcdef1234",
            "target_client_short": "cafe1234",
            "hosts": [],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "04c50f7b93c1a7e51b7ff0d6ee1a1919721444b2",
                "target_commit": "cafe1234567890abcdef1234567890abcdef1234",
                "update_available": true
            }
        })";
        QVERIFY(mgr.parseStatusReportJson(statusJson));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("04c50f7b"));

        // build-client ok only builds the staged .app; installed client has NOT swapped yet
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":1,"phase":"build-client","target":"client","status":"ok","progress_pct":80,"message":"Built staged client"})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("04c50f7b"));

        // Failed final_result must keep updateAvailable=true and mark client deployStatus failed (not green "ok")
        QVERIFY(mgr.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":false,"dry_run":false,"summary":"Client swap failed","host_results":[],"client_swap_spawned":false,"errors":["build failed","swap failed"]}})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("04c50f7b"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("failed"));
        QCOMPARE(mgr.lastError(), QStringLiteral("build failed; swap failed"));

        // restarting_client updates commit and clears updateAvailable (fresh update run, not post-failed terminal state)
        UpdateManager mgrRestart;
        mgrRestart.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgrRestart.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgrRestart.parseStatusReportJson(statusJson));
        QSignalSpy restartSpy(&mgrRestart, &UpdateManager::restartingForClientUpdate);
        QVERIFY(mgrRestart.processNdjsonLine(
            R"({"timestamp_unix":2,"phase":"client-swap","target":"client","status":"restarting_client","progress_pct":98,"message":"Restarting client..."})"));
        QCOMPARE(mgrRestart.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgrRestart.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("cafe1234"));
        QTRY_COMPARE_WITH_TIMEOUT(restartSpy.count(), 1, 2000);

        // Already up-to-date client ("ok") must NOT flip to "failed" when only a host fails
        UpdateManager mgrHostFailOnly;
        mgrHostFailOnly.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgrHostFailOnly.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgrHostFailOnly.parseStatusReportJson(R"({
            "target_sunshine_commit": "deadbeef12345678",
            "target_client_commit": "cafe1234567890abcdef1234567890abcdef1234",
            "hosts": [{"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "update_available": true}],
            "client": {
                "current_commit": "cafe1234567890abcdef1234567890abcdef1234",
                "target_commit": "cafe1234567890abcdef1234567890abcdef1234",
                "update_available": false
            }
        })"));
        QVERIFY(mgrHostFailOnly.processNdjsonLine(
            R"({"timestamp_unix":1,"phase":"build-client","target":"client","status":"ok","progress_pct":100,"message":"Mac client is already at cafe1234"})"));
        QVERIFY(mgrHostFailOnly.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":false,"dry_run":false,"summary":"Host 1 failed","host_results":[{"uuid":"u1","host_ip":"192.168.10.10","status":"failed","error":"SSH timeout"}],"client_swap_spawned":false,"errors":["Host host1 failed: SSH timeout"]}})"));
        QCOMPARE(mgrHostFailOnly.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("ok"));

        // final_result with ok=true and client_swap_spawned=true also updates commit & clears updateAvailable
        UpdateManager mgr2;
        mgr2.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr2.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgr2.parseStatusReportJson(statusJson));
        QVERIFY(mgr2.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":true,"dry_run":false,"summary":"Updated client","host_results":[],"client_swap_spawned":true,"errors":[]}})"));
        QCOMPARE(mgr2.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr2.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("cafe1234"));
        QCOMPARE(mgr2.clientStatus().value(QStringLiteral("clientDirty")).toBool(), false);
    }

    void finalResultWithClientSwapSpawnedFalseDoesNotMarkClientUpToDate()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        const QByteArray statusJson = R"({
            "target_sunshine_commit": "deadbeef12345678",
            "target_client_commit": "cafe1234567890abcdef1234567890abcdef1234",
            "target_client_short": "cafe1234",
            "hosts": [],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "04c50f7b93c1a7e51b7ff0d6ee1a1919721444b2",
                "target_commit": "cafe1234567890abcdef1234567890abcdef1234",
                "client_dirty": true,
                "update_available": true
            }
        })";
        QVERIFY(mgr.parseStatusReportJson(statusJson));
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":1,"phase":"build-client","target":"client","status":"ok","progress_pct":80,"message":"Built staged client"})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("ok"));

        // Even with non-empty client deployStatus and ok=true, client_swap_spawned=false must NOT mark client up to date
        QVERIFY(mgr.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":true,"dry_run":false,"summary":"Hosts updated only","host_results":[],"client_swap_spawned":false,"errors":[]}})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("04c50f7b"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("clientDirty")).toBool(), true);

        // dry_run=true with client_swap_spawned=true must also NOT mark client up to date
        QVERIFY(mgr.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":true,"dry_run":true,"summary":"Dry run","host_results":[],"client_swap_spawned":true,"errors":[]}})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("clientDirty")).toBool(), true);
    }

    void buildHostEventsAndInfoLogsDoNotClobberHostCardOrEmitHostsChanged()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "deadbeef12345678",
            "hosts": [
                {"uuid": "u1", "name": "host-a", "host_ip": "192.168.10.16", "update_available": true}
            ],
            "client": {"update_available": false}
        })"));

        QSignalSpy hostsSpy(&mgr, &UpdateManager::hostsChanged);
        QSignalSpy progressSpy(&mgr, &UpdateManager::progressChanged);

        // phase == "build-host" targeting a host name must NOT overwrite host card
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":1,"phase":"build-host","target":"host-a","status":"running","progress_pct":45,"message":"Building host..."})"));
        QCOMPARE(hostsSpy.count(), 0);
        QCOMPARE(progressSpy.count(), 1);
        QCOMPARE(mgr.overallProgress(), 45);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QString());

        // status == "info" targeting u1 must NOT fire hostsChanged or overwrite deployStatus
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":2,"phase":"deploy-host","target":"u1","status":"info","progress_pct":55,"message":"Uploading archive..."})"));
        QCOMPARE(hostsSpy.count(), 0);
        QCOMPARE(progressSpy.count(), 2);
        QCOMPARE(mgr.overallProgress(), 55);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QString());

        // Regression guard: lower pct with status == "ok" must NOT move progress backwards, and pct=100 before summary must cap < 100
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":3,"phase":"deploy-host","target":"fleet","status":"ok","progress_pct":20,"message":"Step ok"})"));
        QCOMPARE(mgr.overallProgress(), 55);
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":4,"phase":"deploy-host","target":"fleet","status":"running","progress_pct":100,"message":"Almost done"})"));
        QCOMPARE(mgr.overallProgress(), 55);
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":5,"phase":"summary","target":"fleet","status":"ok","progress_pct":100,"message":"All done"})"));
        QCOMPARE(mgr.overallProgress(), 100);
    }

    void distinctUuidsSharingNameOrLoopbackDoNotCollapseAndPruneWhenDeleted()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        MockComputerManager cm;

        QVariantMap h1;
        h1.insert(QStringLiteral("uuid"), QStringLiteral("11111111-1111-1111-1111-111111111111"));
        h1.insert(QStringLiteral("name"), QStringLiteral("shared-desktop"));
        h1.insert(QStringLiteral("hostIp"), QStringLiteral("127.0.0.1"));
        h1.insert(QStringLiteral("httpsPort"), 47984);
        h1.insert(QStringLiteral("online"), true);
        h1.insert(QStringLiteral("paired"), true);

        QVariantMap h2;
        h2.insert(QStringLiteral("uuid"), QStringLiteral("22222222-2222-2222-2222-222222222222"));
        h2.insert(QStringLiteral("name"), QStringLiteral("shared-desktop"));
        h2.insert(QStringLiteral("hostIp"), QStringLiteral("127.0.0.1"));
        h2.insert(QStringLiteral("httpsPort"), 47994);
        h2.insert(QStringLiteral("online"), true);
        h2.insert(QStringLiteral("paired"), true);

        cm.hosts = {h1, h2};
        mgr.setComputerManager(&cm);
        QCOMPARE(mgr.hosts().size(), 2);

        // Unchanged poll must NOT emit hostsChanged
        QSignalSpy hostsSpy(&mgr, &UpdateManager::hostsChanged);
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(hostsSpy.count(), 0);

        // Give h1 an sshTarget via status JSON, then delete h1 from ComputerManager: h1 must still be pruned!
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [
                {"uuid": "11111111-1111-1111-1111-111111111111", "name": "shared-desktop", "host_ip": "127.0.0.1", "https_port": 47984, "ssh_target": "host-a"},
                {"uuid": "22222222-2222-2222-2222-222222222222", "name": "shared-desktop", "host_ip": "127.0.0.1", "https_port": 47994, "ssh_target": "host-b"}
            ],
            "client": {}
        })"));
        QCOMPARE(mgr.hosts().size(), 2);

        cm.hosts = {h2};
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(mgr.hosts().size(), 1);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("uuid")).toString(),
                 QStringLiteral("22222222-2222-2222-2222-222222222222"));
    }

#ifdef Q_OS_UNIX
    void saveHostSshTargetUpdatesHostsAndEnforcesSavingHostLock()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString uuid = QStringLiteral("11111111-2222-3333-4444-555555555555");
        const QString scriptPath = dir.filePath(QStringLiteral("fake-save-host.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n"
                     "set -e\n"
                     "case \"$1\" in\n"
                     "  fleet-save-host)\n"
                     "    sleep 0.2\n"
                     "    exit 0\n"
                     "    ;;\n"
                     "  fleet-status)\n"
                     "    cat >/dev/null || true\n"
                     "    printf '%s\\n' '{\"hosts\":[{\"uuid\":\"11111111-2222-3333-4444-555555555555\",\"name\":\"host1\",\"host_ip\":\"192.168.10.10\",\"ssh_target\":\"user@host1\",\"update_available\":false}],\"client\":{\"update_available\":false}}'\n"
                     "    exit 0\n"
                     "    ;;\n"
                     "esac\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [
                {"uuid": "11111111-2222-3333-4444-555555555555", "name": "host1", "host_ip": "192.168.10.10", "install_dir": "/old/dir", "service_name": "old.service", "error": "old-err"}
            ],
            "client": {}
        })"));

        // Invalid target returns false and does not enter savingHost
        QVERIFY(!mgr.saveHostSshTarget(uuid, QStringLiteral("192.168.10.10"), QStringLiteral("-bad")));
        QVERIFY(!mgr.savingHost());

        QSignalSpy saveDoneSpy(&mgr, &UpdateManager::saveHostCompleted);
        QVERIFY(mgr.saveHostSshTarget(uuid, QStringLiteral("192.168.10.10"), QStringLiteral("user@host1")));
        QVERIFY(mgr.savingHost());
        // Concurrent saveHostSshTarget must reject while savingHost is active
        QVERIFY(!mgr.saveHostSshTarget(uuid, QStringLiteral("192.168.10.10"), QStringLiteral("other@host1")));

        QTRY_COMPARE_WITH_TIMEOUT(saveDoneSpy.count(), 1, 5000);
        QCOMPARE(saveDoneSpy.at(0).at(0).toBool(), true);
        QCOMPARE(saveDoneSpy.at(0).at(1).toString(), uuid);
        QVERIFY(!mgr.savingHost());
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("sshTarget")).toString(), QStringLiteral("user@host1"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("installDir")).toString(), QString());
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("serviceName")).toString(), QString());
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("error")).toString(), QString());
        QTRY_VERIFY_WITH_TIMEOUT(!mgr.checking(), 5000);
    }

    void cancelUpdateSetsCancellingAndFinalizesInProgressTargets()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString scriptPath = dir.filePath(QStringLiteral("fake-cancel.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n"
                     "cat >/dev/null || true\n"
                     "if [ \"$1\" = \"fleet-update\" ]; then\n"
                     "  printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":30,\"message\":\"Running...\"}'\n"
                     "  printf '%s\\n' '{\"timestamp_unix\":2,\"phase\":\"build-client\",\"target\":\"client\",\"status\":\"running\",\"progress_pct\":35,\"message\":\"Building client...\"}'\n"
                     "  if [ \"${FAIL_EARLY:-0}\" = \"1\" ]; then\n"
                     "    exit 2\n"
                     "  fi\n"
                     "  sleep 10\n"
                     "fi\n"
                     "exit 0\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [{"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "reachable": true, "update_available": true}],
            "client": {"update_available": true}
        })"));

        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        QSignalSpy cancellingSpy(&mgr, &UpdateManager::cancellingChanged);
        mgr.startUpdate(true, true, {QStringLiteral("u1")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(),
                                  QStringLiteral("running"), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(),
                                  QStringLiteral("running"), 5000);

        mgr.cancelUpdate();
        QVERIFY(mgr.cancelling());
        mgr.cancelUpdate(); // idempotent while cancelling
        QCOMPARE(cancellingSpy.count(), 1);

        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), false);
        QVERIFY(!mgr.updating());
        QVERIFY(!mgr.cancelling());
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("cancelled"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("cancelled"));

        // Non-cancel early exit transitions running/pending targets to "failed"
        const QString failScriptPath = dir.filePath(QStringLiteral("fake-early-fail.sh"));
        QFile failScript(failScriptPath);
        QVERIFY(failScript.open(QIODevice::WriteOnly));
        failScript.write("#!/bin/sh\n"
                         "cat >/dev/null || true\n"
                         "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":30,\"message\":\"Running...\"}'\n"
                         "exit 2\n");
        failScript.close();
        QVERIFY(failScript.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        mgr.setInstallerPathOverride(failScriptPath);
        mgr.startUpdate(true, true, {QStringLiteral("u1")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 2, 5000);
        QCOMPARE(doneSpy.at(1).at(0).toBool(), false);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("failed"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("failed"));
    }
#endif // Q_OS_UNIX

    void hostMatchesSelectedKeysRejectsEmptyKey()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [
                {"uuid": "", "name": "", "host_ip": ""}
            ],
            "client": {}
        })"));
        QCOMPARE(mgr.buildHostSpecsJson({QStringLiteral("")}, true), QByteArray("[]"));
        mgr.startUpdate(true, false, {QStringLiteral("")}, false);
        QVERIFY(!mgr.updating());
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QString());

        // UUID-bearing hosts sharing an IP/name must match strictly by UUID
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [
                {"uuid": "uuid-a", "name": "dup-host", "host_ip": "127.0.0.1"},
                {"uuid": "uuid-b", "name": "dup-host", "host_ip": "127.0.0.1"}
            ],
            "client": {}
        })"));
        QCOMPARE(mgr.buildHostSpecsJson({QStringLiteral("127.0.0.1")}, true), QByteArray("[]"));
        QCOMPARE(mgr.buildHostSpecsJson({QStringLiteral("dup-host")}, true), QByteArray("[]"));
        const QJsonArray onlyA = QJsonDocument::fromJson(mgr.buildHostSpecsJson({QStringLiteral("uuid-a")}, true)).array();
        QCOMPARE(onlyA.size(), 1);
        QCOMPARE(onlyA.at(0).toObject().value(QStringLiteral("uuid")).toString(), QStringLiteral("uuid-a"));
    }

#ifdef Q_OS_UNIX
    void cancelOverridesSigtermSummaryAndStartFailureIsSafe()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString sigScriptPath = dir.filePath(QStringLiteral("fake-sigterm.sh"));
        QFile sigScript(sigScriptPath);
        QVERIFY(sigScript.open(QIODevice::WriteOnly));
        sigScript.write("#!/bin/sh\n"
                        "trap 'printf \"%s\\n\" \"{\\\"phase\\\":\\\"summary\\\",\\\"target\\\":\\\"fleet\\\",\\\"status\\\":\\\"error\\\",\\\"progress_pct\\\":100,\\\"message\\\":\\\"Fleet update terminated by SIGTERM\\\"}\"; exit 1' TERM\n"
                        "cat >/dev/null || true\n"
                        "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":20,\"message\":\"Running\"}'\n"
                        "sleep 10 &\n"
                        "wait $!\n");
        sigScript.close();
        QVERIFY(sigScript.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(dir.path());
        mgr.setInstallerPathOverride(sigScriptPath);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [{"uuid":"u1","name":"h1","host_ip":"192.168.10.10","ssh_target":"h1","reachable":true,"update_available":true}],
            "client": {}
        })"));
        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, false, {QStringLiteral("u1")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(),
                                  QStringLiteral("running"), 5000);
        mgr.cancelUpdate();
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 6000);
        QCOMPARE(mgr.lastError(), QStringLiteral("Fleet update cancelled."));
        QCOMPARE(mgr.currentStage(), QStringLiteral("Update cancelled"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("cancelled"));

        // Actual QProcess::FailedToStart test: 0755 script with nonexistent interpreter passes
        // resolveInstallerExecutable() and fails inside QProcess::start().
        const QString badInterpPath = dir.filePath(QStringLiteral("bad-interp-installer.sh"));
        QFile badInterp(badInterpPath);
        QVERIFY(badInterp.open(QIODevice::WriteOnly));
        badInterp.write("#!/nonexistent/sds-bad-interpreter\n");
        badInterp.close();
        QVERIFY(badInterp.setPermissions(
            QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
            QFileDevice::ReadOther | QFileDevice::ExeOther));

        UpdateManager mgrFail;
        mgrFail.setRepoRootOverride(dir.path());
        mgrFail.setInstallerPathOverride(badInterpPath);
        QVERIFY(mgrFail.installerAvailable());

        QSignalSpy saveFailSpy(&mgrFail, &UpdateManager::saveHostCompleted);
        mgrFail.saveHostSshTarget(QString(), QStringLiteral("192.168.10.10"), QStringLiteral("h1"));
        QTRY_VERIFY_WITH_TIMEOUT(!mgrFail.savingHost() && saveFailSpy.count() == 1, 5000);
        QCOMPARE(saveFailSpy.at(0).at(0).toBool(), false);
        QVERIFY(mgrFail.lastError().contains(QStringLiteral("Failed starting fleet-save-host")));

        QSignalSpy checkStageSpy(&mgrFail, &UpdateManager::progressChanged);
        mgrFail.checkForUpdates();
        QTRY_VERIFY_WITH_TIMEOUT(!mgrFail.checking() && mgrFail.lastError().contains(QStringLiteral("Failed starting sds-installer")), 5000);
        QCOMPARE(mgrFail.currentStage(), QStringLiteral("Status check failed to start"));
        QVERIFY(checkStageSpy.count() >= 1);

        QSignalSpy updateFailSpy(&mgrFail, &UpdateManager::updateCompleted);
        QSignalSpy updateStageSpy(&mgrFail, &UpdateManager::progressChanged);
        mgrFail.startUpdate(false, true, {}, false);
        QTRY_COMPARE_WITH_TIMEOUT(updateFailSpy.count(), 1, 5000);
        QVERIFY(!mgrFail.updating());
        QCOMPARE(updateFailSpy.at(0).at(0).toBool(), false);
        QVERIFY(mgrFail.lastError().contains(QStringLiteral("Fleet update process error")));
        QCOMPARE(mgrFail.currentStage(), QStringLiteral("Update failed to start"));
        QCOMPARE(mgrFail.overallProgress(), 0);
        QCOMPARE(mgrFail.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("failed"));
        QCOMPARE(mgrFail.clientStatus().value(QStringLiteral("deployMessage")).toString(), QStringLiteral("Failed before starting."));
        QVERIFY(updateStageSpy.count() >= 1);

        // Link-local % zone rejection in saveHostSshTarget gives clear rejection
        QVERIFY(!mgrFail.saveHostSshTarget(QString(), QStringLiteral("192.168.10.10"), QStringLiteral("user@[fe80::1%en0]")));
        QVERIFY(mgrFail.lastError().contains(QStringLiteral("zone IDs")));
    }

    void exitZeroWithoutFinalResultFailsAndFinalizesPending()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString scriptPath = dir.filePath(QStringLiteral("no-final-result.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n"
                     "cat >/dev/null || true\n"
                     "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":40,\"message\":\"Running\"}'\n"
                     "exit 0\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [{"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "reachable": true, "update_available": true}],
            "client": {"update_available": true}
        })"));

        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, true, {QStringLiteral("u1")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), false);
        QCOMPARE(mgr.lastError(), QStringLiteral("Installer exited without a final result."));
        QCOMPARE(mgr.currentStage(), QStringLiteral("Update failed"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("failed"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("failed"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployMessage")).toString(), QStringLiteral("Failed before starting."));
    }

    void forceRebuildPassesForceFlagAndPreservesStatusRepoRoot()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        const QString statusRepoPath = dir.filePath(QStringLiteral("status-repo"));
        QVERIFY(dir.mkpath(QStringLiteral("status-repo")));
        QVERIFY(createSyntheticWorkspace(QDir(statusRepoPath)));
        const QString canonStatusRepo = QFileInfo(statusRepoPath).canonicalFilePath();

        const QByteArray prevHome = qgetenv("HOME");
        const bool hadHome = qEnvironmentVariableIsSet("HOME");
        const QByteArray prevSdsRepo = qgetenv("SDS_REPO_ROOT");
        const bool hadSdsRepo = qEnvironmentVariableIsSet("SDS_REPO_ROOT");
        auto restoreEnv = qScopeGuard([&]() {
            if (hadHome) qputenv("HOME", prevHome); else qunsetenv("HOME");
            if (hadSdsRepo) qputenv("SDS_REPO_ROOT", prevSdsRepo); else qunsetenv("SDS_REPO_ROOT");
        });
        qputenv("HOME", tmp.path().toUtf8());
        qunsetenv("SDS_REPO_ROOT");

        const QString argsLog = dir.filePath(QStringLiteral("args.log"));
        const QString scriptPath = dir.filePath(QStringLiteral("force-check.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh =
            QByteArrayLiteral("#!/bin/sh\necho \"$@\" >> \"") + argsLog.toUtf8() +
            QByteArrayLiteral("\"\ncat >/dev/null || true\n"
                              "case \"$1\" in\n"
                              "  fleet-status)\n"
                              "    printf '%s\\n' '{\"repo_root\":\"") + canonStatusRepo.toUtf8() +
            QByteArrayLiteral("\",\"hosts\":[{\"uuid\":\"u1\",\"name\":\"host1\",\"host_ip\":\"192.168.10.10\",\"reachable\":true,\"update_available\":false,\"target_commit\":\"abcdef1234567890\",\"current_commit\":\"abcdef1234567890\"}],\"client\":{}}'\n"
                              "    exit 0\n"
                              "    ;;\n"
                              "  fleet-update)\n"
                              "    printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Done\",\"host_results\":[],\"client_swap_spawned\":false,\"errors\":[]}}'\n"
                              "    exit 0\n"
                              "    ;;\n"
                              "esac\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        // Do NOT call setRepoRootOverride: verify fleet-status-reported repo_root is preserved
        // across startUpdate() and passed via --repo-root alongside --force.
        UpdateManager mgr;
        mgr.setInstallerPathOverride(scriptPath);
        QSignalSpy checkSpy(&mgr, &UpdateManager::checkingChanged);
        mgr.checkForUpdates();
        QTRY_VERIFY_WITH_TIMEOUT(!mgr.checking() && checkSpy.count() >= 2, 5000);
        QCOMPARE(QFileInfo(mgr.repoRoot()).canonicalFilePath(), canonStatusRepo);

        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, false, {QStringLiteral("u1")}, false, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        mgr.startUpdate(true, false, {QStringLiteral("u1")}, false, true);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 2, 5000);
        QCOMPARE(QFileInfo(mgr.repoRoot()).canonicalFilePath(), canonStatusRepo);

        QFile f(argsLog);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = f.readAll().trimmed().split('\n');
        QCOMPARE(lines.size(), 3);
        // lines[0] = fleet-status; lines[1] = fleet-update (no --force); lines[2] = fleet-update (--force)
        QVERIFY(lines.at(1).contains("--repo-root " + canonStatusRepo.toUtf8()));
        QVERIFY(!lines.at(1).contains("--force"));
        QVERIFY(lines.at(2).contains("--repo-root " + canonStatusRepo.toUtf8()));
        QVERIFY(lines.at(2).contains("--force"));
    }

    void cancelAndWaitForShutdownSendsSigtermCleanly()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString termMarker = dir.filePath(QStringLiteral("saw-sigterm"));
        const QString scriptPath = dir.filePath(QStringLiteral("shutdown-sigterm.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh = QByteArrayLiteral("#!/bin/sh\n"
                                                "trap 'touch \"") + termMarker.toUtf8() +
                              QByteArrayLiteral("\"; exit 0' TERM\n"
                                                "cat >/dev/null || true\n"
                                                "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":20,\"message\":\"Running\"}'\n"
                                                "sleep 10 &\n"
                                                "wait $!\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "hosts": [{"uuid":"u1","name":"h1","host_ip":"192.168.10.10","reachable":true,"update_available":true}],
            "client": {}
        })"));

        mgr.startUpdate(true, false, {QStringLiteral("u1")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(),
                                  QStringLiteral("running"), 5000);
        mgr.cancelAndWaitForShutdown();
        QVERIFY(!mgr.updating());
        QVERIFY(QFile::exists(termMarker));
    }
#endif // Q_OS_UNIX

    void nullTargetCommitLeavesUpdateAvailableUnsetAndHealthIssuesNotOverwritten()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));

        MockComputerManager cm;
        QVariantMap pc;
        pc.insert(QStringLiteral("uuid"), QStringLiteral("11111111-2222-3333-4444-555555555555"));
        pc.insert(QStringLiteral("name"), QStringLiteral("host-a"));
        pc.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.16"));
        pc.insert(QStringLiteral("online"), true);
        pc.insert(QStringLiteral("paired"), true);
        pc.insert(QStringLiteral("currentCommit"), QStringLiteral("abcdef1234567890abcdef1234567890abcdef12"));
        cm.hosts.append(pc);
        mgr.setComputerManager(&cm);

        // target_commit: null with update_available: false must leave updateAvailable unset
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": null,
            "target_client_commit": null,
            "hosts": [{
                "uuid": "11111111-2222-3333-4444-555555555555",
                "name": "host-a",
                "host_ip": "192.168.10.16",
                "reachable": true,
                "service_active": true,
                "pq_tls_ok": true,
                "current_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "target_commit": null,
                "update_available": false
            }],
            "client": {
                "current_commit": "04c50f7b93c1a7e51b7ff0d6ee1a1919721444b2",
                "target_commit": null,
                "update_available": false
            }
        })"));
        QVERIFY(!mgr.hosts().at(0).toMap().contains(QStringLiteral("updateAvailable")));
        QVERIFY(!mgr.clientStatus().contains(QStringLiteral("updateAvailable")));
        QVERIFY(!mgr.updateAvailable());

        // Host with matching commit + health issue (`error` / !pq_tls_ok) must NOT force updateAvailable=true
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "abcdef1234567890abcdef1234567890abcdef12",
            "hosts": [{
                "uuid": "11111111-2222-3333-4444-555555555555",
                "name": "host-a",
                "host_ip": "192.168.10.16",
                "reachable": true,
                "service_active": false,
                "pq_tls_ok": false,
                "current_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "target_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "update_available": true,
                "error": "PQ TLS check failed"
            }],
            "client": {}
        })"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("error")).toString(),
                 QStringLiteral("PQ TLS check failed"));
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("error")).toString(),
                 QStringLiteral("PQ TLS check failed"));

        // Unchanged parseStatusReportJson must not emit duplicate hostsChanged / stateChanged
        QSignalSpy hostsSpy(&mgr, &UpdateManager::hostsChanged);
        QSignalSpy stateSpy(&mgr, &UpdateManager::stateChanged);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "abcdef1234567890abcdef1234567890abcdef12",
            "hosts": [{
                "uuid": "11111111-2222-3333-4444-555555555555",
                "name": "host-a",
                "host_ip": "192.168.10.16",
                "reachable": true,
                "service_active": false,
                "pq_tls_ok": false,
                "current_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "target_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "update_available": true,
                "error": "PQ TLS check failed"
            }],
            "client": {}
        })"));
        QCOMPARE(hostsSpy.count(), 0);
        QCOMPARE(stateSpy.count(), 0);
    }

    void fleetHostsJsonPrecedenceSortedScanAndLocalBinDiscovery()
    {
        QTemporaryDir homeTmp;
        QVERIFY(homeTmp.isValid());
        const QDir homeDir(homeTmp.path());

        const QByteArray prevHome = qgetenv("HOME");
        const bool hadHome = qEnvironmentVariableIsSet("HOME");
        const QByteArray prevSdsRepo = qgetenv("SDS_REPO_ROOT");
        const bool hadSdsRepo = qEnvironmentVariableIsSet("SDS_REPO_ROOT");
        const QByteArray prevSdsBin = qgetenv("SDS_INSTALLER_BIN");
        const bool hadSdsBin = qEnvironmentVariableIsSet("SDS_INSTALLER_BIN");
        const QByteArray prevXdg = qgetenv("XDG_CONFIG_HOME");
        const bool hadXdg = qEnvironmentVariableIsSet("XDG_CONFIG_HOME");

        auto restoreEnv = qScopeGuard([&]() {
            if (hadHome) qputenv("HOME", prevHome); else qunsetenv("HOME");
            if (hadSdsRepo) qputenv("SDS_REPO_ROOT", prevSdsRepo); else qunsetenv("SDS_REPO_ROOT");
            if (hadSdsBin) qputenv("SDS_INSTALLER_BIN", prevSdsBin); else qunsetenv("SDS_INSTALLER_BIN");
            if (hadXdg) qputenv("XDG_CONFIG_HOME", prevXdg); else qunsetenv("XDG_CONFIG_HOME");
        });

        qputenv("HOME", homeTmp.path().toUtf8());
        qunsetenv("SDS_REPO_ROOT");
        qunsetenv("SDS_INSTALLER_BIN");
        qunsetenv("XDG_CONFIG_HOME");

        // Create sorted dev/ checkouts: a-repo and z-repo
        QVERIFY(homeDir.mkpath(QStringLiteral("dev/a-repo")));
        QVERIFY(homeDir.mkpath(QStringLiteral("dev/z-repo")));
        QVERIFY(createSyntheticWorkspace(QDir(homeDir.filePath(QStringLiteral("dev/a-repo")))));
        QVERIFY(createSyntheticWorkspace(QDir(homeDir.filePath(QStringLiteral("dev/z-repo")))));

        // Create another valid workspace for fleet-hosts.json repo_root and startDir
        QVERIFY(homeDir.mkpath(QStringLiteral("custom/saved-repo")));
        QVERIFY(homeDir.mkpath(QStringLiteral("custom/start-repo")));
        const QString savedRepoPath = homeDir.filePath(QStringLiteral("custom/saved-repo"));
        const QString startRepoPath = homeDir.filePath(QStringLiteral("custom/start-repo"));
        QVERIFY(createSyntheticWorkspace(QDir(savedRepoPath)));
        QVERIFY(createSyntheticWorkspace(QDir(startRepoPath)));

        // Write fleet-hosts.json pointing to saved-repo
#ifdef Q_OS_DARWIN
        const QString cfgDirRel = QStringLiteral("Library/Application Support/SecureDesktopStream");
#else
        const QString cfgDirRel = QStringLiteral(".config/sds-installer");
#endif
        QVERIFY(homeDir.mkpath(cfgDirRel));
        const QString cfgFile = homeDir.filePath(cfgDirRel + QStringLiteral("/fleet-hosts.json"));
        {
            QFile f(cfgFile);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QJsonDocument(QJsonObject{{QStringLiteral("repo_root"), savedRepoPath}}).toJson(QJsonDocument::Compact));
            f.close();
        }

        // fleet-hosts.json repo_root wins over startDir, and explicit Refresh re-reads edited fleet-hosts.json
        QCOMPARE(QFileInfo(UpdateManager::resolveRepoRoot(QString(), startRepoPath)).canonicalFilePath(),
                 QFileInfo(savedRepoPath).canonicalFilePath());

        UpdateManager refreshMgr;
        refreshMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QCOMPARE(QFileInfo(refreshMgr.repoRoot()).canonicalFilePath(),
                 QFileInfo(savedRepoPath).canonicalFilePath());
        {
            QFile f(cfgFile);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QJsonDocument(QJsonObject{{QStringLiteral("repo_root"), startRepoPath}}).toJson(QJsonDocument::Compact));
            f.close();
        }
        refreshMgr.checkForUpdates();
        QCOMPARE(QFileInfo(refreshMgr.repoRoot()).canonicalFilePath(),
                 QFileInfo(startRepoPath).canonicalFilePath());
        // With setRepoRootOverride active, parseStatusReportJson must NOT overwrite m_RepoRoot
        refreshMgr.setRepoRootOverride(savedRepoPath);
        QVERIFY(refreshMgr.parseStatusReportJson(QStringLiteral("{\"repo_root\":\"%1\",\"hosts\":[],\"client\":{}}").arg(startRepoPath).toUtf8()));
        QCOMPARE(QFileInfo(refreshMgr.repoRoot()).canonicalFilePath(),
                 QFileInfo(savedRepoPath).canonicalFilePath());

        // Without fleet-hosts.json, sorted dev scan deterministically picks a-repo before z-repo.
        QVERIFY(QFile::remove(cfgFile));
        const QString scanned = UpdateManager::resolveRepoRoot(QString(), homeTmp.path(), false);
        QCOMPARE(QFileInfo(scanned).canonicalFilePath(),
                 QFileInfo(homeDir.filePath(QStringLiteral("dev/a-repo"))).canonicalFilePath());

        // ~/.local/bin/sds-installer discovery
        QVERIFY(homeDir.mkpath(QStringLiteral(".local/bin")));
#ifdef Q_OS_WIN
        const QString localBinPath = homeDir.filePath(QStringLiteral(".local/bin/sds-installer.exe"));
#else
        const QString localBinPath = homeDir.filePath(QStringLiteral(".local/bin/sds-installer"));
#endif
        {
            QFile bin(localBinPath);
            QVERIFY(bin.open(QIODevice::WriteOnly));
            bin.write("#!/bin/sh\nexit 0\n");
            bin.close();
            QVERIFY(bin.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        }
        const QString foundLocalBin = UpdateManager::resolveInstallerInPathDirs(homeTmp.path(), false);
        QCOMPARE(QFileInfo(foundLocalBin).canonicalFilePath(), QFileInfo(localBinPath).canonicalFilePath());
        const QString foundBin = UpdateManager::resolveInstallerExecutable(QString(), QString(), true);
        QVERIFY(!foundBin.isEmpty());
        QVERIFY(QFileInfo(foundBin).isExecutable());
    }

    void loadsFleetUpdateDialogQmlCleanly()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
        QVERIFY2(QFile::exists(guiDir + QStringLiteral("/FleetUpdateDialog.qml")), qPrintable(guiDir));

        UpdateManager& qmlMgr = sharedQmlUpdateManager();
        qmlMgr.clearLogs();
        qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(qmlMgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "abcdef1234567890abcdef1234567890abcdef12",
            "target_sunshine_short": "abcdef12",
            "hosts": [
                {"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "ssh_target": "host1", "current_commit": "abcdef1234567890abcdef1234567890abcdef12", "target_commit": "abcdef1234567890abcdef1234567890abcdef12", "update_available": false},
                {"uuid": "u2", "name": "host2", "host_ip": "192.168.10.11", "target_commit": null, "update_available": false}
            ],
            "client": {"current_commit": "04c50f7b", "target_commit": null, "update_available": false}
        })"));

        std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
        QVERIFY(win != nullptr);
        QObject* dlg = win->property("fleetDialog").value<QObject*>();
        QVERIFY(dlg);
        QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);
        QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
        QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
    }

    void versionFirstFormattingAndUiLabels()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
        UpdateManager& qmlMgr = sharedQmlUpdateManager();
        qmlMgr.clearLogs();
        qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(qmlMgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "e305de471234567890abcdef1234567890abcdef",
            "target_sunshine_short": "e305de47",
            "target_sunshine_version": "2026.1209.063122",
            "target_client_commit": "cafe12341234567890abcdef1234567890abcdef",
            "target_client_short": "cafe1234",
            "target_client_version": "6.3.2",
            "hosts": [
                {
                    "uuid": "u1",
                    "name": "host-a",
                    "host_ip": "192.168.10.10",
                    "ssh_target": "host-a",
                    "current_commit": "112233441234567890abcdef1234567890abcdef",
                    "current_version": "2026.1208.191005",
                    "target_commit": "e305de471234567890abcdef1234567890abcdef",
                    "update_available": true
                }
            ],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "04c50f7b1234567890abcdef1234567890abcdef",
                "current_version": "6.3.1",
                "target_commit": "cafe12341234567890abcdef1234567890abcdef",
                "update_available": true
            }
        })"));
        QCOMPARE(qmlMgr.targetClientVersion(), QStringLiteral("6.3.2"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("targetVersion")).toString(),
                 QStringLiteral("2026.1209.063122"));
        QCOMPARE(qmlMgr.clientStatus().value(QStringLiteral("currentVersion")).toString(),
                 QStringLiteral("6.3.1"));
        QCOMPARE(qmlMgr.clientStatus().value(QStringLiteral("targetVersion")).toString(),
                 QStringLiteral("6.3.2"));

        std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
        QVERIFY(win != nullptr);
        QObject* dlg = win->property("fleetDialog").value<QObject*>();
        QVERIFY(dlg);
        QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);

        QObject* headerLabel = dlg->findChild<QObject*>(QStringLiteral("headerTargetLabel"));
        QVERIFY(headerLabel != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(
            headerLabel->property("text").toString().contains(QStringLiteral("2026.1209.063122 (e305de47)")),
            2000);

        QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostVersionLabel")).size(), 1, 2000);
        QObject* hostVerLabel = findQmlObjects(dlg, QStringLiteral("hostVersionLabel")).at(0);
        const QString hostVerText = hostVerLabel->property("text").toString();
        QVERIFY2(hostVerText.contains(QStringLiteral("2026.1208.191005 (11223344)")), qPrintable(hostVerText));
        QVERIFY2(hostVerText.contains(QStringLiteral("2026.1209.063122 (e305de47)")), qPrintable(hostVerText));

#ifdef Q_OS_DARWIN
        QObject* clientVerLabel = dlg->findChild<QObject*>(QStringLiteral("clientVersionLabel"));
        QVERIFY(clientVerLabel != nullptr);
        const QString clientVerText = clientVerLabel->property("text").toString();
        QVERIFY2(clientVerText.contains(QStringLiteral("6.3.1 (04c50f7b)")), qPrintable(clientVerText));
        QVERIFY2(clientVerText.contains(QStringLiteral("6.3.2 (cafe1234)")), qPrintable(clientVerText));
#endif
        QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
        QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
    }

    void parallelPerTargetProgressAndCircularRings()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
        UpdateManager& qmlMgr = sharedQmlUpdateManager();
        qmlMgr.clearLogs();
        qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(qmlMgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "e305de471234567890abcdef1234567890abcdef",
            "target_sunshine_short": "e305de47",
            "target_sunshine_version": "2026.1209.063122",
            "target_client_commit": "cafe12341234567890abcdef1234567890abcdef",
            "target_client_short": "cafe1234",
            "target_client_version": "6.3.2",
            "hosts": [
                {"uuid": "u1", "name": "host-a", "host_ip": "192.168.10.10", "update_available": true},
                {"uuid": "u2", "name": "host-b", "host_ip": "192.168.10.11", "update_available": false}
            ],
            "client": {"current_version": "6.3.1", "target_version": "6.3.2", "update_available": true}
        })"));

        // Put u1 & client into pending, u2 already up_to_date at 100
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"deploy-host","target":"u1","status":"pending","progress_pct":0,"message":"Queued..."})"));
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"deploy-host","target":"u2","status":"up_to_date","progress_pct":100,"message":"Already up to date"})"));
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-client","target":"client","status":"pending","progress_pct":0,"message":"Queued..."})"));

        // Shared build-host advances u1 (25 -> 38 -> 55), never touches u2 (stays 100 / up_to_date)
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-host","target":"build-host","status":"running","progress_pct":25,"message":"Compiling Sunshine..."})"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("running"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("deployProgress")).toInt(), 25);
        QCOMPARE(qmlMgr.hosts().at(1).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("up_to_date"));
        QCOMPARE(qmlMgr.hosts().at(1).toMap().value(QStringLiteral("deployProgress")).toInt(), 100);

        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-host","target":"build-host","status":"info","progress_pct":38,"message":"[50/100] Building..."})"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("deployProgress")).toInt(), 38);

        // Interleaved client info & running events advance client independently
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-client","target":"client","status":"info","progress_pct":30,"message":"clang++ compiling..."})"));
        QCOMPARE(qmlMgr.clientStatus().value(QStringLiteral("deployProgress")).toInt(), 30);
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-client","target":"client","status":"running","progress_pct":55,"message":"Deploying Qt frameworks..."})"));
        QCOMPARE(qmlMgr.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("running"));
        QCOMPARE(qmlMgr.clientStatus().value(QStringLiteral("deployProgress")).toInt(), 55);

        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-host","target":"build-host","status":"ok","progress_pct":55,"message":"Signed Sunshine"})"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("running"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("deployProgress")).toInt(), 55);

        std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
        QVERIFY(win != nullptr);
        QObject* dlg = win->property("fleetDialog").value<QObject*>();
        QVERIFY(dlg);
        QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);

        QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostProgressRing")).size(), 2, 2000);
        {
            const QList<QObject*> hostRings = findQmlObjects(dlg, QStringLiteral("hostProgressRing"));
            QCOMPARE(hostRings.size(), 2);
            QTRY_VERIFY_WITH_TIMEOUT(hostRings.at(0)->property("visible").toBool(), 2000);
            QCOMPARE(hostRings.at(0)->property("progress").toReal(), 55.0);
            QCOMPARE(hostRings.at(1)->property("progress").toReal(), 100.0);
        }

#ifdef Q_OS_DARWIN
        QObject* clientRing = dlg->findChild<QObject*>(QStringLiteral("clientProgressRing"));
        QVERIFY(clientRing != nullptr);
        QVERIFY(clientRing->property("visible").toBool());
        QCOMPARE(clientRing->property("progress").toReal(), 55.0);
#endif

        // Host deploy completes to 100 (Repeater rebuilds host cards, so re-query rather than holding stale delegate pointers)
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"deploy-host","target":"u1","status":"ok","progress_pct":100,"message":"Updated","host_result":{"uuid":"u1","name":"host-a","host_ip":"192.168.10.10","ssh_target":"host-a","install_dir":"/opt/sds","service_name":"sds.service","status":"updated","new_commit":"e305de471234567890abcdef1234567890abcdef","new_version":"2026.1209.063122","pq_tls_verified":true,"rolled_back":false}})"));
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("deployProgress")).toInt(), 100);
        QCOMPARE(qmlMgr.hosts().at(0).toMap().value(QStringLiteral("currentVersion")).toString(), QStringLiteral("2026.1209.063122"));
        QTRY_VERIFY_WITH_TIMEOUT([&]() {
            const QList<QObject*> ringsNow = findQmlObjects(dlg, QStringLiteral("hostProgressRing"));
            return ringsNow.size() == 2 && qFuzzyCompare(ringsNow.at(0)->property("progress").toReal(), 100.0);
        }(), 2000);

        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"build-client","target":"client","status":"ok","progress_pct":85,"message":"Built Moonlight.app"})"));
        QCOMPARE(qmlMgr.clientStatus().value(QStringLiteral("deployProgress")).toInt(), 85);
        QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
        QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
    }

#ifdef Q_OS_UNIX
    void perTargetCancellationEndToEnd()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString seenCancel = dir.filePath(QStringLiteral("seen-cancel.ndjson"));
        const QString scriptPath = dir.filePath(QStringLiteral("fake-per-target-cancel.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh =
            QByteArrayLiteral("#!/bin/sh\n"
                              "CANCEL_FILE=\"\"\n"
                              "shift\n"
                              "while [ $# -gt 0 ]; do\n"
                              "  if [ \"$1\" = \"--cancel-file\" ] && [ $# -ge 2 ]; then\n"
                              "    CANCEL_FILE=\"$2\"; shift 2; continue\n"
                              "  fi\n"
                              "  shift\n"
                              "done\n"
                              "cat >/dev/null || true\n"
                              "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"running\",\"progress_pct\":60,\"message\":\"Deploying u1\"}'\n"
                              "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"deploy-host\",\"target\":\"u2\",\"status\":\"running\",\"progress_pct\":60,\"message\":\"Deploying u2\"}'\n"
                              "printf '%s\\n' '{\"timestamp_unix\":1,\"phase\":\"build-client\",\"target\":\"client\",\"status\":\"running\",\"progress_pct\":30,\"message\":\"Building client\"}'\n"
                              "i=0\n"
                              "while [ $i -lt 50 ]; do\n"
                              "  if [ -n \"$CANCEL_FILE\" ] && grep -q '\"u2\"' \"$CANCEL_FILE\" 2>/dev/null; then\n"
                              "    cp \"$CANCEL_FILE\" \"") + seenCancel.toUtf8() + QByteArrayLiteral("\"\n"
                              "    break\n"
                              "  fi\n"
                              "  sleep 0.05\n"
                              "  i=$((i+1))\n"
                              "done\n"
                              "printf '%s\\n' '{\"timestamp_unix\":2,\"phase\":\"deploy-host\",\"target\":\"u2\",\"status\":\"cancelled\",\"progress_pct\":100,\"message\":\"Cancelled u2\"}'\n"
                              "printf '%s\\n' '{\"timestamp_unix\":2,\"phase\":\"deploy-host\",\"target\":\"u1\",\"status\":\"ok\",\"progress_pct\":100,\"message\":\"Updated u1\",\"host_result\":{\"uuid\":\"u1\",\"name\":\"host1\",\"host_ip\":\"192.168.10.10\",\"ssh_target\":\"host1\",\"install_dir\":\"/opt/sds\",\"service_name\":\"sds.service\",\"status\":\"updated\",\"new_commit\":\"e305de471234567890abcdef1234567890abcdef\",\"new_version\":\"2026.1209.063122\",\"pq_tls_verified\":true,\"rolled_back\":false}}'\n"
                              "printf '%s\\n' '{\"timestamp_unix\":3,\"phase\":\"build-client\",\"target\":\"client\",\"status\":\"cancelled\",\"progress_pct\":100,\"message\":\"Cancelled client\"}'\n"
                              "printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Done\",\"host_results\":[{\"uuid\":\"u1\",\"name\":\"host1\",\"host_ip\":\"192.168.10.10\",\"ssh_target\":\"host1\",\"install_dir\":\"/opt/sds\",\"service_name\":\"sds.service\",\"status\":\"updated\",\"new_commit\":\"e305de471234567890abcdef1234567890abcdef\",\"new_version\":\"2026.1209.063122\",\"pq_tls_verified\":true,\"rolled_back\":false},{\"uuid\":\"u2\",\"name\":\"host2\",\"host_ip\":\"192.168.10.11\",\"ssh_target\":\"host2\",\"install_dir\":\"/opt/sds\",\"service_name\":\"sds.service\",\"status\":\"cancelled\",\"pq_tls_verified\":false,\"rolled_back\":false}],\"client_swap_spawned\":false,\"errors\":[]}}'\n"
                              "exit 0\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_version": "2026.1209.063122",
            "hosts": [
                {"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "reachable": true, "update_available": true},
                {"uuid": "u2", "name": "host2", "host_ip": "192.168.10.11", "reachable": true, "update_available": true}
            ],
            "client": {"update_available": true}
        })"));

        // Invalid cancelTarget calls before updating fail cleanly
        QVERIFY(!mgr.cancelTarget(QStringLiteral("u2")));

        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, true, {QStringLiteral("u1"), QStringLiteral("u2")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.hosts().at(1).toMap().value(QStringLiteral("deployStatus")).toString(),
                                  QStringLiteral("running"), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(),
                                  QStringLiteral("running"), 5000);

        QVERIFY(!mgr.cancelTarget(QString()));
        QVERIFY(!mgr.cancelTarget(QStringLiteral("bad\nkey")));
        QVERIFY(!mgr.cancelTarget(QStringLiteral("unknown-target")));

        QVERIFY(mgr.cancelTarget(QStringLiteral("u2")));
        QCOMPARE(mgr.hosts().at(1).toMap().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("cancelling"));
        // Repeat cancel on same target while cancelling is rejected
        QVERIFY(!mgr.cancelTarget(QStringLiteral("u2")));
        QVERIFY(mgr.cancelTarget(QStringLiteral("client")));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(),
                 QStringLiteral("cancelling"));

        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 6000);
        QCOMPARE(doneSpy.at(0).at(0).toBool(), true);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("updated"));
        QCOMPARE(mgr.hosts().at(1).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("cancelled"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("cancelled"));
        QVERIFY(QFile::exists(seenCancel));
    }
#endif // Q_OS_UNIX

    void smartLogAutoScrollFollowsBottomPausesOnUserScrollAndResumes()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
        UpdateManager& qmlMgr = sharedQmlUpdateManager();
        qmlMgr.clearLogs();
        qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(qmlMgr.parseStatusReportJson(R"({"hosts": [], "client": {}})"));

        std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
        QVERIFY(win != nullptr);
        QObject* dlg = win->property("fleetDialog").value<QObject*>();
        QVERIFY(dlg);
        QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);

        dlg->setProperty("showLogs", true);
        QObject* logContainer = dlg->findChild<QObject*>(QStringLiteral("fleetLogContainer"));
        QVERIFY(logContainer != nullptr);
        QObject* flickable = logContainer->property("logFlickable").value<QObject*>();
        QVERIFY(flickable != nullptr);

        for (int i = 1; i <= 45; ++i) {
            const QByteArray ev = QStringLiteral("{\"timestamp_unix\":%1,\"phase\":\"build-host\",\"target\":\"build-host\",\"status\":\"info\",\"progress_pct\":30,\"message\":\"Line %1 build log output\"}")
                                      .arg(i)
                                      .toUtf8();
            QVERIFY(qmlMgr.processNdjsonLine(ev));
        }

        auto currentMaxY = [&]() -> qreal {
            QVariant ret;
            QMetaObject::invokeMethod(logContainer, "maxLogY", Q_RETURN_ARG(QVariant, ret));
            return ret.toReal();
        };

        QTRY_VERIFY_WITH_TIMEOUT(currentMaxY() > 20.0, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(
            logContainer->property("autoScrollLogs").toBool() &&
            flickable->property("contentY").toReal() >= currentMaxY() - 12.0,
            3000);

        // User scrolls up to top -> autoScrollLogs pauses
        flickable->setProperty("contentY", 0.0);
        QTRY_VERIFY_WITH_TIMEOUT(!logContainer->property("autoScrollLogs").toBool(), 2000);

        // New log lines arrive -> viewport stays at user's scroll position (does NOT jump to bottom)
        for (int i = 46; i <= 55; ++i) {
            const QByteArray ev = QStringLiteral("{\"timestamp_unix\":%1,\"phase\":\"build-host\",\"target\":\"build-host\",\"status\":\"info\",\"progress_pct\":35,\"message\":\"Line %1 build log output\"}")
                                      .arg(i)
                                      .toUtf8();
            QVERIFY(qmlMgr.processNdjsonLine(ev));
        }
        QCoreApplication::processEvents();
        QTest::qWait(50);
        QVERIFY(!logContainer->property("autoScrollLogs").toBool());
        QVERIFY2(flickable->property("contentY").toReal() <= 5.0,
                 qPrintable(QString::number(flickable->property("contentY").toReal())));

        // User scrolls back down to bottom -> autoScrollLogs resumes automatically
        const qreal maxBefore = currentMaxY();
        flickable->setProperty("contentY", maxBefore);
        QTRY_VERIFY_WITH_TIMEOUT(logContainer->property("autoScrollLogs").toBool(), 2000);

        for (int i = 56; i <= 60; ++i) {
            const QByteArray ev = QStringLiteral("{\"timestamp_unix\":%1,\"phase\":\"build-host\",\"target\":\"build-host\",\"status\":\"info\",\"progress_pct\":40,\"message\":\"Line %1 build log output\"}")
                                      .arg(i)
                                      .toUtf8();
            QVERIFY(qmlMgr.processNdjsonLine(ev));
        }
        QTRY_VERIFY_WITH_TIMEOUT(
            logContainer->property("autoScrollLogs").toBool() &&
            currentMaxY() > maxBefore &&
            flickable->property("contentY").toReal() >= currentMaxY() - 12.0,
            3000);

        // Ring-buffer wrap (>300 identical-second lines) must stay consistent and clearLogs() resets cleanly
        for (int i = 61; i <= 325; ++i) {
            const QByteArray ev = QStringLiteral("{\"timestamp_unix\":%1,\"phase\":\"build-host\",\"target\":\"build-host\",\"status\":\"info\",\"progress_pct\":45,\"message\":\"Repeated burst line\"}")
                                      .arg(i)
                                      .toUtf8();
            QVERIFY(qmlMgr.processNdjsonLine(ev));
        }
        QTRY_COMPARE_WITH_TIMEOUT(qmlMgr.logLines().size(), 300, 3000);
        QObject* logArea = dlg->findChild<QObject*>(QStringLiteral("fleetLogTextArea"));
        QVERIFY(logArea != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(
            logArea->property("text").toString() == qmlMgr.logLines().join(QChar('\n')),
            3000);

        // Toggling showLogs off and on again preserves clean sync & bottom scroll
        dlg->setProperty("showLogs", false);
        QTRY_VERIFY_WITH_TIMEOUT(logArea->property("text").toString().isEmpty(), 2000);
        dlg->setProperty("showLogs", true);
        QTRY_VERIFY_WITH_TIMEOUT(
            logArea->property("text").toString() == qmlMgr.logLines().join(QChar('\n')) &&
            flickable->property("contentY").toReal() >= currentMaxY() - 12.0,
            3000);

        qmlMgr.clearLogs();
        QTRY_VERIFY_WITH_TIMEOUT(logArea->property("text").toString().isEmpty(), 2000);
        QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
        QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
    }

    void criticRegressionGuardsTerminalCancellingAndHostSwapError()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_version": "2026.1209.063122",
            "target_client_version": "6.3.2",
            "hosts": [
                {"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "update_available": true},
                {"uuid": "u2", "name": "host2", "host_ip": "192.168.10.11", "update_available": false}
            ],
            "client": {"current_version": "6.3.1", "target_version": "6.3.2", "update_available": true}
        })"));

        // 1. Host "Swap/restart failed" in final_result must NOT flip client "warn" to "failed"
        QVERIFY(mgr.processNdjsonLine(R"({"phase":"client-swap","target":"client","status":"warn","progress_pct":95,"message":"Skipping client self-swap because host failed"})"));
        QVERIFY(mgr.processNdjsonLine(R"({"type":"final_result","result":{"ok":false,"dry_run":false,"summary":"Failed","host_results":[{"uuid":"u1","name":"host1","host_ip":"192.168.10.10","ssh_target":"host1","install_dir":"/opt/sds","service_name":"sds.service","status":"failed","error":"Swap/restart failed: exit 1","pq_tls_verified":false,"rolled_back":false}],"client_swap_spawned":false,"errors":["host1: Swap/restart failed: exit 1"]}})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("warn"));

        // 2. Late running/ok(85%) must NOT clobber terminal "cancelled" or "updated"
        UpdateManager mgrLate;
        mgrLate.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgrLate.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(mgrLate.parseStatusReportJson(R"({
            "hosts": [{"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "update_available": true}],
            "client": {"current_version": "6.3.1", "target_version": "6.3.2", "update_available": true}
        })"));
        QVERIFY(mgrLate.processNdjsonLine(R"({"phase":"deploy-host","target":"u1","status":"cancelled","progress_pct":100,"message":"Cancelled"})"));
        QVERIFY(mgrLate.processNdjsonLine(R"({"phase":"deploy-host","target":"u1","status":"running","progress_pct":50,"message":"Late running"})"));
        QCOMPARE(mgrLate.hosts().at(0).toMap().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("cancelled"));
        QCOMPARE(mgrLate.hosts().at(0).toMap().value(QStringLiteral("deployProgress")).toInt(), 100);

        QVERIFY(mgrLate.processNdjsonLine(R"({"phase":"build-client","target":"client","status":"cancelled","progress_pct":100,"message":"Cancelled"})"));
        QVERIFY(mgrLate.processNdjsonLine(R"({"phase":"build-client","target":"client","status":"ok","progress_pct":85,"message":"Late 85%"})"));
        QCOMPARE(mgrLate.clientStatus().value(QStringLiteral("deployStatus")).toString(), QStringLiteral("cancelled"));
        QCOMPARE(mgrLate.clientStatus().value(QStringLiteral("deployProgress")).toInt(), 100);
    }

    void versionAndCommitMatchingAndHealthErrorSeparation()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));

        MockComputerManager cm;
        QVariantMap pc;
        pc.insert(QStringLiteral("uuid"), QStringLiteral("11111111-2222-3333-4444-555555555555"));
        pc.insert(QStringLiteral("name"), QStringLiteral("host-a"));
        pc.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.16"));
        pc.insert(QStringLiteral("online"), true);
        pc.insert(QStringLiteral("paired"), true);
        pc.insert(QStringLiteral("hostOs"), QStringLiteral("linux"));
        pc.insert(QStringLiteral("currentCommit"), QStringLiteral("abcdef1234567890abcdef1234567890abcdef12"));
        pc.insert(QStringLiteral("currentVersion"), QStringLiteral("2026.1208.191005"));
        cm.hosts.append(pc);
        mgr.setComputerManager(&cm);

        // Same commit + different version in parseStatusReportJson -> updateAvailable must be true even if JSON said false
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "abcdef1234567890abcdef1234567890abcdef12",
            "target_sunshine_version": "2026.1209.063122",
            "target_client_commit": "cafe12341234567890abcdef1234567890abcdef",
            "target_client_version": "6.3.2",
            "hosts": [{
                "uuid": "11111111-2222-3333-4444-555555555555",
                "name": "host-a",
                "host_ip": "192.168.10.16",
                "host_os": "linux",
                "reachable": true,
                "service_active": true,
                "pq_tls_ok": true,
                "current_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "current_version": "2026.1208.191005",
                "target_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "target_version": "2026.1209.063122",
                "update_available": false
            }],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "cafe12341234567890abcdef1234567890abcdef",
                "current_version": "6.3.1",
                "target_commit": "cafe12341234567890abcdef1234567890abcdef",
                "target_version": "6.3.2",
                "update_available": false
            }
        })"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);

        // CM poll with matching commit but different version stays updateAvailable=true
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), true);

        // CM poll with matching commit AND matching version flips updateAvailable=false
        cm.hosts[0] = [&]() {
            QVariantMap m = cm.hosts.at(0).toMap();
            m.insert(QStringLiteral("currentVersion"), QStringLiteral("2026.1209.063122"));
            return m;
        }();
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);

        // Matching version + commit with health error keeps updateAvailable=false and preserves error
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "abcdef1234567890abcdef1234567890abcdef12",
            "target_sunshine_version": "2026.1209.063122",
            "target_client_commit": "cafe12341234567890abcdef1234567890abcdef",
            "target_client_version": "6.3.2",
            "hosts": [{
                "uuid": "11111111-2222-3333-4444-555555555555",
                "name": "host-a",
                "host_ip": "192.168.10.16",
                "host_os": "linux",
                "reachable": false,
                "service_active": false,
                "pq_tls_ok": false,
                "current_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "current_version": "2026.1209.063122",
                "target_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "target_version": "2026.1209.063122",
                "update_available": true,
                "error": "SSH timeout"
            }],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "cafe12341234567890abcdef1234567890abcdef",
                "current_version": "6.3.2",
                "target_commit": "cafe12341234567890abcdef1234567890abcdef",
                "target_version": "6.3.2",
                "update_available": false
            }
        })"));
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("error")).toString(), QStringLiteral("SSH timeout"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);

        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("error")).toString(), QStringLiteral("SSH timeout"));

        // QML status badge must show "Error" when error is present (even if updateAvailable were true)
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr) {
            const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
            UpdateManager& qmlMgr = sharedQmlUpdateManager();
            qmlMgr.clearLogs();
            qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
            qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
            QVERIFY(qmlMgr.parseStatusReportJson(R"({
                "target_sunshine_commit": "abcdef1234567890abcdef1234567890abcdef12",
                "target_sunshine_version": "2026.1209.063122",
                "hosts": [{
                    "uuid": "u-err",
                    "name": "host-err",
                    "host_ip": "192.168.10.30",
                    "host_os": "linux",
                    "reachable": true,
                    "current_commit": "1122334455667788",
                    "current_version": "2026.1208.191005",
                    "target_commit": "abcdef1234567890abcdef1234567890abcdef12",
                    "update_available": true,
                    "error": "PQ TLS check failed"
                }],
                "client": {}
            })"));
            std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
            QVERIFY(win != nullptr);
            QObject* dlg = win->property("fleetDialog").value<QObject*>();
            QVERIFY(dlg);
            QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
            QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);
            QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostStatusLabel")).size(), 1, 2000);
            QObject* statusLbl = findQmlObjects(dlg, QStringLiteral("hostStatusLabel")).at(0);
            QCOMPARE(statusLbl->property("text").toString(), QStringLiteral("Error"));
            QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
            QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
        }
    }

    void windowsHostOsPropagationUnselectedAndExcludedFromUpdate()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString stdinLog = dir.filePath(QStringLiteral("stdin.log"));
        const QString argsLog = dir.filePath(QStringLiteral("args.log"));
        const QString scriptPath = dir.filePath(QStringLiteral("fake-win-os.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh = QByteArrayLiteral("#!/bin/sh\nset -e\necho \"$@\" >> \"") +
                              argsLog.toUtf8() +
                              QByteArrayLiteral("\"\ncat > \"") + stdinLog.toUtf8() +
                              QByteArrayLiteral("\"\nif [ \"$1\" = \"fleet-update\" ]; then\n"
                                                "  printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Done\",\"host_results\":[],\"client_swap_spawned\":false,\"errors\":[]}}'\n"
                                                "fi\n"
                                                "exit 0\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);

        MockComputerManager cm;
        QVariantMap winPc;
        winPc.insert(QStringLiteral("uuid"), QStringLiteral("win-1111"));
        winPc.insert(QStringLiteral("name"), QStringLiteral("win-desktop"));
        winPc.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.50"));
        winPc.insert(QStringLiteral("online"), true);
        winPc.insert(QStringLiteral("paired"), true);
        winPc.insert(QStringLiteral("hostOs"), QStringLiteral("windows"));
        winPc.insert(QStringLiteral("currentCommit"), QStringLiteral("11223344556677889900aabbccddeeff00112233"));
        winPc.insert(QStringLiteral("currentVersion"), QStringLiteral("2026.1208.191005"));
        cm.hosts.append(winPc);

        QVariantMap linuxPc;
        linuxPc.insert(QStringLiteral("uuid"), QStringLiteral("lin-2222"));
        linuxPc.insert(QStringLiteral("name"), QStringLiteral("linux-box"));
        linuxPc.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.51"));
        linuxPc.insert(QStringLiteral("online"), true);
        linuxPc.insert(QStringLiteral("paired"), true);
        linuxPc.insert(QStringLiteral("hostOs"), QStringLiteral("linux"));
        linuxPc.insert(QStringLiteral("currentCommit"), QStringLiteral("11223344556677889900aabbccddeeff00112233"));
        linuxPc.insert(QStringLiteral("currentVersion"), QStringLiteral("2026.1208.191005"));
        cm.hosts.append(linuxPc);

        mgr.setComputerManager(&cm);
        QCOMPARE(mgr.hosts().size(), 2);

        auto findHost = [&mgr](const QString& uuid) -> QVariantMap {
            for (const QVariant& v : mgr.hosts()) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("uuid")).toString() == uuid) {
                    return m;
                }
            }
            return {};
        };

        // Windows host defaults to selected=false and cannot be selected; Linux defaults to selected=true
        QCOMPARE(findHost(QStringLiteral("win-1111")).value(QStringLiteral("hostOs")).toString(), QStringLiteral("windows"));
        QCOMPARE(findHost(QStringLiteral("win-1111")).value(QStringLiteral("selected")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("lin-2222")).value(QStringLiteral("selected")).toBool(), true);
        mgr.setHostSelected(QStringLiteral("win-1111"), true);
        QCOMPARE(findHost(QStringLiteral("win-1111")).value(QStringLiteral("selected")).toBool(), false);

        // buildHostSpecsJson propagates host_os
        const QJsonArray allSpecs = QJsonDocument::fromJson(mgr.buildHostSpecsJson()).array();
        QCOMPARE(allSpecs.size(), 2);
        bool sawWinSpec = false;
        for (const QJsonValue& v : allSpecs) {
            const QJsonObject o = v.toObject();
            if (o.value(QStringLiteral("uuid")).toString() == QStringLiteral("win-1111")) {
                QCOMPARE(o.value(QStringLiteral("host_os")).toString(), QStringLiteral("windows"));
                sawWinSpec = true;
            }
        }
        QVERIFY(sawWinSpec);

        // Explicit startUpdate targeting only Windows host must reject without launching installer
        mgr.startUpdate(true, false, {QStringLiteral("win-1111")}, false);
        QVERIFY(!mgr.updating());
        QVERIFY(!mgr.lastError().isEmpty());
        QVERIFY(!QFile::exists(argsLog));

        // startUpdate(true, false) only deploys to Linux host, never Windows host
        QSignalSpy doneSpy(&mgr, &UpdateManager::updateCompleted);
        mgr.startUpdate(true, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QFile stdinFile(stdinLog);
        QVERIFY(stdinFile.open(QIODevice::ReadOnly));
        const QJsonArray sentArr = QJsonDocument::fromJson(stdinFile.readAll()).array();
        QCOMPARE(sentArr.size(), 1);
        QCOMPARE(sentArr.at(0).toObject().value(QStringLiteral("uuid")).toString(), QStringLiteral("lin-2222"));

        // parseStatusReportJson reads host_os="windows" and preserves selected=false + computes version+commit
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "e305de471234567890abcdef1234567890abcdef",
            "target_sunshine_short": "e305de47",
            "target_sunshine_version": "2026.1209.063122",
            "hosts": [
                {
                    "uuid": "win-1111",
                    "name": "win-desktop",
                    "host_ip": "192.168.10.50",
                    "host_os": "windows",
                    "reachable": false,
                    "service_active": false,
                    "pq_tls_ok": false,
                    "current_commit": "e305de471234567890abcdef1234567890abcdef",
                    "current_version": "2026.1209.063122",
                    "target_commit": "e305de471234567890abcdef1234567890abcdef",
                    "update_available": true
                }
            ],
            "client": {}
        })"));
        QCOMPARE(findHost(QStringLiteral("win-1111")).value(QStringLiteral("hostOs")).toString(), QStringLiteral("windows"));
        QCOMPARE(findHost(QStringLiteral("win-1111")).value(QStringLiteral("selected")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("win-1111")).value(QStringLiteral("updateAvailable")).toBool(), false);

        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr) {
            const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
            UpdateManager& qmlMgr = sharedQmlUpdateManager();
            qmlMgr.clearLogs();
            qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
            qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
            QVERIFY(qmlMgr.parseStatusReportJson(R"({
                "target_sunshine_commit": "e305de471234567890abcdef1234567890abcdef",
                "target_sunshine_short": "e305de47",
                "target_sunshine_version": "2026.1209.063122",
                "hosts": [
                    {
                        "uuid": "win-1",
                        "name": "win-pc",
                        "host_ip": "192.168.10.50",
                        "host_os": "windows",
                        "pq_tls_ok": true,
                        "current_commit": "112233441234567890abcdef1234567890abcdef",
                        "current_version": "2026.1208.191005",
                        "target_commit": "e305de471234567890abcdef1234567890abcdef",
                        "update_available": true
                    }
                ],
                "client": {}
            })"));
            std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
            QVERIFY(win != nullptr);
            QObject* dlg = win->property("fleetDialog").value<QObject*>();
            QVERIFY(dlg);
            QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
            QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);

            QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostOsBadgeLabel")).size(), 1, 2000);
            QObject* osLabel = findQmlObjects(dlg, QStringLiteral("hostOsBadgeLabel")).at(0);
            QCOMPARE(osLabel->property("text").toString(), QStringLiteral("Windows"));

            QObject* osBadge = findQmlObjects(dlg, QStringLiteral("hostOsBadge")).at(0);
            QVERIFY(osBadge->property("visible").toBool());

            QObject* checkBox = findQmlObjects(dlg, QStringLiteral("hostCheckBox")).at(0);
            QCOMPARE(checkBox->property("enabled").toBool(), false);
            QCOMPARE(checkBox->property("checked").toBool(), false);

            QObject* sshRow = findQmlObjects(dlg, QStringLiteral("hostSshRow")).at(0);
            QCOMPARE(sshRow->property("visible").toBool(), false);

            QObject* verLabel = findQmlObjects(dlg, QStringLiteral("hostVersionLabel")).at(0);
            const QString verText = verLabel->property("text").toString();
            QVERIFY2(verText.contains(QStringLiteral("2026.1208.191005 (11223344)")), qPrintable(verText));
            QVERIFY2(verText.contains(QStringLiteral("2026.1209.063122 (e305de47)")), qPrintable(verText));

            QObject* statusLbl = findQmlObjects(dlg, QStringLiteral("hostStatusLabel")).at(0);
            QCOMPARE(statusLbl->property("text").toString(), QStringLiteral("Update available"));

            QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
            QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
        }
    }

    void offlineHostsSortLastAreNonSelectableAndRenderStandardOfflineLabels()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(createSyntheticWorkspace(dir));

        const QString stdinLog = dir.filePath(QStringLiteral("stdin.log"));
        const QString argsLog = dir.filePath(QStringLiteral("args.log"));
        const QString scriptPath = dir.filePath(QStringLiteral("fake-offline.sh"));
        QFile script(scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly));
        const QByteArray sh = QByteArrayLiteral("#!/bin/sh\nset -e\necho \"$@\" >> \"") +
                              argsLog.toUtf8() +
                              QByteArrayLiteral("\"\ncat > \"") + stdinLog.toUtf8() +
                              QByteArrayLiteral("\"\nif [ \"$1\" = \"fleet-update\" ]; then\n"
                                                "  printf '%s\\n' '{\"type\":\"final_result\",\"result\":{\"ok\":true,\"dry_run\":false,\"summary\":\"Done\",\"host_results\":[],\"client_swap_spawned\":false,\"errors\":[]}}'\n"
                                                "fi\n"
                                                "exit 0\n");
        script.write(sh);
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UpdateManager mgr;
        mgr.setRepoRootOverride(tmp.path());
        mgr.setInstallerPathOverride(scriptPath);

        MockComputerManager cm;
        auto makeCmHost = [](const QString& uuid, const QString& name, const QString& ip, bool online, const QString& hostOs = QStringLiteral("linux")) {
            QVariantMap m;
            m.insert(QStringLiteral("uuid"), uuid);
            m.insert(QStringLiteral("name"), name);
            m.insert(QStringLiteral("hostIp"), ip);
            m.insert(QStringLiteral("online"), online);
            m.insert(QStringLiteral("paired"), true);
            m.insert(QStringLiteral("hostOs"), hostOs);
            return m;
        };

        // ComputerManager sorting: online hosts first (case-insensitive alpha, tie-break IP then UUID), offline hosts last
        cm.hosts = {
            makeCmHost(QStringLiteral("off-z"), QStringLiteral("zeta-off"), QStringLiteral("192.168.10.40"), false),
            makeCmHost(QStringLiteral("on-b"), QStringLiteral("Beta"), QStringLiteral("192.168.10.20"), true),
            makeCmHost(QStringLiteral("off-a"), QStringLiteral("alpha-off"), QStringLiteral("192.168.10.30"), false),
            makeCmHost(QStringLiteral("on-a"), QStringLiteral("alpha"), QStringLiteral("192.168.10.10"), true),
            makeCmHost(QStringLiteral("on-dup2"), QStringLiteral("gamma"), QStringLiteral("192.168.10.25"), true),
            makeCmHost(QStringLiteral("on-dup1"), QStringLiteral("gamma"), QStringLiteral("192.168.10.25"), true),
        };
        mgr.setComputerManager(&cm);
        QCOMPARE(mgr.hosts().size(), 6);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-a"));
        QCOMPARE(mgr.hosts().at(1).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-b"));
        QCOMPARE(mgr.hosts().at(2).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-dup1"));
        QCOMPARE(mgr.hosts().at(3).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-dup2"));
        QCOMPARE(mgr.hosts().at(4).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("off-a"));
        QCOMPARE(mgr.hosts().at(5).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("off-z"));

        auto findHost = [&mgr](const QString& uuid) -> QVariantMap {
            for (const QVariant& v : mgr.hosts()) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("uuid")).toString() == uuid) {
                    return m;
                }
            }
            return {};
        };

        // Offline hosts default to selected=false and refuse setHostSelected(..., true)
        QCOMPARE(findHost(QStringLiteral("off-a")).value(QStringLiteral("selected")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("on-a")).value(QStringLiteral("selected")).toBool(), true);
        mgr.setHostSelected(QStringLiteral("off-a"), true);
        QCOMPARE(findHost(QStringLiteral("off-a")).value(QStringLiteral("selected")).toBool(), false);

        // User unchecks an online host -> preserved across poll, whereas offline->online re-enables default selection
        mgr.setHostSelected(QStringLiteral("on-b"), false);
        QCOMPARE(findHost(QStringLiteral("on-b")).value(QStringLiteral("selected")).toBool(), false);
        cm.hosts = {
            makeCmHost(QStringLiteral("off-z"), QStringLiteral("zeta-off"), QStringLiteral("192.168.10.40"), false),
            makeCmHost(QStringLiteral("on-b"), QStringLiteral("Beta"), QStringLiteral("192.168.10.20"), true),
            makeCmHost(QStringLiteral("off-a"), QStringLiteral("alpha-off"), QStringLiteral("192.168.10.30"), true),
            makeCmHost(QStringLiteral("on-a"), QStringLiteral("alpha"), QStringLiteral("192.168.10.10"), true),
        };
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QCOMPARE(findHost(QStringLiteral("on-b")).value(QStringLiteral("selected")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("off-a")).value(QStringLiteral("selected")).toBool(), true);
        QCOMPARE(mgr.hosts().at(0).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-a"));
        QCOMPARE(mgr.hosts().at(1).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("off-a"));
        QCOMPARE(mgr.hosts().at(2).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-b"));
        QCOMPARE(mgr.hosts().at(3).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("off-z"));

        // parseStatusReportJson sorting: Rank 0 (online) -> Rank 1 (SSH Ready: !online && reachable) -> Rank 2 (offline)
        UpdateManager statusMgr;
        statusMgr.setRepoRootOverride(tmp.path());
        statusMgr.setInstallerPathOverride(scriptPath);
        QVERIFY(statusMgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "e305de471234567890abcdef1234567890abcdef",
            "target_sunshine_short": "e305de47",
            "target_sunshine_version": "2026.1209.063122",
            "hosts": [
                {"uuid": "off-2", "name": "zebra-offline", "host_ip": "192.168.10.52", "reachable": false, "pq_tls_ok": false, "update_available": true, "error": "SSH connection timed out"},
                {"uuid": "ssh-2", "name": "delta-ssh", "host_ip": "192.168.10.32", "reachable": true, "pq_tls_ok": false, "update_available": true},
                {"uuid": "on-2", "name": "charlie-online", "host_ip": "192.168.10.22", "reachable": true, "pq_tls_ok": true, "update_available": false},
                {"uuid": "off-1", "name": "aardvark-offline", "host_ip": "192.168.10.51", "reachable": false, "pq_tls_ok": false, "update_available": true},
                {"uuid": "ssh-1", "name": "Bravo-ssh", "host_ip": "192.168.10.31", "reachable": true, "pq_tls_ok": false, "update_available": false},
                {"uuid": "on-1", "name": "alpha-online", "host_ip": "192.168.10.21", "reachable": true, "pq_tls_ok": true, "update_available": false}
            ],
            "client": {"update_available": false}
        })"));
        QCOMPARE(statusMgr.hosts().size(), 6);
        QCOMPARE(statusMgr.hosts().at(0).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-1"));
        QCOMPARE(statusMgr.hosts().at(1).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("on-2"));
        QCOMPARE(statusMgr.hosts().at(2).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("ssh-1"));
        QCOMPARE(statusMgr.hosts().at(3).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("ssh-2"));
        QCOMPARE(statusMgr.hosts().at(4).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("off-1"));
        QCOMPARE(statusMgr.hosts().at(5).toMap().value(QStringLiteral("uuid")).toString(), QStringLiteral("off-2"));

        // Offline hosts have selected=false and cannot be selected; SSH Ready and Online default to selected=true
        QCOMPARE(statusMgr.hosts().at(0).toMap().value(QStringLiteral("selected")).toBool(), true);
        QCOMPARE(statusMgr.hosts().at(2).toMap().value(QStringLiteral("selected")).toBool(), true);
        QCOMPARE(statusMgr.hosts().at(4).toMap().value(QStringLiteral("selected")).toBool(), false);
        QCOMPARE(statusMgr.hosts().at(5).toMap().value(QStringLiteral("selected")).toBool(), false);
        statusMgr.setHostSelected(QStringLiteral("off-1"), true);
        QCOMPARE(statusMgr.hosts().at(4).toMap().value(QStringLiteral("selected")).toBool(), false);

        // Only ssh-2 (not offline off-1 / off-2) counts toward outdatedHostCount / updateAvailable
        QCOMPARE(statusMgr.outdatedHostCount(), 1);
        QVERIFY(statusMgr.updateAvailable());

        // If all online/SSH-ready hosts are up-to-date and only offline hosts report update_available=true,
        // outdatedHostCount() == 0 and updateAvailable() == false
        UpdateManager onlyOfflineOutdated;
        onlyOfflineOutdated.setRepoRootOverride(tmp.path());
        onlyOfflineOutdated.setInstallerPathOverride(scriptPath);
        QVERIFY(onlyOfflineOutdated.parseStatusReportJson(R"({
            "hosts": [
                {"uuid": "on-1", "name": "online-ok", "host_ip": "192.168.10.21", "reachable": true, "pq_tls_ok": true, "update_available": false},
                {"uuid": "off-1", "name": "offline-outdated", "host_ip": "192.168.10.51", "reachable": false, "pq_tls_ok": false, "update_available": true}
            ],
            "client": {"update_available": false}
        })"));
        QCOMPARE(onlyOfflineOutdated.outdatedHostCount(), 0);
        QVERIFY(!onlyOfflineOutdated.updateAvailable());

        // Explicit startUpdate targeting only an offline host must reject without launching installer
        onlyOfflineOutdated.startUpdate(true, false, {QStringLiteral("off-1")}, false);
        QVERIFY(!onlyOfflineOutdated.updating());
        QVERIFY(!onlyOfflineOutdated.lastError().isEmpty());
        QVERIFY(!QFile::exists(argsLog));

        // startUpdate(true, false) with mixed hosts excludes offline hosts even when passed explicitly
        QSignalSpy doneSpy(&statusMgr, &UpdateManager::updateCompleted);
        statusMgr.startUpdate(true, false, {QStringLiteral("ssh-2"), QStringLiteral("off-1"), QStringLiteral("off-2")}, false);
        QTRY_COMPARE_WITH_TIMEOUT(doneSpy.count(), 1, 5000);
        QFile stdinFile(stdinLog);
        QVERIFY(stdinFile.open(QIODevice::ReadOnly));
        const QJsonArray sentArr = QJsonDocument::fromJson(stdinFile.readAll()).array();
        QCOMPARE(sentArr.size(), 1);
        QCOMPARE(sentArr.at(0).toObject().value(QStringLiteral("uuid")).toString(), QStringLiteral("ssh-2"));

        // QML UI checks: standard neutral "Offline" pill badge + "Offline" status label (not "Error"),
        // disabled unchecked checkbox, dimmed card, hidden probe error text, and OS+Offline badges on Windows
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr) {
            const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
            UpdateManager& qmlMgr = sharedQmlUpdateManager();
            qmlMgr.clearLogs();
            qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
            qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
            QVERIFY(qmlMgr.parseStatusReportJson(R"({
                "target_sunshine_commit": "e305de471234567890abcdef1234567890abcdef",
                "target_sunshine_short": "e305de47",
                "target_sunshine_version": "2026.1209.063122",
                "hosts": [
                    {
                        "uuid": "lin-on",
                        "name": "linux-online",
                        "host_ip": "192.168.10.21",
                        "host_os": "linux",
                        "reachable": true,
                        "pq_tls_ok": true,
                        "current_commit": "e305de471234567890abcdef1234567890abcdef",
                        "current_version": "2026.1209.063122",
                        "target_commit": "e305de471234567890abcdef1234567890abcdef",
                        "update_available": false
                    },
                    {
                        "uuid": "lin-ssh",
                        "name": "linux-ssh",
                        "host_ip": "192.168.10.31",
                        "host_os": "linux",
                        "reachable": true,
                        "pq_tls_ok": false,
                        "current_commit": "112233441234567890abcdef1234567890abcdef",
                        "current_version": "2026.1208.191005",
                        "target_commit": "e305de471234567890abcdef1234567890abcdef",
                        "update_available": true
                    },
                    {
                        "uuid": "lin-off",
                        "name": "linux-offline",
                        "host_ip": "192.168.10.51",
                        "host_os": "linux",
                        "reachable": false,
                        "pq_tls_ok": false,
                        "update_available": true,
                        "error": "ssh: connect to host 192.168.10.51 port 22: Operation timed out"
                    },
                    {
                        "uuid": "win-off",
                        "name": "windows-offline",
                        "host_ip": "192.168.10.52",
                        "host_os": "windows",
                        "reachable": false,
                        "pq_tls_ok": false,
                        "update_available": true,
                        "error": "connect timed out"
                    }
                ],
                "client": {"update_available": false}
            })"));

            std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
            QVERIFY(win != nullptr);
            QObject* dlg = win->property("fleetDialog").value<QObject*>();
            QVERIFY(dlg);
            QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
            QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);

            QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostCheckBox")).size(), 4, 2000);
            const QList<QObject*> checkBoxes = findQmlObjects(dlg, QStringLiteral("hostCheckBox"));
            const QList<QObject*> osBadges = findQmlObjects(dlg, QStringLiteral("hostOsBadge"));
            const QList<QObject*> offlineBadges = findQmlObjects(dlg, QStringLiteral("hostOfflineBadge"));
            const QList<QObject*> offlineBadgeLabels = findQmlObjects(dlg, QStringLiteral("hostOfflineBadgeLabel"));
            const QList<QObject*> onlineLabels = findQmlObjects(dlg, QStringLiteral("hostOnlineStatusLabel"));
            const QList<QObject*> statusLabels = findQmlObjects(dlg, QStringLiteral("hostStatusLabel"));
            const QList<QObject*> errLabels = findQmlObjects(dlg, QStringLiteral("hostErrorOrDeployLabel"));

            QCOMPARE(offlineBadges.size(), 4);
            QCOMPARE(statusLabels.size(), 4);
            QCOMPARE(errLabels.size(), 4);

            // Card 0: Linux Online
            QCOMPARE(checkBoxes.at(0)->property("enabled").toBool(), true);
            QCOMPARE(checkBoxes.at(0)->property("checked").toBool(), true);
            QCOMPARE(offlineBadges.at(0)->property("visible").toBool(), false);
            QCOMPARE(onlineLabels.at(0)->property("visible").toBool(), true);
            QCOMPARE(onlineLabels.at(0)->property("text").toString(), QStringLiteral("Online"));
            QCOMPARE(statusLabels.at(0)->property("text").toString(), QStringLiteral("Up to date"));

            // Card 1: Linux SSH Ready
            QCOMPARE(checkBoxes.at(1)->property("enabled").toBool(), true);
            QCOMPARE(checkBoxes.at(1)->property("checked").toBool(), true);
            QCOMPARE(offlineBadges.at(1)->property("visible").toBool(), false);
            QCOMPARE(onlineLabels.at(1)->property("visible").toBool(), true);
            QCOMPARE(onlineLabels.at(1)->property("text").toString(), QStringLiteral("SSH Ready"));
            QCOMPARE(statusLabels.at(1)->property("text").toString(), QStringLiteral("Update available"));

            // Card 2: Linux Offline (badge visible, checkbox disabled/unchecked, statusLabel="Offline", error hidden)
            QCOMPARE(checkBoxes.at(2)->property("enabled").toBool(), false);
            QCOMPARE(checkBoxes.at(2)->property("checked").toBool(), false);
            QCOMPARE(osBadges.at(2)->property("visible").toBool(), false);
            QCOMPARE(offlineBadges.at(2)->property("visible").toBool(), true);
            QCOMPARE(offlineBadgeLabels.at(2)->property("text").toString(), QStringLiteral("Offline"));
            QCOMPARE(onlineLabels.at(2)->property("visible").toBool(), false);
            QCOMPARE(statusLabels.at(2)->property("text").toString(), QStringLiteral("Offline"));
            QCOMPARE(errLabels.at(2)->property("visible").toBool(), false);

            // Card 3: Windows Offline (both hostOsBadge and hostOfflineBadge visible)
            QCOMPARE(checkBoxes.at(3)->property("enabled").toBool(), false);
            QCOMPARE(checkBoxes.at(3)->property("checked").toBool(), false);
            QCOMPARE(osBadges.at(3)->property("visible").toBool(), true);
            QCOMPARE(offlineBadges.at(3)->property("visible").toBool(), true);
            QCOMPARE(offlineBadgeLabels.at(3)->property("text").toString(), QStringLiteral("Offline"));
            QCOMPARE(onlineLabels.at(3)->property("visible").toBool(), false);
            QCOMPARE(statusLabels.at(3)->property("text").toString(), QStringLiteral("Offline"));
            QCOMPARE(errLabels.at(3)->property("visible").toBool(), false);

            // Verify card opacity dimming on offline cards
            QQuickItem* linOnCard = qobject_cast<QQuickItem*>(checkBoxes.at(0))->parentItem()->parentItem()->parentItem();
            QQuickItem* linOffCard = qobject_cast<QQuickItem*>(checkBoxes.at(2))->parentItem()->parentItem()->parentItem();
            QVERIFY(linOnCard != nullptr && linOffCard != nullptr);
            QCOMPARE(linOnCard->opacity(), 1.0);
            QVERIFY(linOffCard->opacity() < 0.8);

            // Verify selectedHostKeysList() excludes offline hosts
            QVariant keysRet;
            QVERIFY(QMetaObject::invokeMethod(dlg, "selectedHostKeysList", Q_RETURN_ARG(QVariant, keysRet)));
            const QStringList selectedKeys = keysRet.toStringList();
            QCOMPARE(selectedKeys, QStringList({QStringLiteral("lin-on"), QStringLiteral("lin-ssh")}));

            // Verify selectedTargetsHaveUpdate() ignores offline hosts when only offline host has update_available
            QVERIFY(qmlMgr.parseStatusReportJson(R"({
                "hosts": [
                    {"uuid": "lin-on", "name": "linux-online", "host_ip": "192.168.10.21", "reachable": true, "pq_tls_ok": true, "update_available": false},
                    {"uuid": "lin-off", "name": "linux-offline", "host_ip": "192.168.10.51", "reachable": false, "pq_tls_ok": false, "update_available": true}
                ],
                "client": {"update_available": false}
            })"));
            QVariant hasUpdateRet;
            QVERIFY(QMetaObject::invokeMethod(dlg, "selectedTargetsHaveUpdate", Q_RETURN_ARG(QVariant, hasUpdateRet)));
            QCOMPARE(hasUpdateRet.toBool(), false);

            QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
            QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
        }
    }

    void strictlyNewerCommitRelationControlsUpdateAvailable()
    {
        UpdateManager mgr;
        mgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        mgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));

        MockComputerManager cm;
        QVariantMap aheadHost;
        aheadHost.insert(QStringLiteral("uuid"), QStringLiteral("u-ahead"));
        aheadHost.insert(QStringLiteral("name"), QStringLiteral("host-ahead"));
        aheadHost.insert(QStringLiteral("hostIp"), QStringLiteral("192.168.10.21"));
        aheadHost.insert(QStringLiteral("online"), true);
        aheadHost.insert(QStringLiteral("paired"), true);
        aheadHost.insert(QStringLiteral("hostOs"), QStringLiteral("linux"));
        aheadHost.insert(QStringLiteral("currentCommit"), QStringLiteral("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"));
        aheadHost.insert(QStringLiteral("currentVersion"), QStringLiteral("0.1.2"));
        cm.hosts.append(aheadHost);
        mgr.setComputerManager(&cm);

        // Ahead, diverged, and unknown commits must never be forced to updateAvailable=true even if JSON claims true.
        // Legacy JSON without commit_relation must trust update_available=false instead of forcing true on hash mismatch.
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
            "target_sunshine_version": "0.1.2",
            "target_client_commit": "cccccccccccccccccccccccccccccccccccccccc",
            "target_client_version": "6.3.2",
            "hosts": [
                {
                    "uuid": "u-ahead",
                    "name": "host-ahead",
                    "host_ip": "192.168.10.21",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                    "current_version": "0.1.2",
                    "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                    "commit_relation": "ahead",
                    "update_available": true
                },
                {
                    "uuid": "u-diverged",
                    "name": "host-diverged",
                    "host_ip": "192.168.10.22",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "dddddddddddddddddddddddddddddddddddddddd",
                    "current_version": "0.1.2",
                    "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                    "commit_relation": "diverged",
                    "update_available": true
                },
                {
                    "uuid": "u-unknown",
                    "name": "host-unknown",
                    "host_ip": "192.168.10.23",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
                    "current_version": "0.1.2",
                    "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                    "commit_relation": "unknown",
                    "update_available": true
                },
                {
                    "uuid": "u-legacy-false",
                    "name": "host-legacy-false",
                    "host_ip": "192.168.10.24",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "ffffffffffffffffffffffffffffffffffffffff",
                    "current_version": "0.1.2",
                    "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                    "update_available": false
                },
                {
                    "uuid": "u-behind",
                    "name": "host-behind",
                    "host_ip": "192.168.10.25",
                    "reachable": true,
                    "service_active": true,
                    "pq_tls_ok": true,
                    "current_commit": "1111111111111111111111111111111111111111",
                    "current_version": "0.1.2",
                    "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                    "commit_relation": "behind",
                    "update_available": false
                }
            ],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "2222222222222222222222222222222222222222",
                "current_version": "6.3.2",
                "target_commit": "cccccccccccccccccccccccccccccccccccccccc",
                "target_version": "6.3.2",
                "commit_relation": "ahead",
                "update_available": true
            }
        })"));

        auto findHost = [&mgr](const QString& uuid) -> QVariantMap {
            for (const QVariant& v : mgr.hosts()) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("uuid")).toString() == uuid) {
                    return m;
                }
            }
            return {};
        };

        QCOMPARE(findHost(QStringLiteral("u-ahead")).value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("u-ahead")).value(QStringLiteral("commitRelation")).toString(), QStringLiteral("ahead"));
        QCOMPARE(findHost(QStringLiteral("u-diverged")).value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("u-unknown")).value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("u-legacy-false")).value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(findHost(QStringLiteral("u-behind")).value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("commitRelation")).toString(), QStringLiteral("ahead"));
        QCOMPARE(mgr.outdatedHostCount(), 1);

        // ComputerManager poll returning a different unclassified commit must clear updateAvailable instead of claiming true.
        QVariantMap changedHost = aheadHost;
        changedHost.insert(QStringLiteral("currentCommit"), QStringLiteral("3333333333333333333333333333333333333333"));
        cm.hosts[0] = changedHost;
        emit cm.computerStateChanged();
        QCoreApplication::processEvents();
        QVERIFY(!findHost(QStringLiteral("u-ahead")).contains(QStringLiteral("updateAvailable")));
        QVERIFY(!findHost(QStringLiteral("u-ahead")).contains(QStringLiteral("commitRelation")));

        // Client with equal commit and ahead protocol_commit_relation stays up to date.
        QVERIFY(mgr.parseStatusReportJson(R"({
            "target_client_commit": "cccccccccccccccccccccccccccccccccccccccc",
            "target_client_version": "6.3.2",
            "hosts": [],
            "client": {
                "installed_path": "/Applications/Moonlight Secure Desktop.app",
                "current_commit": "cccccccccccccccccccccccccccccccccccccccc",
                "current_version": "6.3.2",
                "current_protocol_commit": "9999999999999999999999999999999999999999",
                "target_commit": "cccccccccccccccccccccccccccccccccccccccc",
                "target_version": "6.3.2",
                "target_protocol_commit": "8888888888888888888888888888888888888888",
                "commit_relation": "equal",
                "protocol_commit_relation": "ahead",
                "update_available": true
            }
        })"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("protocolCommitRelation")).toString(), QStringLiteral("ahead"));

        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr) {
            const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
            UpdateManager& qmlMgr = sharedQmlUpdateManager();
            qmlMgr.clearLogs();
            qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
            qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
            QVERIFY(qmlMgr.parseStatusReportJson(R"({
                "target_sunshine_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                "target_client_commit": "cccccccccccccccccccccccccccccccccccccccc",
                "hosts": [
                    {"uuid": "u-a", "name": "host-ahead", "host_ip": "192.168.10.21", "reachable": true, "pq_tls_ok": true, "current_commit": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "commit_relation": "ahead", "update_available": false},
                    {"uuid": "u-d", "name": "host-diverged", "host_ip": "192.168.10.22", "reachable": true, "pq_tls_ok": true, "current_commit": "dddddddddddddddddddddddddddddddddddddddd", "target_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "commit_relation": "diverged", "update_available": false}
                ],
                "client": {"installed_path": "/Applications/Moonlight Secure Desktop.app", "current_commit": "2222222222222222222222222222222222222222", "target_commit": "cccccccccccccccccccccccccccccccccccccccc", "commit_relation": "ahead", "update_available": false}
            })"));
            std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
            QVERIFY(win != nullptr);
            QObject* dlg = win->property("fleetDialog").value<QObject*>();
            QVERIFY(dlg);
            QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
            QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);
            QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostStatusLabel")).size(), 2, 2000);
            const QList<QObject*> hostLabels = findQmlObjects(dlg, QStringLiteral("hostStatusLabel"));
            QCOMPARE(hostLabels.at(0)->property("text").toString(), QStringLiteral("Ahead"));
            QCOMPARE(hostLabels.at(1)->property("text").toString(), QStringLiteral("Diverged"));
            QObject* clientLabel = dlg->findChild<QObject*>(QStringLiteral("clientStatusLabel"));
            QVERIFY(clientLabel != nullptr);
            QCOMPARE(clientLabel->property("text").toString(), QStringLiteral("Ahead"));
            QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
            QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
        }
    }

    void skippedHostShowsWarningNotError()
    {
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
            QSKIP("needs a QGuiApplication");
        }
        const QString guiDir = testSourceRoot() + QStringLiteral("/app/gui");
        UpdateManager& qmlMgr = sharedQmlUpdateManager();
        qmlMgr.clearLogs();
        qmlMgr.setRepoRootOverride(QStringLiteral("/nonexistent/repo"));
        qmlMgr.setInstallerPathOverride(QStringLiteral("/nonexistent/sds-installer"));
        QVERIFY(qmlMgr.parseStatusReportJson(R"({
            "target_sunshine_commit": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "target_sunshine_short": "bbbbbbbb",
            "hosts": [
                {"uuid": "u-skip", "name": "host-skip", "host_ip": "192.168.10.30", "reachable": true, "pq_tls_ok": true, "current_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "target_commit": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "update_available": true},
                {"uuid": "u-fail", "name": "host-fail", "host_ip": "192.168.10.31", "reachable": true, "pq_tls_ok": true, "current_commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "target_commit": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "update_available": true}
            ],
            "client": {"current_commit": "cccccccccccccccccccccccccccccccccccccccc", "target_commit": "cccccccccccccccccccccccccccccccccccccccc", "update_available": false}
        })"));

        auto findHost = [&](const QString& uuid) -> QVariantMap {
            for (const QVariant& v : qmlMgr.hosts()) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("uuid")).toString() == uuid) {
                    return m;
                }
            }
            return {};
        };

        // Progress event with status=warn and host_result.status=skipped carries reason in error field.
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"deploy-host","target":"u-skip","status":"warn","progress_pct":100,"message":"No signed release published yet","host_result":{"uuid":"u-skip","name":"host-skip","host_ip":"192.168.10.30","status":"skipped","error":"No signed release published yet","pq_tls_verified":true,"rolled_back":false}})"));
        QCOMPARE(findHost(QStringLiteral("u-skip")).value(QStringLiteral("deployStatus")).toString(), QStringLiteral("skipped"));
        QCOMPARE(findHost(QStringLiteral("u-skip")).value(QStringLiteral("deployProgress")).toInt(), 100);
        QVERIFY(findHost(QStringLiteral("u-skip")).value(QStringLiteral("error")).toString().isEmpty());
        QCOMPARE(findHost(QStringLiteral("u-skip")).value(QStringLiteral("deployMessage")).toString(),
                 QStringLiteral("No signed release published yet"));

        // Skipped is terminal: a later non-terminal event must not clobber it.
        QVERIFY(qmlMgr.processNdjsonLine(R"({"phase":"deploy-host","target":"u-skip","status":"running","progress_pct":50,"message":"Stale event"})"));
        QCOMPARE(findHost(QStringLiteral("u-skip")).value(QStringLiteral("deployStatus")).toString(), QStringLiteral("skipped"));
        QCOMPARE(findHost(QStringLiteral("u-skip")).value(QStringLiteral("deployMessage")).toString(),
                 QStringLiteral("No signed release published yet"));

        // final_result keeps skipped reason out of error while preserving real errors for failed hosts.
        QVERIFY(qmlMgr.processNdjsonLine(R"({"type":"final_result","result":{"ok":false,"summary":"Fleet update finished","errors":["SSH failed"],"host_results":[{"uuid":"u-skip","status":"skipped","error":"No signed release published yet","pq_tls_verified":true},{"uuid":"u-fail","status":"failed","error":"SSH failed","pq_tls_verified":false}]}})"));
        QVERIFY(findHost(QStringLiteral("u-skip")).value(QStringLiteral("error")).toString().isEmpty());
        QCOMPARE(findHost(QStringLiteral("u-skip")).value(QStringLiteral("deployMessage")).toString(),
                 QStringLiteral("No signed release published yet"));
        QCOMPARE(findHost(QStringLiteral("u-fail")).value(QStringLiteral("error")).toString(),
                 QStringLiteral("SSH failed"));

        std::unique_ptr<QObject> win = createFleetDialogWindow(sharedQmlEngine(), guiDir);
        QVERIFY(win != nullptr);
        QObject* dlg = win->property("fleetDialog").value<QObject*>();
        QVERIFY(dlg);
        QVERIFY(QMetaObject::invokeMethod(dlg, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 3000);

        const QColor warnColor = dlg->property("warnColor").value<QColor>();
        const QColor dangerColor = dlg->property("dangerColor").value<QColor>();

        QTRY_COMPARE_WITH_TIMEOUT(findQmlObjects(dlg, QStringLiteral("hostStatusLabel")).size(), 2, 2000);
        const QList<QObject*> statusLabels = findQmlObjects(dlg, QStringLiteral("hostStatusLabel"));
        const QList<QObject*> badges = findQmlObjects(dlg, QStringLiteral("hostDeployStatusLabel"));
        const QList<QObject*> rings = findQmlObjects(dlg, QStringLiteral("hostProgressRing"));
        const QList<QObject*> messages = findQmlObjects(dlg, QStringLiteral("hostErrorOrDeployLabel"));
        QCOMPARE(badges.size(), 2);
        QCOMPARE(rings.size(), 2);
        QCOMPARE(messages.size(), 2);

        const int skipIdx = (badges.at(0)->property("text").toString() == QStringLiteral("SKIPPED")) ? 0 : 1;
        const int failIdx = 1 - skipIdx;

        QCOMPARE(statusLabels.at(skipIdx)->property("text").toString(), QStringLiteral("Update available"));
        QCOMPARE(badges.at(skipIdx)->property("text").toString(), QStringLiteral("SKIPPED"));
        QCOMPARE(badges.at(skipIdx)->property("color").value<QColor>(), warnColor);
        QCOMPARE(rings.at(skipIdx)->property("fillColor").value<QColor>(), warnColor);
        QCOMPARE(messages.at(skipIdx)->property("text").toString(), QStringLiteral("No signed release published yet"));
        QCOMPARE(messages.at(skipIdx)->property("color").value<QColor>(), warnColor);

        QCOMPARE(statusLabels.at(failIdx)->property("text").toString(), QStringLiteral("Error"));
        QCOMPARE(badges.at(failIdx)->property("text").toString(), QStringLiteral("FAILED"));
        QCOMPARE(badges.at(failIdx)->property("color").value<QColor>(), dangerColor);
        QCOMPARE(rings.at(failIdx)->property("fillColor").value<QColor>(), dangerColor);
        QCOMPARE(messages.at(failIdx)->property("color").value<QColor>(), dangerColor);

        QVERIFY(QMetaObject::invokeMethod(dlg, "close"));
        QTRY_VERIFY_WITH_TIMEOUT(!dlg->property("opened").toBool(), 3000);
    }
};

int runUpdateManagerTests(int argc, char** argv)
{
    TestUpdateManager tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_updatemanager.moc"
