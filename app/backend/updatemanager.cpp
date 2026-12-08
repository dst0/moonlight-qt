#include "updatemanager.h"
#include "startuphardening.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QMetaObject>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>

namespace {

constexpr int kMaxLogLines = 300;
constexpr int kLaunchctlTimeoutMs = 1500;

bool allowEnvOverrides()
{
#ifdef QT_TESTCASE_BUILDDIR
    return true;
#else
    return !StartupHardening::runningFromMacBundle();
#endif
}

bool isWorkspaceRootDir(const QDir& dir)
{
    return QFileInfo::exists(dir.filePath(QStringLiteral("FORKS.md"))) &&
           QFileInfo(dir.filePath(QStringLiteral("sunshine"))).isDir() &&
           QFileInfo::exists(dir.filePath(QStringLiteral("installer/Cargo.toml")));
}

QString climbToWorkspaceRoot(const QString& startPath)
{
    if (startPath.trimmed().isEmpty()) {
        return {};
    }
    QFileInfo startInfo(startPath);
    QDir cur(startInfo.isDir() ? startInfo.absoluteFilePath() : startInfo.absolutePath());
    for (int depth = 0; depth < 8; ++depth) {
        if (isWorkspaceRootDir(cur)) {
            return cur.canonicalPath().isEmpty() ? cur.absolutePath() : cur.canonicalPath();
        }
        // If located under wt/<name>, check enclosing workspace root too
        QDir parent = cur;
        if (parent.cdUp() && parent.dirName() == QStringLiteral("wt") && parent.cdUp()) {
            if (isWorkspaceRootDir(parent)) {
                return parent.canonicalPath().isEmpty() ? parent.absolutePath() : parent.canonicalPath();
            }
        }
        if (!cur.cdUp()) {
            break;
        }
    }
    return {};
}

QString readJsonString(const QJsonObject& obj, const char* key)
{
    const QJsonValue val = obj.value(QLatin1String(key));
    return val.isString() ? val.toString() : QString();
}

bool hostMatchesSelectedKeys(const QVariantMap& host, const QStringList& selectedKeys, const QString& primaryKey)
{
    const QString uuid = host.value(QStringLiteral("uuid")).toString();
    const QString ip = host.value(QStringLiteral("hostIp")).toString();
    const QString name = host.value(QStringLiteral("name")).toString();
    return selectedKeys.contains(primaryKey) ||
           (!uuid.isEmpty() && selectedKeys.contains(uuid)) ||
           (!ip.isEmpty() && selectedKeys.contains(ip)) ||
           (!name.isEmpty() && selectedKeys.contains(name));
}

} // namespace

UpdateManager::UpdateManager(QObject* parent)
    : QObject(parent)
{
    refreshToolchainPaths();
}

UpdateManager::~UpdateManager()
{
    if (m_StatusProcess) {
        m_StatusProcess->kill();
        m_StatusProcess->waitForFinished(1000);
    }
    if (m_UpdateProcess) {
        m_UpdateProcess->kill();
        m_UpdateProcess->waitForFinished(1000);
    }
    if (m_SaveHostProcess) {
        m_SaveHostProcess->kill();
        m_SaveHostProcess->waitForFinished(1000);
    }
}

void UpdateManager::stopProcessSafely(QProcess*& proc)
{
    if (!proc) {
        return;
    }
    QProcess* stale = proc;
    proc = nullptr;
    stale->disconnect(nullptr, nullptr, nullptr, nullptr);
    if (stale->state() != QProcess::NotRunning) {
        stale->kill();
        stale->waitForFinished(500);
    }
    stale->deleteLater();
}

void UpdateManager::setComputerManager(QObject* computerManager)
{
    if (m_ComputerManager == computerManager) {
        return;
    }
    if (m_ComputerManager) {
        disconnect(m_ComputerManager.data(), nullptr, this, nullptr);
    }
    m_ComputerManager = computerManager;
    if (m_ComputerManager) {
        const QMetaObject* srcMeta = m_ComputerManager->metaObject();
        const int slotIdx = metaObject()->indexOfSlot("onComputerStateChanged()");
        if (slotIdx >= 0) {
            for (int i = 0; i < srcMeta->methodCount(); ++i) {
                const QMetaMethod mm = srcMeta->method(i);
                if (mm.methodType() == QMetaMethod::Signal && mm.name() == QByteArrayLiteral("computerStateChanged")) {
                    QMetaObject::connect(m_ComputerManager.data(), i, this, slotIdx, Qt::QueuedConnection);
                    break;
                }
            }
        }
        refreshKnownHostsFromComputerManager();
    }
}

void UpdateManager::initialize(QObject* computerManager)
{
    setComputerManager(computerManager);
    if (!m_Checking && !m_Updating) {
        checkForUpdates();
    }
}

bool UpdateManager::updateAvailable() const
{
    if (m_ClientStatus.value(QStringLiteral("updateAvailable")).toBool()) {
        return true;
    }
    for (const QVariant& item : m_Hosts) {
        if (item.toMap().value(QStringLiteral("updateAvailable")).toBool()) {
            return true;
        }
    }
    return false;
}

int UpdateManager::outdatedHostCount() const
{
    int count = 0;
    for (const QVariant& item : m_Hosts) {
        if (item.toMap().value(QStringLiteral("updateAvailable")).toBool()) {
            ++count;
        }
    }
    return count;
}

bool UpdateManager::hasRunningStream() const
{
    if (m_ActiveStreamOverride >= 0) {
        return m_ActiveStreamOverride > 0;
    }
    for (const QVariant& item : m_Hosts) {
        if (item.toMap().value(QStringLiteral("streaming")).toBool()) {
            return true;
        }
    }
    return false;
}

void UpdateManager::setInstallerPathOverride(const QString& path)
{
    m_InstallerOverride = path.trimmed();
    refreshToolchainPaths();
    emit stateChanged();
}

void UpdateManager::setRepoRootOverride(const QString& path)
{
    m_RepoRootOverride = path.trimmed();
    refreshToolchainPaths();
    emit stateChanged();
}

void UpdateManager::setActiveStreamOverrideForTest(int count)
{
    m_ActiveStreamOverride = count;
    emit stateChanged();
}

void UpdateManager::refreshToolchainPaths()
{
    m_RepoRoot = resolveRepoRoot(m_RepoRootOverride);
    m_InstallerPath = resolveInstallerExecutable(m_InstallerOverride, m_RepoRoot);
}

