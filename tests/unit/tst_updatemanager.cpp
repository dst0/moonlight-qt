#include "backend/updatemanager.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

namespace {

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

} // namespace

class TestUpdateManager : public QObject
{
    Q_OBJECT

private slots:
    void validatorsRejectUnsafeInputs()
    {
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("host-a")));
        QVERIFY(UpdateManager::isSafeSshTarget(QStringLiteral("user@192.168.10.16")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("host:22")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("user@host-a:22")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("-oProxyCommand=sh")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("user@-oProxyCommand=sh")));
        QVERIFY(!UpdateManager::isSafeSshTarget(QStringLiteral("@")));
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

        QVERIFY(UpdateManager::isSafeCommitHex(QStringLiteral("49339115")));
        QVERIFY(UpdateManager::isSafeCommitHex(QStringLiteral("04c50f7b93c1a7e51b7ff0d6ee1a1919721444b2")));
        QVERIFY(UpdateManager::commitsMatch(QStringLiteral("49339115"), QStringLiteral("49339115ABCDEF01")));
        QVERIFY(!UpdateManager::commitsMatch(QStringLiteral("49339115"), QStringLiteral("deadbeef0000")));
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
        QVERIFY(root.mkpath(QStringLiteral("wt/moonlight-fleet-update")));

        QFile forks(root.filePath(QStringLiteral("FORKS.md")));
        QVERIFY(forks.open(QIODevice::WriteOnly));
        forks.write("forks\n");
        forks.close();

        QFile cargo(root.filePath(QStringLiteral("installer/Cargo.toml")));
        QVERIFY(cargo.open(QIODevice::WriteOnly));
        cargo.write("[package]\nname = \"sds-installer\"\n");
        cargo.close();

        const QString fakeBin = root.filePath(QStringLiteral("installer/target/release/sds-installer"));
        QFile bin(fakeBin);
        QVERIFY(bin.open(QIODevice::WriteOnly));
        bin.write("#!/bin/sh\nexit 0\n");
        bin.close();
        QVERIFY(bin.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        const QString wtPath = root.filePath(QStringLiteral("wt/moonlight-fleet-update"));
        const QString resolvedRoot = UpdateManager::resolveRepoRoot(wtPath);
        QCOMPARE(QFileInfo(resolvedRoot).canonicalFilePath(), QFileInfo(tmp.path()).canonicalFilePath());

        const QString resolvedBin = UpdateManager::resolveInstallerExecutable(QString(), resolvedRoot, false);
        QCOMPARE(QFileInfo(resolvedBin).canonicalFilePath(), QFileInfo(fakeBin).canonicalFilePath());
    }

    void mergesComputerManagerAndStatusReportAndStreamsNdjson()
    {
        UpdateManager mgr;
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

    void executesFakeInstallerProcessForStatusAndUpdate()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QDir dir(tmp.path());
        QVERIFY(dir.mkpath(QStringLiteral("sunshine")));
        QVERIFY(dir.mkpath(QStringLiteral("installer")));
        QFile forks(dir.filePath(QStringLiteral("FORKS.md")));
        QVERIFY(forks.open(QIODevice::WriteOnly));
        forks.write("forks\n");
        forks.close();
        QFile cargo(dir.filePath(QStringLiteral("installer/Cargo.toml")));
        QVERIFY(cargo.open(QIODevice::WriteOnly));
        cargo.write("[package]\nname = \"sds-installer\"\n");
        cargo.close();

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
        QVERIFY(dir.mkpath(QStringLiteral("sunshine")));
        QVERIFY(dir.mkpath(QStringLiteral("installer")));
        QFile forks(dir.filePath(QStringLiteral("FORKS.md")));
        QVERIFY(forks.open(QIODevice::WriteOnly));
        forks.write("forks\n");
        forks.close();
        QFile cargo(dir.filePath(QStringLiteral("installer/Cargo.toml")));
        QVERIFY(cargo.open(QIODevice::WriteOnly));
        cargo.write("[package]\nname = \"sds-installer\"\n");
        cargo.close();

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
                {"uuid": "u1", "name": "host1", "host_ip": "192.168.10.10", "update_available": true},
                {"uuid": "u2", "name": "host2", "host_ip": "192.168.10.11", "update_available": true}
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
        QVERIFY(dir.mkpath(QStringLiteral("sunshine")));
        QVERIFY(dir.mkpath(QStringLiteral("installer")));
        QFile forks(dir.filePath(QStringLiteral("FORKS.md")));
        QVERIFY(forks.open(QIODevice::WriteOnly));
        forks.write("forks\n");
        forks.close();
        QFile cargo(dir.filePath(QStringLiteral("installer/Cargo.toml")));
        QVERIFY(cargo.open(QIODevice::WriteOnly));
        cargo.write("[package]\nname = \"sds-installer\"\n");
        cargo.close();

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
        QVERIFY(dir.mkpath(QStringLiteral("sunshine")));
        QVERIFY(dir.mkpath(QStringLiteral("installer")));
        QFile forks(dir.filePath(QStringLiteral("FORKS.md")));
        QVERIFY(forks.open(QIODevice::WriteOnly));
        forks.write("forks\n");
        forks.close();
        QFile cargo(dir.filePath(QStringLiteral("installer/Cargo.toml")));
        QVERIFY(cargo.open(QIODevice::WriteOnly));
        cargo.write("[package]\nname = \"sds-installer\"\n");
        cargo.close();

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

        // Failed final_result must keep updateAvailable=true
        QVERIFY(mgr.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":false,"dry_run":false,"summary":"Client swap failed","host_results":[],"client_swap_spawned":false,"errors":["swap failed"]}})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), true);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("04c50f7b"));

        // restarting_client updates commit and clears updateAvailable
        QSignalSpy restartSpy(&mgr, &UpdateManager::restartingForClientUpdate);
        QVERIFY(mgr.processNdjsonLine(
            R"({"timestamp_unix":2,"phase":"client-swap","target":"client","status":"restarting_client","progress_pct":98,"message":"Restarting client..."})"));
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("cafe1234"));
        QTRY_COMPARE_WITH_TIMEOUT(restartSpy.count(), 1, 2000);

        // final_result with ok=true and client_swap_spawned=true also updates commit & clears updateAvailable
        UpdateManager mgr2;
        QVERIFY(mgr2.parseStatusReportJson(statusJson));
        QVERIFY(mgr2.processNdjsonLine(
            R"({"type":"final_result","result":{"ok":true,"dry_run":false,"summary":"Updated client","host_results":[],"client_swap_spawned":true,"errors":[]}})"));
        QCOMPARE(mgr2.clientStatus().value(QStringLiteral("updateAvailable")).toBool(), false);
        QCOMPARE(mgr2.clientStatus().value(QStringLiteral("currentCommitShort")).toString(), QStringLiteral("cafe1234"));
    }
};

int runUpdateManagerTests(int argc, char** argv)
{
    TestUpdateManager tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_updatemanager.moc"