QString UpdateManager::resolveRepoRoot(const QString& overrideRoot, const QString& startDir)
{
    if (!overrideRoot.trimmed().isEmpty()) {
        const QString found = climbToWorkspaceRoot(overrideRoot.trimmed());
        if (!found.isEmpty()) {
            return found;
        }
    }

    if (allowEnvOverrides()) {
        const QString envRoot = qEnvironmentVariable("SDS_REPO_ROOT").trimmed();
        if (!envRoot.isEmpty()) {
            const QString found = climbToWorkspaceRoot(envRoot);
            if (!found.isEmpty()) {
                return found;
            }
        }
    }

    for (const QString& probe : {
             startDir.trimmed(),
             QDir::currentPath(),
             QCoreApplication::applicationDirPath(),
         }) {
        const QString found = climbToWorkspaceRoot(probe);
        if (!found.isEmpty()) {
            return found;
        }
    }

    // Bounded depth-2 scan under standard developer checkout directories when launched from Finder (/Applications)
    const QString home = QDir::homePath();
    for (const QString& baseName : {
             QStringLiteral("dev"),
             QStringLiteral("src"),
             QStringLiteral("Projects"),
             QStringLiteral("code"),
             QStringLiteral("workspace"),
         }) {
        const QDir baseDir(home + QLatin1Char('/') + baseName);
        if (!baseDir.exists()) {
            continue;
        }
        const QFileInfoList children = baseDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo& child : children) {
            const QDir childDir(child.absoluteFilePath());
            if (isWorkspaceRootDir(childDir)) {
                return childDir.canonicalPath().isEmpty()
                    ? childDir.absolutePath()
                    : childDir.canonicalPath();
            }
            const QFileInfoList nested = childDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo& sub : nested) {
                const QDir subDir(sub.absoluteFilePath());
                if (isWorkspaceRootDir(subDir)) {
                    return subDir.canonicalPath().isEmpty()
                        ? subDir.absolutePath()
                        : subDir.canonicalPath();
                }
            }
        }
    }
    return {};
}

QString UpdateManager::detectMacAppBundleFromExecutable(const QString& executablePath)
{
    if (!StartupHardening::isMacBundleExecutablePath(executablePath)) {
        return {};
    }
    const QFileInfo exe(executablePath);
    QDir bundleDir = exe.dir();
    if (!bundleDir.cdUp() || !bundleDir.cdUp()) {
        return {};
    }
    const QString canonical = bundleDir.canonicalPath();
    return canonical.isEmpty() ? bundleDir.absolutePath() : canonical;
}

QString UpdateManager::detectCurrentMacAppBundlePath()
{
#ifdef Q_OS_DARWIN
    if (!StartupHardening::runningFromMacBundle()) {
        return {};
    }
    const QString exePath = QCoreApplication::applicationFilePath();
    if (exePath.isEmpty()) {
        return {};
    }
    const QString canonicalExe = QFileInfo(exePath).canonicalFilePath();
    return detectMacAppBundleFromExecutable(canonicalExe.isEmpty() ? exePath : canonicalExe);
#else
    return {};
#endif
}

QString UpdateManager::resolveInstallerExecutable(const QString& overridePath,
                                                  const QString& repoRoot,
                                                  bool includeSystemLocations)
{
    auto isRunnable = [](const QString& path) -> bool {
        if (path.isEmpty()) {
            return false;
        }
        const QFileInfo fi(path);
        return fi.exists() && fi.isFile() && fi.isExecutable();
    };

    if (!overridePath.trimmed().isEmpty()) {
        const QFileInfo fi(overridePath.trimmed());
        if (isRunnable(fi.absoluteFilePath())) {
            return fi.absoluteFilePath();
        }
    }

    if (includeSystemLocations && allowEnvOverrides()) {
        const QString envBin = qEnvironmentVariable("SDS_INSTALLER_BIN").trimmed();
        if (isRunnable(envBin)) {
            return QFileInfo(envBin).absoluteFilePath();
        }
    }

    QStringList candidates;
    if (includeSystemLocations) {
        const QString appDir = QCoreApplication::applicationDirPath();
        if (!appDir.isEmpty()) {
            candidates.append(QDir::cleanPath(
                appDir + QStringLiteral("/../../../Secure Desktop Stream Installer.app/Contents/MacOS/sds-installer")));
            candidates.append(QDir::cleanPath(appDir + QStringLiteral("/sds-installer")));
        }
        candidates.append(QDir::homePath() +
                          QStringLiteral("/Applications/Secure Desktop Stream Installer.app/Contents/MacOS/sds-installer"));
        candidates.append(QStringLiteral("/Applications/Secure Desktop Stream Installer.app/Contents/MacOS/sds-installer"));
    }
    if (!repoRoot.isEmpty()) {
        candidates.append(repoRoot + QStringLiteral("/installer/target/release/sds-installer"));
        candidates.append(repoRoot + QStringLiteral("/installer/target/debug/sds-installer"));
    }

    for (const QString& cand : candidates) {
        if (isRunnable(cand)) {
            return QFileInfo(cand).absoluteFilePath();
        }
    }

    if (!includeSystemLocations) {
        return {};
    }

    const QStringList pathDirs = {
        QStringLiteral("/opt/homebrew/bin"),
        QStringLiteral("/usr/local/bin"),
        QDir::homePath() + QStringLiteral("/.cargo/bin"),
        QStringLiteral("/usr/bin"),
        QStringLiteral("/bin"),
    };
    return QStandardPaths::findExecutable(QStringLiteral("sds-installer"), pathDirs);
}

QProcessEnvironment UpdateManager::buildCleanProcessEnvironment()
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QString home = QDir::homePath();
    const QStringList preferred = {
        QStringLiteral("/opt/homebrew/bin"),
        QStringLiteral("/usr/local/bin"),
        home + QStringLiteral("/.cargo/bin"),
        QStringLiteral("/usr/bin"),
        QStringLiteral("/bin"),
        QStringLiteral("/usr/sbin"),
        QStringLiteral("/sbin"),
    };
    QStringList merged = preferred;
    const QString existingPath = env.value(QStringLiteral("PATH"));
    if (!existingPath.isEmpty()) {
        for (const QString& seg : existingPath.split(QLatin1Char(':'))) {
            if (!seg.isEmpty() && !merged.contains(seg)) {
                merged.append(seg);
            }
        }
    }
    env.insert(QStringLiteral("PATH"), merged.join(QLatin1Char(':')));

#ifdef Q_OS_DARWIN
    if (env.value(QStringLiteral("SSH_AUTH_SOCK")).trimmed().isEmpty()) {
        QProcess launchctl;
        launchctl.start(QStringLiteral("/bin/launchctl"),
                        {QStringLiteral("getenv"), QStringLiteral("SSH_AUTH_SOCK")});
        if (launchctl.waitForFinished(kLaunchctlTimeoutMs) && launchctl.exitCode() == 0) {
            const QString sock = QString::fromUtf8(launchctl.readAllStandardOutput()).trimmed();
            if (!sock.isEmpty()) {
                env.insert(QStringLiteral("SSH_AUTH_SOCK"), sock);
            }
        }
    }
#endif
    return env;
}

bool UpdateManager::isSafeSshTarget(const QString& target)
{
    const QString trimmed = target.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 128 || trimmed.startsWith(QLatin1Char('-'))) {
        return false;
    }
    auto isUserChar = [](ushort u) -> bool {
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
               (u >= '0' && u <= '9') || u == '.' || u == '_' || u == '-';
    };
    const qsizetype atCount = trimmed.count(QLatin1Char('@'));
    if (atCount > 1) {
        return false;
    }
    QString hostPart = trimmed;
    if (atCount == 1) {
        const qsizetype atIdx = trimmed.indexOf(QLatin1Char('@'));
        const QString userPart = trimmed.left(atIdx);
        hostPart = trimmed.mid(atIdx + 1);
        if (userPart.isEmpty() || userPart.startsWith(QLatin1Char('-'))) {
            return false;
        }
        for (const QChar c : userPart) {
            if (!isUserChar(c.unicode())) {
                return false;
            }
        }
    }
    if (hostPart.isEmpty() || hostPart.contains(QLatin1Char(':')) ||
        hostPart.startsWith(QLatin1Char('-')) || hostPart.startsWith(QLatin1Char('.')) ||
        hostPart.endsWith(QLatin1Char('.')) || hostPart.contains(QStringLiteral(".."))) {
        return false;
    }
    for (const QChar c : hostPart) {
        if (!isUserChar(c.unicode())) {
            return false;
        }
    }
    return true;
}

bool UpdateManager::isSafeCommitHex(const QString& commit)
{
    const QString trimmed = commit.trimmed();
    if (trimmed.size() < 7 || trimmed.size() > 64) {
        return false;
    }
    for (const QChar c : trimmed) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F'))) {
            return false;
        }
    }
    return true;
}

bool UpdateManager::isSafeVersionToken(const QString& version)
{
    const QString trimmed = version.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 64) {
        return false;
    }
    for (const QChar c : trimmed) {
        const ushort u = c.unicode();
        if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
              (u >= '0' && u <= '9') || u == '.' || u == '+' || u == '_' || u == '-')) {
            return false;
        }
    }
    return true;
}

bool UpdateManager::isSafeHostIpOrName(const QString& host)
{
    const QString trimmed = host.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 128 || trimmed.startsWith(QLatin1Char('-')) ||
        trimmed.contains(QStringLiteral(".."))) {
        return false;
    }
    for (const QChar c : trimmed) {
        const ushort u = c.unicode();
        if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
              (u >= '0' && u <= '9') || u == '.' || u == '-' || u == ':')) {
            return false;
        }
    }
    return true;
}

bool UpdateManager::isSafeUuid(const QString& uuid)
{
    const QString trimmed = uuid.trimmed();
    if (trimmed.isEmpty()) {
        return true; // optional empty UUID for SSH-inferred hosts
    }
    if (trimmed.size() > 64 || trimmed.startsWith(QLatin1Char('-'))) {
        return false;
    }
    for (const QChar c : trimmed) {
        const ushort u = c.unicode();
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') ||
                        (u >= 'A' && u <= 'F') || u == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool UpdateManager::commitsMatch(const QString& a, const QString& b)
{
    if (!isSafeCommitHex(a) || !isSafeCommitHex(b)) {
        return false;
    }
    const QString al = a.trimmed().toLower();
    const QString bl = b.trimmed().toLower();
    return al.size() >= bl.size() ? al.startsWith(bl) : bl.startsWith(al);
}

QString UpdateManager::shortCommit(const QString& commit)
{
    const QString trimmed = commit.trimmed();
    return trimmed.left(qMin<qsizetype>(8, trimmed.size())).toLower();
}

QString UpdateManager::hostPrimaryKey(const QVariantMap& host)
{
    const QString uuid = host.value(QStringLiteral("uuid")).toString().trimmed();
    if (!uuid.isEmpty()) {
        return uuid;
    }
    const QString ip = host.value(QStringLiteral("hostIp")).toString().trimmed();
    if (!ip.isEmpty()) {
        return ip;
    }
    return host.value(QStringLiteral("name")).toString().trimmed();
}

int UpdateManager::findHostIndexByKey(const QString& key) const
{
    const QString k = key.trimmed();
    if (k.isEmpty()) {
        return -1;
    }
    for (int i = 0; i < m_Hosts.size(); ++i) {
        const QVariantMap map = m_Hosts.at(i).toMap();
        if (map.value(QStringLiteral("uuid")).toString() == k ||
            map.value(QStringLiteral("hostIp")).toString() == k ||
            map.value(QStringLiteral("sshTarget")).toString() == k ||
            map.value(QStringLiteral("name")).toString() == k) {
            return i;
        }
    }
    return -1;
}

void UpdateManager::refreshKnownHostsFromComputerManager(bool preserveAuthoritativeCommits)
{
    if (!m_ComputerManager) {
        return;
    }

    QVariantList snapshot;
    const bool invoked = QMetaObject::invokeMethod(
        m_ComputerManager.data(),
        "sdsFleetHosts",
        Qt::DirectConnection,
        Q_RETURN_ARG(QVariantList, snapshot));
    if (!invoked) {
        return;
    }

    QVariantList updated = m_Hosts;
    QSet<QString> seenSnapshotUuids;

    auto findIndex = [&updated](const QString& uuid, const QString& ip, const QString& name) -> int {
        for (int i = 0; i < updated.size(); ++i) {
            const QVariantMap m = updated.at(i).toMap();
            const QString mUuid = m.value(QStringLiteral("uuid")).toString();
            const QString mIp = m.value(QStringLiteral("hostIp")).toString();
            const QString mName = m.value(QStringLiteral("name")).toString();
            if ((!uuid.isEmpty() && mUuid == uuid) ||
                (!ip.isEmpty() && mIp == ip) ||
                (!name.isEmpty() && mName.compare(name, Qt::CaseInsensitive) == 0)) {
                return i;
            }
        }
        return -1;
    };

    for (const QVariant& snapVar : std::as_const(snapshot)) {
        const QVariantMap snap = snapVar.toMap();
        const QString uuid = snap.value(QStringLiteral("uuid")).toString();
        const QString ip = snap.value(QStringLiteral("hostIp")).toString().trimmed();
        const QString name = snap.value(QStringLiteral("name")).toString();
        if (ip.isEmpty()) {
            continue;
        }
        if (!uuid.isEmpty()) {
            seenSnapshotUuids.insert(uuid);
        }

        const int idx = findIndex(uuid, ip, name);
        QVariantMap entry = idx >= 0 ? updated.at(idx).toMap() : QVariantMap();
        entry.insert(QStringLiteral("uuid"), uuid);
        entry.insert(QStringLiteral("name"), name);
        entry.insert(QStringLiteral("hostIp"), ip);
        entry.insert(QStringLiteral("httpsPort"), snap.value(QStringLiteral("httpsPort"), 47984).toInt());
        entry.insert(QStringLiteral("fromComputerManager"), true);
        const QString certSha = snap.value(QStringLiteral("pinnedCertSha256")).toString();
        if (!certSha.isEmpty()) {
            entry.insert(QStringLiteral("pinnedCertSha256"), certSha);
        }
        entry.insert(QStringLiteral("online"), snap.value(QStringLiteral("online")).toBool());
        entry.insert(QStringLiteral("paired"), snap.value(QStringLiteral("paired")).toBool());
        entry.insert(QStringLiteral("streaming"), snap.value(QStringLiteral("streaming")).toBool());

        const QString buildCommit = snap.value(QStringLiteral("currentCommit")).toString().trimmed().toLower();
        const QString existingCommit = entry.value(QStringLiteral("currentCommit")).toString();
        const QString deployedCommit = entry.value(QStringLiteral("deployedCommit")).toString();
        const bool keepDeployed =
            !deployedCommit.isEmpty() && !commitsMatch(buildCommit, deployedCommit);
        const bool acceptCommit = isSafeCommitHex(buildCommit) &&
                                  (!preserveAuthoritativeCommits || existingCommit.isEmpty()) &&
                                  !keepDeployed;
        if (acceptCommit) {
            entry.insert(QStringLiteral("currentCommit"), buildCommit);
            entry.insert(QStringLiteral("currentCommitShort"), shortCommit(buildCommit));
            if (isSafeCommitHex(m_TargetSunshineCommit)) {
                entry.insert(QStringLiteral("updateAvailable"),
                             !commitsMatch(buildCommit, m_TargetSunshineCommit));
            }
        }
        const QString buildVer = snap.value(QStringLiteral("currentVersion")).toString().trimmed();
        if (isSafeVersionToken(buildVer) && (!preserveAuthoritativeCommits ||
                                             entry.value(QStringLiteral("currentVersion")).toString().isEmpty())) {
            entry.insert(QStringLiteral("currentVersion"), buildVer);
        }
        if (!entry.contains(QStringLiteral("selected"))) {
            entry.insert(QStringLiteral("selected"), true);
        }
        if (idx >= 0) {
            updated[idx] = entry;
        } else {
            updated.append(entry);
        }
    }

    // Prune entries that previously came solely from ComputerManager and whose UUID vanished
    for (int i = updated.size() - 1; i >= 0; --i) {
        const QVariantMap m = updated.at(i).toMap();
        const QString uuid = m.value(QStringLiteral("uuid")).toString();
        if (m.value(QStringLiteral("fromComputerManager")).toBool() &&
            !uuid.isEmpty() &&
            !seenSnapshotUuids.contains(uuid) &&
            m.value(QStringLiteral("sshTarget")).toString().isEmpty()) {
            updated.removeAt(i);
        }
    }

    m_Hosts = updated;
    emit stateChanged();
}

void UpdateManager::onComputerStateChanged()
{
    refreshKnownHostsFromComputerManager();
}

QByteArray UpdateManager::buildHostSpecsJson(const QStringList& selectedKeys) const
{
    return buildHostSpecsJson(selectedKeys, !selectedKeys.isEmpty());
}

QByteArray UpdateManager::buildHostSpecsJson(const QStringList& selectedKeys, bool filterByKeys) const
{
    QJsonArray arr;

    for (const QVariant& v : m_Hosts) {
        const QVariantMap m = v.toMap();
        const QString uuid = m.value(QStringLiteral("uuid")).toString();
        const QString ip = m.value(QStringLiteral("hostIp")).toString();
        const QString name = m.value(QStringLiteral("name")).toString();
        const QString key = hostPrimaryKey(m);

        if (filterByKeys && !hostMatchesSelectedKeys(m, selectedKeys, key)) {
            continue;
        }
        if (ip.isEmpty()) {
            continue;
        }

        QJsonObject obj;
        obj.insert(QStringLiteral("uuid"), uuid);
        obj.insert(QStringLiteral("name"), name.isEmpty() ? ip : name);
        obj.insert(QStringLiteral("host_ip"), ip);

        const int port = m.value(QStringLiteral("httpsPort"), 47984).toInt();
        obj.insert(QStringLiteral("https_port"), port > 0 ? port : 47984);

        const QString sshTarget = m.value(QStringLiteral("sshTarget")).toString();
        if (!sshTarget.isEmpty()) {
            obj.insert(QStringLiteral("ssh_target"), sshTarget);
        }
        const QString certSha = m.value(QStringLiteral("pinnedCertSha256")).toString();
        if (!certSha.isEmpty()) {
            obj.insert(QStringLiteral("pinned_cert_sha256"), certSha);
        }
        const QString installDir = m.value(QStringLiteral("installDir")).toString();
        if (!installDir.isEmpty()) {
            obj.insert(QStringLiteral("install_dir"), installDir);
        }
        const QString serviceName = m.value(QStringLiteral("serviceName")).toString();
        if (!serviceName.isEmpty()) {
            obj.insert(QStringLiteral("service_name"), serviceName);
        }
        const QString curCommit = m.value(QStringLiteral("currentCommit")).toString();
        if (!curCommit.isEmpty()) {
            obj.insert(QStringLiteral("current_commit_hint"), curCommit);
        }
        const QString curVer = m.value(QStringLiteral("currentVersion")).toString();
        if (!curVer.isEmpty()) {
            obj.insert(QStringLiteral("current_version_hint"), curVer);
        }
        arr.append(obj);
    }

    return QJsonDocument(arr).toJson(QJsonDocument::Compact);
}

void UpdateManager::checkForUpdates()
{
    if (m_Checking || m_Updating) {
        return;
    }

    refreshToolchainPaths();
    refreshKnownHostsFromComputerManager();

    if (m_InstallerPath.isEmpty()) {
        m_LastError = tr("sds-installer binary not found. Install Secure Desktop Stream Installer or set SDS_INSTALLER_BIN.");
        m_CurrentStage = tr("Installer not found");
        emit stateChanged();
        return;
    }

    m_Checking = true;
    m_LastError.clear();
    m_CurrentStage = tr("Checking reviewed origin/main and inspecting hosts...");
    m_StatusStdoutBuffer.clear();
    emit checkingChanged();
    emit stateChanged();

    stopProcessSafely(m_StatusProcess);
    m_StatusProcess = new QProcess(this);
    m_StatusProcess->setProcessEnvironment(buildCleanProcessEnvironment());
    if (!m_RepoRoot.isEmpty()) {
        m_StatusProcess->setWorkingDirectory(m_RepoRoot);
    }

    QStringList args = {
        QStringLiteral("fleet-status"),
        QStringLiteral("--hosts-stdin"),
        QStringLiteral("--json"),
    };
    if (!m_RepoRoot.isEmpty()) {
        args << QStringLiteral("--repo-root") << m_RepoRoot;
    }
    const QString destApp = detectCurrentMacAppBundlePath();
    if (!destApp.isEmpty()) {
        args << QStringLiteral("--dest-app") << destApp;
    }

    connect(m_StatusProcess, &QProcess::readyReadStandardOutput, this, [this]() {
        if (m_StatusProcess) {
            m_StatusStdoutBuffer.append(m_StatusProcess->readAllStandardOutput());
        }
    });
    connect(m_StatusProcess,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this,
            &UpdateManager::onStatusProcessFinished);
    connect(m_StatusProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            appendLogLine(tr("Status check process warning (%1)").arg(static_cast<int>(err)));
            return;
        }
        if (m_Checking) {
            m_Checking = false;
            m_LastError = tr("Failed starting sds-installer (%1)").arg(static_cast<int>(err));
            emit checkingChanged();
            emit stateChanged();
        }
    });

    m_StatusProcess->start(m_InstallerPath, args);
    const QByteArray payload = buildHostSpecsJson();
    m_StatusProcess->write(payload);
    m_StatusProcess->closeWriteChannel();
}

void UpdateManager::onStatusProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (m_StatusProcess) {
        m_StatusStdoutBuffer.append(m_StatusProcess->readAllStandardOutput());
    }
    const QByteArray errText = m_StatusProcess ? m_StatusProcess->readAllStandardError() : QByteArray();

    m_Checking = false;
    emit checkingChanged();

    const bool parsed = !m_StatusStdoutBuffer.trimmed().isEmpty() &&
                        parseStatusReportJson(m_StatusStdoutBuffer);
    if (!parsed) {
        const QString errStr = QString::fromUtf8(errText).trimmed();
        m_LastError = !errStr.isEmpty()
            ? errStr
            : tr("Fleet status check failed (exit %1, status %2)")
                  .arg(exitCode)
                  .arg(static_cast<int>(exitStatus));
        m_CurrentStage = tr("Status check failed");
        appendLogLine(m_LastError);
        emit stateChanged();
        return;
    }

    m_CurrentStage = updateAvailable()
        ? tr("Updates available from reviewed origin/main")
        : tr("All hosts and client are up to date");
    emit stateChanged();
}

bool UpdateManager::parseStatusReportJson(const QByteArray& jsonBytes)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }

    const QJsonObject root = doc.object();
    const QString reportedRepo = readJsonString(root, "repo_root");
    if (!reportedRepo.isEmpty()) {
        m_RepoRoot = reportedRepo;
    }
    m_BuildHostSsh = readJsonString(root, "build_host_ssh");
    m_TargetSunshineCommit = readJsonString(root, "target_sunshine_commit");
    m_TargetSunshineCommitShort = readJsonString(root, "target_sunshine_short");
    if (m_TargetSunshineCommitShort.isEmpty()) {
        m_TargetSunshineCommitShort = shortCommit(m_TargetSunshineCommit);
    }
    m_TargetSunshineVersion = readJsonString(root, "target_sunshine_version");
    m_TargetSunshineSubject = readJsonString(root, "target_sunshine_subject");
    m_TargetClientCommit = readJsonString(root, "target_client_commit");
    m_TargetClientCommitShort = readJsonString(root, "target_client_short");
    if (m_TargetClientCommitShort.isEmpty()) {
        m_TargetClientCommitShort = shortCommit(m_TargetClientCommit);
    }

    // Preserve previous selection & online/streaming metadata
    QVariantMap prevByKey;
    for (const QVariant& v : std::as_const(m_Hosts)) {
        const QVariantMap m = v.toMap();
        prevByKey.insert(hostPrimaryKey(m), m);
    }

    QVariantList mergedHosts;
    const QJsonArray hostsArr = root.value(QStringLiteral("hosts")).toArray();
    for (const QJsonValue& val : hostsArr) {
        const QJsonObject obj = val.toObject();
        QVariantMap item;
        const QString uuid = readJsonString(obj, "uuid");
        const QString ip = readJsonString(obj, "host_ip");
        const QString name = readJsonString(obj, "name");
        const QString primaryKey = !uuid.isEmpty() ? uuid : (!ip.isEmpty() ? ip : name);
        const QVariantMap prev = prevByKey.value(primaryKey).toMap();

        item.insert(QStringLiteral("uuid"), uuid);
        item.insert(QStringLiteral("name"), name);
        item.insert(QStringLiteral("hostIp"), ip);
        item.insert(QStringLiteral("sshTarget"), readJsonString(obj, "ssh_target"));
        const int port = obj.value(QStringLiteral("https_port")).toInt(prev.value(QStringLiteral("httpsPort"), 47984).toInt());
        item.insert(QStringLiteral("httpsPort"), port > 0 ? port : 47984);
        item.insert(QStringLiteral("installDir"), readJsonString(obj, "install_dir"));
        item.insert(QStringLiteral("serviceName"), readJsonString(obj, "service_name"));
        item.insert(QStringLiteral("pinnedCertSha256"), readJsonString(obj, "pinned_cert_sha256"));
        item.insert(QStringLiteral("reachable"), obj.value(QStringLiteral("reachable")).toBool());
        item.insert(QStringLiteral("serviceActive"), obj.value(QStringLiteral("service_active")).toBool());
        item.insert(QStringLiteral("pqTlsOk"), obj.value(QStringLiteral("pq_tls_ok")).toBool());

        const QString rawCurCommit = readJsonString(obj, "current_commit");
        const QString curCommit = isSafeCommitHex(rawCurCommit) ? rawCurCommit.trimmed().toLower() : QString();
        item.insert(QStringLiteral("currentCommit"), curCommit);
        item.insert(QStringLiteral("currentCommitShort"), shortCommit(curCommit));
        const QString rawCurVer = readJsonString(obj, "current_version");
        item.insert(QStringLiteral("currentVersion"), isSafeVersionToken(rawCurVer) ? rawCurVer.trimmed() : QString());
        item.insert(QStringLiteral("currentBinarySha256"), readJsonString(obj, "current_binary_sha256"));

        const QString rawTgtCommit = readJsonString(obj, "target_commit");
        const QString tgtCommit = isSafeCommitHex(rawTgtCommit) ? rawTgtCommit.trimmed().toLower() : QString();
        item.insert(QStringLiteral("targetCommit"), tgtCommit);
        item.insert(QStringLiteral("targetCommitShort"), shortCommit(tgtCommit));
        item.insert(QStringLiteral("updateAvailable"), obj.value(QStringLiteral("update_available")).toBool());
        item.insert(QStringLiteral("error"), readJsonString(obj, "error"));

        item.insert(QStringLiteral("online"), prev.value(QStringLiteral("online"), item.value(QStringLiteral("pqTlsOk")).toBool()));
        item.insert(QStringLiteral("paired"), prev.value(QStringLiteral("paired"), true));
        item.insert(QStringLiteral("streaming"), prev.value(QStringLiteral("streaming"), false));
        item.insert(QStringLiteral("selected"), prev.contains(QStringLiteral("selected")) ? prev.value(QStringLiteral("selected")) : QVariant(true));
        item.insert(QStringLiteral("deployStatus"), prev.value(QStringLiteral("deployStatus"), QString()));
        item.insert(QStringLiteral("deployProgress"), prev.value(QStringLiteral("deployProgress"), 0));
        item.insert(QStringLiteral("deployMessage"), prev.value(QStringLiteral("deployMessage"), QString()));

        mergedHosts.append(item);
    }
    m_Hosts = mergedHosts;
    refreshKnownHostsFromComputerManager(true);

    const QJsonObject clientObj = root.value(QStringLiteral("client")).toObject();
    QVariantMap clientMap;
    clientMap.insert(QStringLiteral("installedPath"), readJsonString(clientObj, "installed_path"));
    const QString curClient = readJsonString(clientObj, "current_commit");
    clientMap.insert(QStringLiteral("currentCommit"), curClient);
    clientMap.insert(QStringLiteral("currentCommitShort"), shortCommit(curClient));
    clientMap.insert(QStringLiteral("currentProtocolCommit"), readJsonString(clientObj, "current_protocol_commit"));
    clientMap.insert(QStringLiteral("clientDirty"), clientObj.value(QStringLiteral("client_dirty")).toBool());
    const QString tgtClient = readJsonString(clientObj, "target_commit");
    clientMap.insert(QStringLiteral("targetCommit"), tgtClient);
    clientMap.insert(QStringLiteral("targetCommitShort"), shortCommit(tgtClient));
    clientMap.insert(QStringLiteral("targetProtocolCommit"), readJsonString(clientObj, "target_protocol_commit"));
    clientMap.insert(QStringLiteral("updateAvailable"), clientObj.value(QStringLiteral("update_available")).toBool());
    clientMap.insert(QStringLiteral("error"), readJsonString(clientObj, "error"));
    clientMap.insert(QStringLiteral("deployStatus"), m_ClientStatus.value(QStringLiteral("deployStatus"), QString()));
    clientMap.insert(QStringLiteral("deployProgress"), m_ClientStatus.value(QStringLiteral("deployProgress"), 0));
    clientMap.insert(QStringLiteral("deployMessage"), m_ClientStatus.value(QStringLiteral("deployMessage"), QString()));
    m_ClientStatus = clientMap;

    const QJsonArray errArr = root.value(QStringLiteral("errors")).toArray();
    if (!errArr.isEmpty()) {
        QStringList errs;
        for (const QJsonValue& e : errArr) {
            if (e.isString() && !e.toString().isEmpty()) {
                errs.append(e.toString());
            }
        }
        m_LastError = errs.join(QStringLiteral("; "));
    } else {
        m_LastError.clear();
    }

    emit stateChanged();
    return true;
}

void UpdateManager::startUpdate(bool includeHosts,
                                bool includeClient,
                                const QStringList& selectedKeys,
                                bool runHostTests)
{
    if (m_Updating || m_Checking) {
        return;
    }

    QStringList chosenKeys = selectedKeys;
    if (includeHosts && chosenKeys.isEmpty()) {
        for (const QVariant& v : std::as_const(m_Hosts)) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("selected"), true).toBool()) {
                const QString key = hostPrimaryKey(m);
                if (!key.isEmpty()) {
                    chosenKeys.append(key);
                }
            }
        }
    }
    if (includeHosts && chosenKeys.isEmpty()) {
        includeHosts = false;
    }
    const QByteArray payload = includeHosts ? buildHostSpecsJson(chosenKeys, includeHosts) : QByteArray("[]");
    if (includeHosts && (chosenKeys.isEmpty() || payload == QByteArray("[]"))) {
        includeHosts = false;
    }
    if (!includeHosts && !includeClient) {
        m_LastError = tr("Select at least one host or client target to update.");
        emit stateChanged();
        return;
    }

    refreshToolchainPaths();
    if (m_InstallerPath.isEmpty()) {
        m_LastError = tr("sds-installer binary not found.");
        emit stateChanged();
        return;
    }

    // Reset per-target deployment status cleanly before launch
    for (int i = 0; i < m_Hosts.size(); ++i) {
        QVariantMap m = m_Hosts.at(i).toMap();
        const QString k = hostPrimaryKey(m);
        const bool active = includeHosts && hostMatchesSelectedKeys(m, chosenKeys, k);
        m.insert(QStringLiteral("deployStatus"), active ? QStringLiteral("pending") : QString());
        m.insert(QStringLiteral("deployProgress"), 0);
        m.insert(QStringLiteral("deployMessage"), active ? tr("Queued...") : QString());
        m_Hosts[i] = m;
    }
    m_ClientStatus.insert(QStringLiteral("deployStatus"), includeClient ? QStringLiteral("pending") : QString());
    m_ClientStatus.insert(QStringLiteral("deployProgress"), 0);
    m_ClientStatus.insert(QStringLiteral("deployMessage"), includeClient ? tr("Queued...") : QString());

    m_Updating = true;
    m_RestartEmitted = false;
    m_LastError.clear();
    m_StdoutBuffer.clear();
    m_OverallProgress = 2;
    m_CurrentStage = tr("Starting fleet update...");
    appendLogLine(m_CurrentStage);
    emit updatingChanged();
    emit stateChanged();

    stopProcessSafely(m_UpdateProcess);
    m_UpdateProcess = new QProcess(this);
    m_UpdateProcess->setProcessEnvironment(buildCleanProcessEnvironment());
    if (!m_RepoRoot.isEmpty()) {
        m_UpdateProcess->setWorkingDirectory(m_RepoRoot);
    }

    QStringList args = {
        QStringLiteral("fleet-update"),
        QStringLiteral("--hosts-stdin"),
        QStringLiteral("--ndjson"),
        QStringLiteral("--moonlight-pid"),
        QString::number(QCoreApplication::applicationPid()),
    };
    if (!m_RepoRoot.isEmpty()) {
        args << QStringLiteral("--repo-root") << m_RepoRoot;
    }
    const QString destApp = detectCurrentMacAppBundlePath();
    if (!destApp.isEmpty()) {
        args << QStringLiteral("--dest-app") << destApp;
    }
    if (!includeHosts) {
        args << QStringLiteral("--no-hosts");
    }
    if (includeClient) {
        args << QStringLiteral("--include-client");
    }
    if (runHostTests) {
        args << QStringLiteral("--run-host-tests");
    }

    connect(m_UpdateProcess, &QProcess::readyReadStandardOutput, this, &UpdateManager::onUpdateReadyReadStdout);
    connect(m_UpdateProcess, &QProcess::readyReadStandardError, this, &UpdateManager::onUpdateReadyReadStderr);
    connect(m_UpdateProcess,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this,
            &UpdateManager::onUpdateProcessFinished);
    connect(m_UpdateProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            appendLogLine(tr("Fleet update process warning (%1)").arg(static_cast<int>(err)));
            return;
        }
        if (m_Updating) {
            m_Updating = false;
            m_LastError = tr("Fleet update process error (%1)").arg(static_cast<int>(err));
            appendLogLine(m_LastError);
            emit updatingChanged();
            emit stateChanged();
            emit updateCompleted(false, m_LastError);
        }
    });

    m_UpdateProcess->start(m_InstallerPath, args);
    m_UpdateProcess->write(payload);
    m_UpdateProcess->closeWriteChannel();
}

void UpdateManager::onUpdateReadyReadStdout()
{
    if (!m_UpdateProcess) {
        return;
    }
    m_StdoutBuffer.append(m_UpdateProcess->readAllStandardOutput());
    int nl = -1;
    while ((nl = m_StdoutBuffer.indexOf('\n')) >= 0) {
        const QByteArray line = m_StdoutBuffer.left(nl).trimmed();
        m_StdoutBuffer.remove(0, nl + 1);
        if (!line.isEmpty()) {
            processNdjsonLine(line);
        }
    }
}

void UpdateManager::onUpdateReadyReadStderr()
{
    if (!m_UpdateProcess) {
        return;
    }
    const QString text = QString::fromUtf8(m_UpdateProcess->readAllStandardError());
    for (const QString& line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty()) {
            appendLogLine(QStringLiteral("[stderr] ") + trimmed);
        }
    }
}

void UpdateManager::onUpdateProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    onUpdateReadyReadStdout();
    const QByteArray tail = m_StdoutBuffer.trimmed();
    m_StdoutBuffer.clear();
    if (!tail.isEmpty()) {
        processNdjsonLine(tail);
    }

    if (!m_Updating) {
        return;
    }
    m_Updating = false;
    emit updatingChanged();

    const bool ok = (exitStatus == QProcess::NormalExit && exitCode == 0 && m_LastError.isEmpty());
    if (!ok && m_LastError.isEmpty()) {
        m_LastError = tr("Fleet update finished with exit code %1").arg(exitCode);
    }
    if (ok && m_OverallProgress < 100) {
        m_OverallProgress = 100;
    }
    emit stateChanged();
    emit updateCompleted(ok, ok ? m_CurrentStage : m_LastError);
}

bool UpdateManager::processNdjsonLine(const QByteArray& line)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }
    const QJsonObject obj = doc.object();

    if (readJsonString(obj, "type") == QStringLiteral("final_result")) {
        const QJsonObject res = obj.value(QStringLiteral("result")).toObject();
        const bool ok = res.value(QStringLiteral("ok")).toBool();
        const QString summary = readJsonString(res, "summary");
        if (!summary.isEmpty()) {
            m_CurrentStage = summary;
            appendLogLine(summary);
        }
        const QJsonArray hostResults = res.value(QStringLiteral("host_results")).toArray();
        for (const QJsonValue& hv : hostResults) {
            const QJsonObject ho = hv.toObject();
            const QString key = !readJsonString(ho, "uuid").isEmpty()
                ? readJsonString(ho, "uuid")
                : readJsonString(ho, "host_ip");
            const int idx = findHostIndexByKey(key);
            if (idx >= 0) {
                QVariantMap item = m_Hosts.at(idx).toMap();
                const QString status = readJsonString(ho, "status");
                item.insert(QStringLiteral("deployStatus"), status);
                item.insert(QStringLiteral("deployProgress"), 100);
                const QString newCommit = readJsonString(ho, "new_commit").trimmed().toLower();
                if (isSafeCommitHex(newCommit) &&
                    (status == QStringLiteral("updated") || status == QStringLiteral("up_to_date"))) {
                    item.insert(QStringLiteral("currentCommit"), newCommit);
                    item.insert(QStringLiteral("currentCommitShort"), shortCommit(newCommit));
                    item.insert(QStringLiteral("deployedCommit"), newCommit);
                    item.insert(QStringLiteral("updateAvailable"), false);
                }
                const QString hostErr = readJsonString(ho, "error");
                if (!hostErr.isEmpty()) {
                    item.insert(QStringLiteral("error"), hostErr);
                    item.insert(QStringLiteral("deployMessage"), hostErr);
                }
                item.insert(QStringLiteral("pqTlsOk"), ho.value(QStringLiteral("pq_tls_verified")).toBool());
                m_Hosts[idx] = item;
            }
        }
        if (ok && (res.value(QStringLiteral("client_swap_spawned")).toBool() ||
                   !m_ClientStatus.value(QStringLiteral("deployStatus")).toString().isEmpty())) {
            if (!m_TargetClientCommit.isEmpty()) {
                m_ClientStatus.insert(QStringLiteral("currentCommit"), m_TargetClientCommit);
                m_ClientStatus.insert(QStringLiteral("currentCommitShort"), shortCommit(m_TargetClientCommit));
            }
            m_ClientStatus.insert(QStringLiteral("updateAvailable"), false);
        }
        if (!ok && m_LastError.isEmpty()) {
            const QJsonArray errs = res.value(QStringLiteral("errors")).toArray();
            QStringList errList;
            for (const QJsonValue& ev : errs) {
                if (ev.isString() && !ev.toString().isEmpty()) {
                    errList.append(ev.toString());
                }
            }
            m_LastError = errList.isEmpty() ? summary : errList.join(QStringLiteral("; "));
        }
        m_OverallProgress = 100;
        emit stateChanged();
        return true;
    }

    const QString phase = readJsonString(obj, "phase");
    const QString target = readJsonString(obj, "target");
    const QString status = readJsonString(obj, "status");
    const int pct = qBound(0, obj.value(QStringLiteral("progress_pct")).toInt(m_OverallProgress), 100);
    const QString message = readJsonString(obj, "message");

    if (pct >= m_OverallProgress || status == QStringLiteral("ok")) {
        m_OverallProgress = pct;
    }
    if (!message.isEmpty()) {
        m_CurrentStage = message;
        appendLogLine(QStringLiteral("[%1] %2").arg(target.isEmpty() ? phase : target, message));
    }

    if (target == QStringLiteral("client")) {
        m_ClientStatus.insert(QStringLiteral("deployStatus"), status);
        m_ClientStatus.insert(QStringLiteral("deployProgress"), pct);
        m_ClientStatus.insert(QStringLiteral("deployMessage"), message);
        if (status == QStringLiteral("restarting_client")) {
            if (!m_TargetClientCommit.isEmpty()) {
                m_ClientStatus.insert(QStringLiteral("currentCommit"), m_TargetClientCommit);
                m_ClientStatus.insert(QStringLiteral("currentCommitShort"), shortCommit(m_TargetClientCommit));
            }
            m_ClientStatus.insert(QStringLiteral("updateAvailable"), false);
            if (!m_RestartEmitted) {
                m_RestartEmitted = true;
                emit stateChanged();
                QTimer::singleShot(150, this, &UpdateManager::restartingForClientUpdate);
            } else {
                emit stateChanged();
            }
            return true;
        }
    } else if (!target.isEmpty() && target != QStringLiteral("fleet")) {
        const int idx = findHostIndexByKey(target);
        if (idx >= 0) {
            QVariantMap item = m_Hosts.at(idx).toMap();
            item.insert(QStringLiteral("deployStatus"), status);
            item.insert(QStringLiteral("deployProgress"), pct);
            if (!message.isEmpty()) {
                item.insert(QStringLiteral("deployMessage"), message);
            }
            if (obj.contains(QStringLiteral("host_result")) && obj.value(QStringLiteral("host_result")).isObject()) {
                const QJsonObject hr = obj.value(QStringLiteral("host_result")).toObject();
                const QString hrStatus = readJsonString(hr, "status");
                if (!hrStatus.isEmpty()) {
                    item.insert(QStringLiteral("deployStatus"), hrStatus);
                }
                const QString newCommit = readJsonString(hr, "new_commit").trimmed().toLower();
                if (isSafeCommitHex(newCommit) &&
                    (hrStatus == QStringLiteral("updated") || hrStatus == QStringLiteral("up_to_date"))) {
                    item.insert(QStringLiteral("currentCommit"), newCommit);
                    item.insert(QStringLiteral("currentCommitShort"), shortCommit(newCommit));
                    item.insert(QStringLiteral("deployedCommit"), newCommit);
                    item.insert(QStringLiteral("updateAvailable"), false);
                }
                const QString hrErr = readJsonString(hr, "error");
                if (!hrErr.isEmpty()) {
                    item.insert(QStringLiteral("error"), hrErr);
                }
                item.insert(QStringLiteral("pqTlsOk"), hr.value(QStringLiteral("pq_tls_verified")).toBool());
            }
            m_Hosts[idx] = item;
        }
    }

    if (status == QStringLiteral("error") && !message.isEmpty() && m_LastError.isEmpty()) {
        m_LastError = message;
    }

    emit stateChanged();
    return true;
}

void UpdateManager::setHostSelected(const QString& key, bool selected)
{
    const int idx = findHostIndexByKey(key);
    if (idx < 0) {
        return;
    }
    QVariantMap item = m_Hosts.at(idx).toMap();
    if (item.value(QStringLiteral("selected")).toBool() == selected) {
        return;
    }
    item.insert(QStringLiteral("selected"), selected);
    m_Hosts[idx] = item;
    emit stateChanged();
}

void UpdateManager::saveHostSshTarget(const QString& uuid,
                                      const QString& hostIp,
                                      const QString& sshTarget)
{
    if (m_Updating || m_Checking ||
        (m_SaveHostProcess && m_SaveHostProcess->state() != QProcess::NotRunning)) {
        return;
    }
    const QString cleanUuid = uuid.trimmed();
    const QString cleanIp = hostIp.trimmed();
    const QString cleanSsh = sshTarget.trimmed();
    if (!isSafeUuid(cleanUuid) || !isSafeHostIpOrName(cleanIp) || !isSafeSshTarget(cleanSsh)) {
        m_LastError = tr("Invalid host or SSH target (must be non-empty, no leading '-', shell-safe characters only).");
        emit stateChanged();
        return;
    }
    refreshToolchainPaths();
    if (m_InstallerPath.isEmpty()) {
        m_LastError = tr("sds-installer binary not found.");
        emit stateChanged();
        return;
    }

    stopProcessSafely(m_SaveHostProcess);
    m_SaveHostProcess = new QProcess(this);
    m_SaveHostProcess->setProcessEnvironment(buildCleanProcessEnvironment());
    QStringList args = {
        QStringLiteral("fleet-save-host"),
        QStringLiteral("--uuid"),
        cleanUuid,
        QStringLiteral("--host-ip"),
        cleanIp,
        QStringLiteral("--ssh"),
        cleanSsh,
    };
    connect(m_SaveHostProcess,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this,
            &UpdateManager::onSaveHostFinished);
    connect(m_SaveHostProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            appendLogLine(tr("Save SSH target process warning (%1)").arg(static_cast<int>(err)));
            return;
        }
        m_LastError = tr("Failed starting fleet-save-host (%1)").arg(static_cast<int>(err));
        emit stateChanged();
    });
    m_SaveHostProcess->start(m_InstallerPath, args);
}

void UpdateManager::onSaveHostFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    const QByteArray errText = m_SaveHostProcess ? m_SaveHostProcess->readAllStandardError() : QByteArray();
    if (exitStatus != QProcess::NormalExit || exitCode != 0) {
        m_LastError = QString::fromUtf8(errText).trimmed();
        if (m_LastError.isEmpty()) {
            m_LastError = tr("Failed saving SSH target (exit %1)").arg(exitCode);
        }
        emit stateChanged();
        return;
    }
    checkForUpdates();
}

void UpdateManager::cancelUpdate()
{
    if (!m_Updating || !m_UpdateProcess) {
        return;
    }
    appendLogLine(tr("Cancelling active update..."));
    m_UpdateProcess->terminate();
    QProcess* proc = m_UpdateProcess;
    QTimer::singleShot(3000, proc, [proc]() {
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
        }
    });
}

void UpdateManager::clearLogs()
{
    m_LogLines.clear();
    emit logLinesChanged();
}

void UpdateManager::appendLogLine(const QString& line)
{
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    m_LogLines.append(QStringLiteral("[%1] %2").arg(stamp, line));
    while (m_LogLines.size() > kMaxLogLines) {
        m_LogLines.removeFirst();
    }
    emit logLinesChanged();
}
