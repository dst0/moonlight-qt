#include "updatemanager.h"
#include "startuphardening.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <utility>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <unistd.h>
#include <vector>
#endif

namespace {

constexpr int kMaxLogLines = 300;
constexpr int kLaunchctlTimeoutMs = 1500;
constexpr int kStatusTimeoutMs = 60 * 1000;
constexpr int kSaveHostTimeoutMs = 15 * 1000;
constexpr qsizetype kMaxStatusStdoutBytes = 2 * 1024 * 1024;
constexpr qsizetype kMaxProcessErrorBytes = 64 * 1024;
constexpr qsizetype kMaxUpdateStdoutLineBytes = 256 * 1024;
constexpr qsizetype kMaxUpdateStderrLineBytes = 64 * 1024;

void appendCappedBytes(QByteArray& dst, const QByteArray& chunk, qsizetype capBytes)
{
    if (chunk.isEmpty() || dst.size() >= capBytes) {
        return;
    }
    const qsizetype take = qMin(chunk.size(), capBytes - dst.size());
    dst.append(chunk.constData(), static_cast<int>(take));
}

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
    const bool hasSunshineTree =
        QFileInfo(dir.filePath(QStringLiteral("sunshine"))).isDir() &&
        (QFileInfo::exists(dir.filePath(QStringLiteral("sunshine/CMakeLists.txt"))) ||
         QFileInfo::exists(dir.filePath(QStringLiteral("sunshine/.git"))));
    const bool hasMoonlightTree =
        QFileInfo(dir.filePath(QStringLiteral("moonlight-qt"))).isDir() &&
        (QFileInfo::exists(dir.filePath(QStringLiteral("moonlight-qt/moonlight-qt.pro"))) ||
         QFileInfo::exists(dir.filePath(QStringLiteral("moonlight-qt/.git"))));
    return hasSunshineTree &&
           hasMoonlightTree &&
           QFileInfo::exists(dir.filePath(QStringLiteral("FORKS.md"))) &&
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

QString fleetHostsJsonPath(const QString& home)
{
#ifdef Q_OS_DARWIN
    if (home.isEmpty()) {
        return {};
    }
    return home + QStringLiteral("/Library/Application Support/SecureDesktopStream/fleet-hosts.json");
#else
    QString configRoot;
    if (allowEnvOverrides()) {
        configRoot = qEnvironmentVariable("XDG_CONFIG_HOME").trimmed();
    }
    if (configRoot.isEmpty()) {
        if (home.isEmpty()) {
            return {};
        }
        configRoot = home + QStringLiteral("/.config");
    }
    return QDir(configRoot).filePath(QStringLiteral("sds-installer/fleet-hosts.json"));
#endif
}

QString readRepoRootFromFleetHosts(const QString& home)
{
    const QString cfgPath = fleetHostsJsonPath(home);
    if (cfgPath.isEmpty()) {
        return {};
    }
    const QFileInfo fi(cfgPath);
    if (!fi.exists() || !fi.isFile() || fi.size() <= 0 || fi.size() > 1024 * 1024) {
        return {};
    }
    QFile f(cfgPath);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }
    const QString savedRoot = doc.object().value(QStringLiteral("repo_root")).toString().trimmed();
    if (savedRoot.isEmpty()) {
        return {};
    }
    return climbToWorkspaceRoot(savedRoot);
}

QString resolveRepoRootInternal(const QString& overrideRoot,
                                const QString& startDir,
                                bool allowHomeScan,
                                bool includeProcessDirs = true,
                                bool* validatedOut = nullptr)
{
    if (validatedOut) {
        *validatedOut = false;
    }
    if (!overrideRoot.trimmed().isEmpty()) {
        const QString found = climbToWorkspaceRoot(overrideRoot.trimmed());
        if (validatedOut && !found.isEmpty()) {
            *validatedOut = true;
        }
        return found;
    }

    if (allowEnvOverrides()) {
        const QString envRoot = qEnvironmentVariable("SDS_REPO_ROOT").trimmed();
        if (!envRoot.isEmpty()) {
            const QString found = climbToWorkspaceRoot(envRoot);
            if (!found.isEmpty()) {
                if (validatedOut) {
                    *validatedOut = true;
                }
                return found;
            }
        }
    }

    const QString home = UpdateManager::trustedUserHomePath();
    const QString savedRoot = readRepoRootFromFleetHosts(home);
    if (!savedRoot.isEmpty()) {
        if (validatedOut) {
            *validatedOut = true;
        }
        return savedRoot;
    }

    QStringList probes{startDir.trimmed()};
    if (includeProcessDirs) {
        probes << QDir::currentPath() << QCoreApplication::applicationDirPath();
    }
    for (const QString& probe : probes) {
        const QString found = climbToWorkspaceRoot(probe);
        if (!found.isEmpty()) {
            if (validatedOut) {
                *validatedOut = true;
            }
            return found;
        }
    }

    if (!allowHomeScan || home.isEmpty()) {
        return {};
    }

    // Bounded depth-2 scan under standard developer checkout directories when launched from Finder (/Applications)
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
        const QFileInfoList children = baseDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& child : children) {
            const QDir childDir(child.absoluteFilePath());
            if (isWorkspaceRootDir(childDir)) {
                if (validatedOut) {
                    *validatedOut = true;
                }
                return childDir.canonicalPath().isEmpty()
                    ? childDir.absolutePath()
                    : childDir.canonicalPath();
            }
            const QFileInfoList nested = childDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
            for (const QFileInfo& sub : nested) {
                const QDir subDir(sub.absoluteFilePath());
                if (isWorkspaceRootDir(subDir)) {
                    if (validatedOut) {
                        *validatedOut = true;
                    }
                    return subDir.canonicalPath().isEmpty()
                        ? subDir.absolutePath()
                        : subDir.canonicalPath();
                }
            }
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
    const QString uuid = host.value(QStringLiteral("uuid")).toString().trimmed();
    if (!uuid.isEmpty()) {
        return selectedKeys.contains(uuid);
    }
    const QString ip = host.value(QStringLiteral("hostIp")).toString().trimmed();
    const QString name = host.value(QStringLiteral("name")).toString().trimmed();
    return (!primaryKey.isEmpty() && selectedKeys.contains(primaryKey)) ||
           (!ip.isEmpty() && selectedKeys.contains(ip)) ||
           (!name.isEmpty() && selectedKeys.contains(name));
}

QString normalizeHostOs(const QString& raw)
{
    const QString trimmed = raw.trimmed().toLower();
    if (trimmed == QLatin1String("linux") ||
        trimmed == QLatin1String("windows") ||
        trimmed == QLatin1String("macos")) {
        return trimmed;
    }
    return {};
}

bool isNonLinuxHostOs(const QString& hostOs)
{
    const QString normalized = hostOs.trimmed().toLower();
    return normalized == QLatin1String("windows") ||
           normalized == QLatin1String("macos");
}

bool isHostOffline(const QVariantMap& m)
{
    return !m.value(QStringLiteral("online")).toBool() &&
           !m.value(QStringLiteral("reachable")).toBool();
}

int hostDisplayRank(const QVariantMap& m)
{
    if (m.value(QStringLiteral("online")).toBool()) {
        return 0;
    }
    if (m.value(QStringLiteral("reachable")).toBool()) {
        return 1;
    }
    return 2;
}

void sortHostsForDisplay(QVariantList& hosts)
{
    std::stable_sort(hosts.begin(), hosts.end(), [](const QVariant& a, const QVariant& b) {
        const QVariantMap ma = a.toMap();
        const QVariantMap mb = b.toMap();
        const int ra = hostDisplayRank(ma);
        const int rb = hostDisplayRank(mb);
        if (ra != rb) {
            return ra < rb;
        }
        const int nameCmp = QString::compare(
            ma.value(QStringLiteral("name")).toString(),
            mb.value(QStringLiteral("name")).toString(),
            Qt::CaseInsensitive);
        if (nameCmp != 0) {
            return nameCmp < 0;
        }
        const QString ipA = ma.value(QStringLiteral("hostIp")).toString();
        const QString ipB = mb.value(QStringLiteral("hostIp")).toString();
        if (ipA != ipB) {
            return ipA < ipB;
        }
        return ma.value(QStringLiteral("uuid")).toString() <
               mb.value(QStringLiteral("uuid")).toString();
    });
}

} // namespace

UpdateManager::UpdateManager(QObject* parent)
    : QObject(parent),
      m_StatusTimeoutTimer(new QTimer(this)),
      m_SaveHostTimeoutTimer(new QTimer(this))
{
    m_StatusTimeoutTimer->setSingleShot(true);
    m_StatusTimeoutTimer->setInterval(kStatusTimeoutMs);
    connect(m_StatusTimeoutTimer, &QTimer::timeout, this, &UpdateManager::onStatusProcessTimeout);

    m_SaveHostTimeoutTimer->setSingleShot(true);
    m_SaveHostTimeoutTimer->setInterval(kSaveHostTimeoutMs);
    connect(m_SaveHostTimeoutTimer, &QTimer::timeout, this, &UpdateManager::onSaveHostTimeout);
}

UpdateManager::~UpdateManager()
{
    if (m_StatusTimeoutTimer) {
        m_StatusTimeoutTimer->stop();
    }
    if (m_SaveHostTimeoutTimer) {
        m_SaveHostTimeoutTimer->stop();
    }
    stopProcessSafely(m_StatusProcess, true);
    stopProcessSafely(m_UpdateProcess, true);
    stopProcessSafely(m_SaveHostProcess, true);
    cleanupCancelControlDir();
}

void UpdateManager::configureProcessGroup(QProcess* proc)
{
#if defined(Q_OS_UNIX) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    if (proc) {
        proc->setChildProcessModifier([]() {
            ::setpgid(0, 0);
        });
    }
#else
    Q_UNUSED(proc);
#endif
}

void UpdateManager::stopProcessSafely(QProcess*& proc, bool immediateDelete)
{
    if (!proc) {
        return;
    }
    QProcess* stale = proc;
    proc = nullptr;
    stale->disconnect();
    if (stale->state() != QProcess::NotRunning) {
#if defined(Q_OS_UNIX) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        const qint64 pid = stale->processId();
        if (pid > 0) {
            ::kill(-static_cast<pid_t>(pid), SIGTERM);
        }
#endif
        stale->terminate();
        if (!stale->waitForFinished(2000) && stale->state() != QProcess::NotRunning) {
#if defined(Q_OS_UNIX) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            const qint64 killPid = stale->processId();
            if (killPid > 0) {
                ::kill(-static_cast<pid_t>(killPid), SIGKILL);
            }
#endif
            stale->kill();
            stale->waitForFinished(1000);
        }
    }
    if (immediateDelete) {
        delete stale;
    } else {
        stale->deleteLater();
    }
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
                if (mm.methodType() == QMetaMethod::Signal &&
                    (mm.name() == QByteArrayLiteral("computerStateChanged") ||
                     mm.name() == QByteArrayLiteral("computerRemoved"))) {
                    QMetaObject::connect(m_ComputerManager.data(), i, this, slotIdx, Qt::QueuedConnection);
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
        const QVariantMap m = item.toMap();
        if (!isHostOffline(m) && m.value(QStringLiteral("updateAvailable")).toBool()) {
            return true;
        }
    }
    return false;
}

int UpdateManager::outdatedHostCount() const
{
    int count = 0;
    for (const QVariant& item : m_Hosts) {
        const QVariantMap m = item.toMap();
        if (!isHostOffline(m) && m.value(QStringLiteral("updateAvailable")).toBool()) {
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

bool UpdateManager::installerAvailable() const
{
    ensureToolchainPathsResolved();
    return !m_InstallerPath.isEmpty();
}

QString UpdateManager::installerPath() const
{
    ensureToolchainPathsResolved();
    return m_InstallerPath;
}

QString UpdateManager::repoRoot() const
{
    ensureToolchainPathsResolved();
    return m_RepoRoot;
}

void UpdateManager::setInstallerPathOverride(const QString& path)
{
    m_InstallerOverride = path.trimmed();
    m_ToolchainResolved = false;
    refreshToolchainPaths();
    emit stateChanged();
}

void UpdateManager::setRepoRootOverride(const QString& path)
{
    m_RepoRootOverride = path.trimmed();
    m_RepoRoot.clear();
    m_RepoRootResolved = false;
    m_PassRepoRoot = false;
    m_RepoRootFromStatus = false;
    m_ToolchainResolved = false;
    refreshToolchainPaths();
    emit stateChanged();
}

void UpdateManager::setActiveStreamOverrideForTest(int count)
{
    m_ActiveStreamOverride = count;
    emit stateChanged();
}

void UpdateManager::ensureToolchainPathsResolved(bool refreshInstaller,
                                                 bool refreshConfigRepo) const
{
    if (m_RepoRootResolved && !m_RepoRoot.isEmpty() && !QFileInfo::exists(m_RepoRoot)) {
        m_RepoRoot.clear();
        m_RepoRootResolved = false;
        m_PassRepoRoot = false;
        m_RepoRootFromStatus = false;
        m_ToolchainResolved = false;
    }

    if (!m_RepoRootResolved) {
        bool validated = false;
        m_RepoRoot = resolveRepoRootInternal(m_RepoRootOverride, QString(), false, true, &validated);
        m_PassRepoRoot = validated;
        m_RepoRootFromStatus = false;
        m_InstallerPath = resolveInstallerExecutable(m_InstallerOverride, m_RepoRoot);
        if (m_InstallerPath.isEmpty() && m_RepoRoot.isEmpty() && m_RepoRootOverride.trimmed().isEmpty()) {
            m_RepoRoot = resolveRepoRootInternal(QString(), QString(), true, true, &validated);
            m_PassRepoRoot = validated;
            m_InstallerPath = resolveInstallerExecutable(m_InstallerOverride, m_RepoRoot);
        }
        m_RepoRootResolved = true;
        m_ToolchainResolved = true;
        return;
    }

    if ((refreshInstaller || refreshConfigRepo) && m_RepoRootOverride.trimmed().isEmpty()) {
        if (allowEnvOverrides()) {
            const QString envRoot = qEnvironmentVariable("SDS_REPO_ROOT").trimmed();
            if (!envRoot.isEmpty()) {
                const QString found = climbToWorkspaceRoot(envRoot);
                if (!found.isEmpty()) {
                    m_RepoRoot = found;
                    m_PassRepoRoot = true;
                    m_RepoRootFromStatus = false;
                }
            }
        }
        if (refreshConfigRepo || !m_RepoRootFromStatus) {
            const QString savedRoot = readRepoRootFromFleetHosts(trustedUserHomePath());
            if (!savedRoot.isEmpty()) {
                m_RepoRoot = savedRoot;
                m_PassRepoRoot = true;
                m_RepoRootFromStatus = false;
            }
        }
    }

    if (!m_ToolchainResolved || refreshInstaller) {
        m_InstallerPath = resolveInstallerExecutable(m_InstallerOverride, m_RepoRoot);
        m_ToolchainResolved = true;
    }
}

void UpdateManager::refreshToolchainPaths(bool refreshConfigRepo)
{
    ensureToolchainPathsResolved(true, refreshConfigRepo);
}

QString UpdateManager::resolveRepoRoot(const QString& overrideRoot,
                                       const QString& startDir,
                                       bool includeProcessDirs)
{
    return resolveRepoRootInternal(overrideRoot, startDir, true, includeProcessDirs, nullptr);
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

QString UpdateManager::trustedUserHomePath()
{
#ifdef Q_OS_UNIX
    if (StartupHardening::runningFromMacBundle()) {
        long bufSize = ::sysconf(_SC_GETPW_R_SIZE_MAX);
        if (bufSize <= 0) {
            bufSize = 4096;
        }
        std::vector<char> buf(static_cast<size_t>(bufSize));
        struct passwd pwd{};
        struct passwd* result = nullptr;
        int rc = 0;
        while ((rc = ::getpwuid_r(::getuid(), &pwd, buf.data(), buf.size(), &result)) == ERANGE &&
               buf.size() < 65536) {
            buf.resize(buf.size() * 2);
        }
        if (rc == 0 && result != nullptr && result->pw_dir != nullptr && result->pw_dir[0] != '\0') {
            return QDir::cleanPath(QString::fromLocal8Bit(result->pw_dir));
        }
        return {};
    }
#endif
    return QDir::homePath();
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
        return {};
    }

    if (includeSystemLocations && allowEnvOverrides()) {
        const QString envBin = qEnvironmentVariable("SDS_INSTALLER_BIN").trimmed();
        if (isRunnable(envBin)) {
            return QFileInfo(envBin).absoluteFilePath();
        }
    }

#ifdef Q_OS_WIN
    const QString binName = QStringLiteral("sds-installer.exe");
#else
    const QString binName = QStringLiteral("sds-installer");
#endif
    const QString home = trustedUserHomePath();
    const bool inMacBundle = StartupHardening::runningFromMacBundle();

    QStringList candidates;
    if (includeSystemLocations) {
        const QString appDir = QCoreApplication::applicationDirPath();
        if (!appDir.isEmpty()) {
#ifdef Q_OS_DARWIN
            candidates.append(QDir::cleanPath(
                appDir + QStringLiteral("/../../../Secure Desktop Stream Installer.app/Contents/MacOS/sds-installer")));
#endif
            candidates.append(QDir::cleanPath(appDir + QLatin1Char('/') + binName));
        }
#ifdef Q_OS_DARWIN
        const QString systemAppBin =
            QStringLiteral("/Applications/Secure Desktop Stream Installer.app/Contents/MacOS/sds-installer");
        const QString userAppBin =
            home.isEmpty()
                ? QString()
                : (home + QStringLiteral("/Applications/Secure Desktop Stream Installer.app/Contents/MacOS/sds-installer"));
        if (inMacBundle) {
            candidates.append(systemAppBin);
            if (!userAppBin.isEmpty()) {
                candidates.append(userAppBin);
            }
        } else {
            if (!userAppBin.isEmpty()) {
                candidates.append(userAppBin);
            }
            candidates.append(systemAppBin);
        }
#else
        Q_UNUSED(inMacBundle);
#endif
    }
    if (!repoRoot.isEmpty()) {
        candidates.append(repoRoot + QStringLiteral("/installer/target/release/") + binName);
        candidates.append(repoRoot + QStringLiteral("/installer/target/debug/") + binName);
    }

    for (const QString& cand : candidates) {
        if (isRunnable(cand)) {
            return QFileInfo(cand).absoluteFilePath();
        }
    }

    if (!includeSystemLocations) {
        return {};
    }

    return resolveInstallerInPathDirs(home, true);
}

QString UpdateManager::resolveInstallerInPathDirs(const QString& home, bool includeSystemBins)
{
#ifdef Q_OS_WIN
    const QString binName = QStringLiteral("sds-installer.exe");
#else
    const QString binName = QStringLiteral("sds-installer");
#endif
    QStringList pathDirs;
#ifndef Q_OS_WIN
#ifdef Q_OS_DARWIN
    if (includeSystemBins) {
        pathDirs << QStringLiteral("/opt/homebrew/bin")
                 << QStringLiteral("/usr/local/bin");
    }
#endif
    if (!home.isEmpty()) {
        pathDirs << (home + QStringLiteral("/.cargo/bin"))
                 << (home + QStringLiteral("/.local/bin"));
    }
    if (includeSystemBins) {
        pathDirs << QStringLiteral("/usr/bin")
                 << QStringLiteral("/bin");
    }
#else
    Q_UNUSED(includeSystemBins);
    if (!home.isEmpty()) {
        pathDirs << QDir::toNativeSeparators(home + QStringLiteral("/.cargo/bin"));
    }
#endif
    return QStandardPaths::findExecutable(binName, pathDirs);
}

QProcessEnvironment UpdateManager::buildCleanProcessEnvironment()
{
    const QString home = trustedUserHomePath();
    const QChar pathSep = QDir::listSeparator();

#ifdef Q_OS_DARWIN
    auto launchdSshAuthSock = []() -> QString {
        static QMutex sockMutex;
        static QString cached;
        QMutexLocker lock(&sockMutex);
        if (!cached.isEmpty() && QFileInfo::exists(cached)) {
            return cached;
        }
        cached.clear();
        QProcess launchctl;
        launchctl.start(QStringLiteral("/bin/launchctl"),
                        {QStringLiteral("getenv"), QStringLiteral("SSH_AUTH_SOCK")});
        if (launchctl.waitForFinished(kLaunchctlTimeoutMs) &&
            launchctl.exitStatus() == QProcess::NormalExit &&
            launchctl.exitCode() == 0) {
            const QString sock = QString::fromUtf8(launchctl.readAllStandardOutput()).trimmed();
            if (!sock.isEmpty() && !sock.contains(QLatin1Char('\n')) && !sock.contains(QLatin1Char('\r')) &&
                QFileInfo::exists(sock)) {
                cached = sock;
                return cached;
            }
        }
        return {};
    };
#endif

    if (StartupHardening::runningFromMacBundle()) {
        const QProcessEnvironment sysEnv = QProcessEnvironment::systemEnvironment();
        QProcessEnvironment env;
        if (!home.isEmpty()) {
            env.insert(QStringLiteral("HOME"), home);
        }
        for (const char* key : {
                 "USER", "LOGNAME", "SHELL", "LANG", "LC_ALL", "LC_CTYPE", "TERM", "TMPDIR",
             }) {
            const QString k = QLatin1String(key);
            const QString v = sysEnv.value(k);
            if (!v.isEmpty()) {
                env.insert(k, v);
            }
        }
        QStringList safePath = {
            QStringLiteral("/usr/bin"),
            QStringLiteral("/bin"),
            QStringLiteral("/usr/sbin"),
            QStringLiteral("/sbin"),
            QStringLiteral("/opt/homebrew/bin"),
            QStringLiteral("/usr/local/bin"),
        };
        if (!home.isEmpty()) {
            safePath.append(home + QStringLiteral("/.cargo/bin"));
            safePath.append(home + QStringLiteral("/.local/bin"));
        }
        env.insert(QStringLiteral("PATH"), safePath.join(pathSep));
#ifdef Q_OS_DARWIN
        const QString sock = launchdSshAuthSock();
        if (!sock.isEmpty()) {
            env.insert(QStringLiteral("SSH_AUTH_SOCK"), sock);
        }
#endif
        return env;
    }

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QStringList allKeys = env.keys();
    for (const QString& key : allKeys) {
        const QString upper = key.toUpper();
        const bool isScrubbed =
            upper.startsWith(QLatin1String("GIT_")) ||
            upper.startsWith(QLatin1String("DYLD_")) ||
            upper.startsWith(QLatin1String("LD_")) ||
            upper.startsWith(QLatin1String("PYTHON")) ||
            upper == QLatin1String("BASH_ENV") ||
            upper == QLatin1String("ENV") ||
            upper == QLatin1String("CDPATH") ||
            upper == QLatin1String("RSYNC_RSH") ||
            upper == QLatin1String("QMAKE") ||
            upper == QLatin1String("MACDEPLOYQT") ||
            upper == QLatin1String("MAC_CODESIGN_IDENTITY") ||
            upper == QLatin1String("PERL5OPT") ||
            (!allowEnvOverrides() && upper == QLatin1String("SDS_REPO_ROOT"));
        if (isScrubbed) {
            env.remove(key);
        }
    }

    QStringList merged;
#ifndef Q_OS_WIN
    merged << QStringLiteral("/usr/bin")
           << QStringLiteral("/bin")
           << QStringLiteral("/usr/sbin")
           << QStringLiteral("/sbin");
#ifdef Q_OS_DARWIN
    merged << QStringLiteral("/opt/homebrew/bin")
           << QStringLiteral("/usr/local/bin");
#endif
    if (!home.isEmpty()) {
        merged << (home + QStringLiteral("/.cargo/bin"))
               << (home + QStringLiteral("/.local/bin"));
    }
#else
    if (!home.isEmpty()) {
        merged << QDir::toNativeSeparators(home + QStringLiteral("/.cargo/bin"));
    }
#endif
    const QString existingPath = env.value(QStringLiteral("PATH"));
    if (!existingPath.isEmpty()) {
        for (const QString& seg : existingPath.split(pathSep, Qt::SkipEmptyParts)) {
            if (!seg.isEmpty() && !merged.contains(seg)) {
                merged.append(seg);
            }
        }
    }
    env.insert(QStringLiteral("PATH"), merged.join(pathSep));

#ifdef Q_OS_DARWIN
    if (env.value(QStringLiteral("SSH_AUTH_SOCK")).trimmed().isEmpty()) {
        const QString sock = launchdSshAuthSock();
        if (!sock.isEmpty()) {
            env.insert(QStringLiteral("SSH_AUTH_SOCK"), sock);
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
    for (const QChar c : trimmed) {
        const ushort u = c.unicode();
        if (u < 0x20 || u == 0x7f || c.isSpace() || c == QLatin1Char('%') ||
            c == QLatin1Char('/') || c == QLatin1Char('\\')) {
            return false;
        }
    }
    if (trimmed.contains(QStringLiteral(".."))) {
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
    if (hostPart.isEmpty() || hostPart.startsWith(QLatin1Char('-'))) {
        return false;
    }
    if (hostPart.startsWith(QLatin1Char('[')) || hostPart.contains(QLatin1Char(':'))) {
        QString addrText = hostPart;
        if (hostPart.startsWith(QLatin1Char('['))) {
            if (!hostPart.endsWith(QLatin1Char(']')) || hostPart.size() < 4) {
                return false;
            }
            addrText = hostPart.mid(1, hostPart.size() - 2);
            if (addrText.contains(QLatin1Char('[')) || addrText.contains(QLatin1Char(']')) ||
                !addrText.contains(QLatin1Char(':'))) {
                return false;
            }
        } else if (hostPart.contains(QLatin1Char('[')) || hostPart.contains(QLatin1Char(']'))) {
            return false;
        }
        QHostAddress addr;
        return addr.setAddress(addrText) &&
               addr.protocol() == QAbstractSocket::IPv6Protocol &&
               addr.scopeId().isEmpty();
    }
    if (hostPart.startsWith(QLatin1Char('.')) || hostPart.endsWith(QLatin1Char('.')) ||
        hostPart.contains(QLatin1Char('[')) || hostPart.contains(QLatin1Char(']'))) {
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
    if (trimmed.isEmpty() || trimmed.size() > 64 || trimmed.startsWith(QLatin1Char('-'))) {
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

bool UpdateManager::versionsMatch(const QString& a, const QString& b)
{
    if (!isSafeVersionToken(a) || !isSafeVersionToken(b)) {
        return false;
    }
    return a.trimmed() == b.trimmed();
}

QString normalizeCommitRelation(const QString& raw)
{
    const QString rel = raw.trimmed().toLower();
    if (rel == QLatin1String("behind") ||
        rel == QLatin1String("equal") ||
        rel == QLatin1String("ahead") ||
        rel == QLatin1String("diverged") ||
        rel == QLatin1String("unknown")) {
        return rel;
    }
    return QString();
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
        const QString val = m_Hosts.at(i).toMap().value(QStringLiteral("uuid")).toString().trimmed();
        if (!val.isEmpty() && val == k) {
            return i;
        }
    }
    for (int i = 0; i < m_Hosts.size(); ++i) {
        const QString val = m_Hosts.at(i).toMap().value(QStringLiteral("hostIp")).toString().trimmed();
        if (!val.isEmpty() && val == k) {
            return i;
        }
    }
    for (int i = 0; i < m_Hosts.size(); ++i) {
        const QString val = m_Hosts.at(i).toMap().value(QStringLiteral("sshTarget")).toString().trimmed();
        if (!val.isEmpty() && val == k) {
            return i;
        }
    }
    for (int i = 0; i < m_Hosts.size(); ++i) {
        const QString val = m_Hosts.at(i).toMap().value(QStringLiteral("name")).toString().trimmed();
        if (!val.isEmpty() && val == k) {
            return i;
        }
    }
    return -1;
}

void UpdateManager::refreshKnownHostsFromComputerManager(bool preserveAuthoritativeCommits,
                                                         bool emitSignals)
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

    auto findIndex = [&updated](const QString& uuid, const QString& ip, int httpsPort, const QString& name) -> int {
        if (!uuid.isEmpty()) {
            for (int i = 0; i < updated.size(); ++i) {
                const QString mUuid = updated.at(i).toMap().value(QStringLiteral("uuid")).toString();
                if (!mUuid.isEmpty() && mUuid == uuid) {
                    return i;
                }
            }
        }
        auto isLoopbackIp = [](const QString& addr) {
            return addr == QStringLiteral("127.0.0.1") ||
                   addr == QStringLiteral("::1") ||
                   addr.compare(QStringLiteral("localhost"), Qt::CaseInsensitive) == 0;
        };
        for (int i = 0; i < updated.size(); ++i) {
            const QVariantMap m = updated.at(i).toMap();
            const QString mUuid = m.value(QStringLiteral("uuid")).toString();
            if (!uuid.isEmpty() && !mUuid.isEmpty() && mUuid != uuid) {
                continue;
            }
            const QString mIp = m.value(QStringLiteral("hostIp")).toString();
            const int mPort = m.value(QStringLiteral("httpsPort"), 47984).toInt();
            if (!ip.isEmpty() && mIp == ip) {
                if (isLoopbackIp(ip) && mPort != httpsPort) {
                    continue;
                }
                return i;
            }
        }
        for (int i = 0; i < updated.size(); ++i) {
            const QVariantMap m = updated.at(i).toMap();
            const QString mUuid = m.value(QStringLiteral("uuid")).toString();
            if (!uuid.isEmpty() && !mUuid.isEmpty() && mUuid != uuid) {
                continue;
            }
            const QString mName = m.value(QStringLiteral("name")).toString();
            if (!name.isEmpty() && mName.compare(name, Qt::CaseInsensitive) == 0) {
                return i;
            }
        }
        return -1;
    };

    for (const QVariant& snapVar : std::as_const(snapshot)) {
        const QVariantMap snap = snapVar.toMap();
        const QString uuid = snap.value(QStringLiteral("uuid")).toString();
        const QString ip = snap.value(QStringLiteral("hostIp")).toString().trimmed();
        const int httpsPort = snap.value(QStringLiteral("httpsPort"), 47984).toInt();
        const QString name = snap.value(QStringLiteral("name")).toString();
        if (ip.isEmpty()) {
            continue;
        }
        if (!uuid.isEmpty()) {
            seenSnapshotUuids.insert(uuid);
        }

        const int idx = findIndex(uuid, ip, httpsPort > 0 ? httpsPort : 47984, name);
        QVariantMap entry = idx >= 0 ? updated.at(idx).toMap() : QVariantMap();
        const bool wasOffline = (idx >= 0) && isHostOffline(entry);
        entry.insert(QStringLiteral("uuid"), uuid);
        entry.insert(QStringLiteral("name"), name);
        entry.insert(QStringLiteral("hostIp"), ip);
        entry.insert(QStringLiteral("httpsPort"), httpsPort > 0 ? httpsPort : 47984);
        entry.insert(QStringLiteral("fromComputerManager"), true);
        const QString certSha = snap.value(QStringLiteral("pinnedCertSha256")).toString();
        if (!certSha.isEmpty()) {
            entry.insert(QStringLiteral("pinnedCertSha256"), certSha);
        }
        entry.insert(QStringLiteral("online"), snap.value(QStringLiteral("online")).toBool());
        entry.insert(QStringLiteral("paired"), snap.value(QStringLiteral("paired")).toBool());
        entry.insert(QStringLiteral("streaming"), snap.value(QStringLiteral("streaming")).toBool());
        const QString snapHostOs = normalizeHostOs(snap.value(QStringLiteral("hostOs")).toString());
        if (!snapHostOs.isEmpty()) {
            entry.insert(QStringLiteral("hostOs"), snapHostOs);
        }
        const QString effectiveHostOs = normalizeHostOs(entry.value(QStringLiteral("hostOs")).toString());
        const bool nonLinux = isNonLinuxHostOs(effectiveHostOs);

        const QString buildCommit = snap.value(QStringLiteral("currentCommit")).toString().trimmed().toLower();
        const QString existingCommit = entry.value(QStringLiteral("currentCommit")).toString();
        const QString deployedCommit = entry.value(QStringLiteral("deployedCommit")).toString();
        const bool keepDeployed =
            !deployedCommit.isEmpty() && !commitsMatch(buildCommit, deployedCommit);
        const bool acceptCommit = isSafeCommitHex(buildCommit) &&
                                  (!preserveAuthoritativeCommits || existingCommit.isEmpty()) &&
                                  !keepDeployed;
        const QString buildVer = snap.value(QStringLiteral("currentVersion")).toString().trimmed();
        const bool acceptVer = isSafeVersionToken(buildVer) &&
                               (!preserveAuthoritativeCommits || entry.value(QStringLiteral("currentVersion")).toString().isEmpty()) &&
                               !keepDeployed;
        const bool commitChanged = acceptCommit && (existingCommit.isEmpty() || !commitsMatch(existingCommit, buildCommit));
        if (acceptCommit && !existingCommit.isEmpty() && !commitsMatch(existingCommit, buildCommit)) {
            entry.remove(QStringLiteral("commitRelation"));
        }
        if (acceptVer) {
            entry.insert(QStringLiteral("currentVersion"), buildVer);
        }
        if (acceptCommit) {
            entry.insert(QStringLiteral("currentCommit"), buildCommit);
            entry.insert(QStringLiteral("currentCommitShort"), shortCommit(buildCommit));
        }

        const QString effectiveCurCommit = entry.value(QStringLiteral("currentCommit")).toString().trimmed().toLower();
        const QString effectiveCurVer = entry.value(QStringLiteral("currentVersion")).toString().trimmed();
        const QString rawTargetCommit = entry.value(QStringLiteral("targetCommit")).toString().trimmed();
        const QString effectiveTargetCommit = isSafeCommitHex(rawTargetCommit)
            ? rawTargetCommit.toLower()
            : m_TargetSunshineCommit.trimmed().toLower();
        const QString rawTargetVer = entry.value(QStringLiteral("targetVersion")).toString().trimmed();
        const QString effectiveTargetVer = isSafeVersionToken(rawTargetVer)
            ? rawTargetVer
            : m_TargetSunshineVersion.trimmed();

        if ((acceptCommit || acceptVer) &&
            isSafeCommitHex(effectiveCurCommit) &&
            isSafeCommitHex(effectiveTargetCommit)) {
            const bool commitOk = commitsMatch(effectiveCurCommit, effectiveTargetCommit);
            const bool hasTargetVer = isSafeVersionToken(effectiveTargetVer);
            const bool versionOk = !hasTargetVer || versionsMatch(effectiveCurVer, effectiveTargetVer);
            if (commitOk) {
                entry.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
                entry.insert(QStringLiteral("updateAvailable"), !versionOk);
            } else {
                const QString rel = normalizeCommitRelation(entry.value(QStringLiteral("commitRelation")).toString());
                if (rel == QLatin1String("behind")) {
                    entry.insert(QStringLiteral("updateAvailable"), true);
                } else if (rel == QLatin1String("ahead") ||
                           rel == QLatin1String("diverged") ||
                           rel == QLatin1String("unknown")) {
                    entry.insert(QStringLiteral("updateAvailable"), false);
                } else if (commitChanged) {
                    entry.remove(QStringLiteral("updateAvailable"));
                }
            }
        }

        if (nonLinux || isHostOffline(entry)) {
            entry.insert(QStringLiteral("selected"), false);
        } else if (!entry.contains(QStringLiteral("selected")) || wasOffline) {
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
            !seenSnapshotUuids.contains(uuid)) {
            updated.removeAt(i);
        }
    }

    sortHostsForDisplay(updated);

    if (m_Hosts != updated) {
        m_Hosts = updated;
        if (emitSignals) {
            emit hostsChanged();
            emit stateChanged();
        }
    }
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
        const QString hostOs = normalizeHostOs(m.value(QStringLiteral("hostOs")).toString());
        if (!hostOs.isEmpty()) {
            obj.insert(QStringLiteral("host_os"), hostOs);
        }
        arr.append(obj);
    }

    return QJsonDocument(arr).toJson(QJsonDocument::Compact);
}

void UpdateManager::checkForUpdates()
{
    if (m_Checking || m_Updating || m_SavingHost) {
        return;
    }

    refreshToolchainPaths(true);
    refreshKnownHostsFromComputerManager();

    if (m_InstallerPath.isEmpty()) {
        m_LastError = allowEnvOverrides()
            ? tr("sds-installer binary not found. Install Secure Desktop Stream Installer or set SDS_INSTALLER_BIN.")
            : tr("sds-installer binary not found. Install Secure Desktop Stream Installer.");
        m_CurrentStage = tr("Installer not found");
        emit lastErrorChanged();
        emit progressChanged();
        emit stateChanged();
        return;
    }

    m_Checking = true;
    const bool hadError = !m_LastError.isEmpty();
    m_LastError.clear();
    m_CurrentStage = tr("Checking reviewed origin/main and inspecting hosts...");
    m_StatusStdoutBuffer.clear();
    m_StatusStderrBuffer.clear();
    m_StatusStdoutOverflow = false;
    emit checkingChanged();
    if (hadError) {
        emit lastErrorChanged();
        emit stateChanged();
    }
    emit progressChanged();

    stopProcessSafely(m_StatusProcess);
    m_StatusProcess = new QProcess(this);
    configureProcessGroup(m_StatusProcess);
    m_StatusProcess->setProcessEnvironment(buildCleanProcessEnvironment());
    if (!m_RepoRoot.isEmpty() && QFileInfo(m_RepoRoot).isDir()) {
        m_StatusProcess->setWorkingDirectory(m_RepoRoot);
    }

    QStringList args = {
        QStringLiteral("fleet-status"),
        QStringLiteral("--hosts-stdin"),
        QStringLiteral("--json"),
    };
    if (!m_RepoRoot.isEmpty() && m_PassRepoRoot) {
        args << QStringLiteral("--repo-root") << m_RepoRoot;
    }
    const QString destApp = detectCurrentMacAppBundlePath();
    if (!destApp.isEmpty()) {
        args << QStringLiteral("--dest-app") << destApp;
    }

    connect(m_StatusProcess, &QProcess::readyReadStandardOutput, this, [this]() {
        if (!m_StatusProcess) {
            return;
        }
        const QByteArray chunk = m_StatusProcess->readAllStandardOutput();
        if (chunk.isEmpty()) {
            return;
        }
        if (m_StatusStdoutBuffer.size() + chunk.size() > kMaxStatusStdoutBytes) {
            m_StatusStdoutOverflow = true;
        }
        appendCappedBytes(m_StatusStdoutBuffer, chunk, kMaxStatusStdoutBytes);
    });
    connect(m_StatusProcess, &QProcess::readyReadStandardError, this, [this]() {
        if (m_StatusProcess) {
            appendCappedBytes(m_StatusStderrBuffer, m_StatusProcess->readAllStandardError(), kMaxProcessErrorBytes);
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
        if (m_StatusTimeoutTimer) {
            m_StatusTimeoutTimer->stop();
        }
        if (m_Checking) {
            m_Checking = false;
            m_StatusStdoutBuffer.clear();
            m_StatusStderrBuffer.clear();
            m_StatusStdoutOverflow = false;
            stopProcessSafely(m_StatusProcess);
            m_LastError = tr("Failed starting sds-installer (%1)").arg(static_cast<int>(err));
            m_CurrentStage = tr("Status check failed to start");
            appendLogLine(m_LastError);
            emit checkingChanged();
            emit lastErrorChanged();
            emit progressChanged();
            emit stateChanged();
        }
    });

    if (m_StatusTimeoutTimer) {
        m_StatusTimeoutTimer->start();
    }
    const QByteArray payload = buildHostSpecsJson();
    m_StatusProcess->start(m_InstallerPath, args);
    if (m_StatusProcess) {
        m_StatusProcess->write(payload);
        m_StatusProcess->closeWriteChannel();
    }
}

void UpdateManager::onStatusProcessTimeout()
{
    if (!m_Checking) {
        return;
    }
    m_Checking = false;
    stopProcessSafely(m_StatusProcess);
    m_StatusStdoutBuffer.clear();
    m_StatusStderrBuffer.clear();
    m_StatusStdoutOverflow = false;
    m_LastError = tr("Fleet status check timed out after 60 seconds.");
    m_CurrentStage = tr("Status check timed out");
    appendLogLine(m_LastError);
    emit checkingChanged();
    emit lastErrorChanged();
    emit progressChanged();
    emit stateChanged();
}

void UpdateManager::onStatusProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (m_StatusTimeoutTimer) {
        m_StatusTimeoutTimer->stop();
    }
    if (m_StatusProcess) {
        const QByteArray stdoutTail = m_StatusProcess->readAllStandardOutput();
        if (!stdoutTail.isEmpty()) {
            if (m_StatusStdoutBuffer.size() + stdoutTail.size() > kMaxStatusStdoutBytes) {
                m_StatusStdoutOverflow = true;
            }
            appendCappedBytes(m_StatusStdoutBuffer, stdoutTail, kMaxStatusStdoutBytes);
        }
        appendCappedBytes(m_StatusStderrBuffer, m_StatusProcess->readAllStandardError(), kMaxProcessErrorBytes);
    }
    stopProcessSafely(m_StatusProcess);

    const QByteArray stdoutBytes = m_StatusStdoutBuffer;
    const QByteArray errText = m_StatusStderrBuffer;
    const bool overflowed = m_StatusStdoutOverflow;
    m_StatusStdoutBuffer.clear();
    m_StatusStderrBuffer.clear();
    m_StatusStdoutOverflow = false;

    if (!m_Checking) {
        return;
    }
    m_Checking = false;
    emit checkingChanged();

    const bool parsed = !overflowed &&
                        !stdoutBytes.trimmed().isEmpty() &&
                        parseStatusReportJson(stdoutBytes);
    if (!parsed) {
        const QString errStr = QString::fromUtf8(errText).trimmed();
        if (overflowed) {
            m_LastError = tr("Fleet status output exceeded 2 MiB limit.");
        } else {
            m_LastError = !errStr.isEmpty()
                ? errStr
                : tr("Fleet status check failed (exit %1, status %2)")
                      .arg(exitCode)
                      .arg(static_cast<int>(exitStatus));
        }
        m_CurrentStage = tr("Status check failed");
        appendLogLine(m_LastError);
        emit lastErrorChanged();
        emit progressChanged();
        emit stateChanged();
        return;
    }

    bool hasAnyError = !m_LastError.isEmpty() ||
                       !m_ClientStatus.value(QStringLiteral("error")).toString().isEmpty();
    if (!hasAnyError) {
        for (const QVariant& v : std::as_const(m_Hosts)) {
            if (!v.toMap().value(QStringLiteral("error")).toString().isEmpty()) {
                hasAnyError = true;
                break;
            }
        }
    }
    if (updateAvailable()) {
        m_CurrentStage = tr("Updates available from reviewed origin/main");
    } else if (hasAnyError) {
        m_CurrentStage = tr("Status check completed with warnings");
    } else {
        m_CurrentStage = tr("All hosts and client are up to date");
    }
    emit progressChanged();
}

bool UpdateManager::parseStatusReportJson(const QByteArray& jsonBytes)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }

    const QVariantList prevHosts = m_Hosts;
    const QVariantMap prevClient = m_ClientStatus;
    const QString prevError = m_LastError;
    const QString prevRepoRoot = m_RepoRoot;
    const QString prevBuildHost = m_BuildHostSsh;
    const QString prevTargetSunshine = m_TargetSunshineCommit;
    const QString prevTargetSunshineShort = m_TargetSunshineCommitShort;
    const QString prevTargetSunshineVer = m_TargetSunshineVersion;
    const QString prevTargetSunshineSubject = m_TargetSunshineSubject;
    const QString prevTargetClient = m_TargetClientCommit;
    const QString prevTargetClientShort = m_TargetClientCommitShort;
    const QString prevTargetClientVer = m_TargetClientVersion;

    const QJsonObject root = doc.object();
    const QString reportedRepo = readJsonString(root, "repo_root");
    if (!reportedRepo.isEmpty() && m_RepoRootOverride.trimmed().isEmpty()) {
        const QString validated = climbToWorkspaceRoot(reportedRepo);
        if (!validated.isEmpty()) {
            m_RepoRoot = validated;
            m_PassRepoRoot = true;
            m_RepoRootResolved = true;
            m_RepoRootFromStatus = true;
        } else if (m_RepoRoot.isEmpty()) {
            m_RepoRoot = reportedRepo;
            m_PassRepoRoot = false;
            m_RepoRootResolved = true;
            m_RepoRootFromStatus = true;
        }
    }
    m_BuildHostSsh = readJsonString(root, "build_host_ssh");
    m_TargetSunshineCommit = readJsonString(root, "target_sunshine_commit");
    m_TargetSunshineCommitShort = readJsonString(root, "target_sunshine_short");
    if (m_TargetSunshineCommitShort.isEmpty()) {
        m_TargetSunshineCommitShort = shortCommit(m_TargetSunshineCommit);
    }
    const QString rawTargetSunshineVer = readJsonString(root, "target_sunshine_version");
    m_TargetSunshineVersion = isSafeVersionToken(rawTargetSunshineVer) ? rawTargetSunshineVer.trimmed() : QString();
    m_TargetSunshineSubject = readJsonString(root, "target_sunshine_subject");
    m_TargetClientCommit = readJsonString(root, "target_client_commit");
    m_TargetClientCommitShort = readJsonString(root, "target_client_short");
    if (m_TargetClientCommitShort.isEmpty()) {
        m_TargetClientCommitShort = shortCommit(m_TargetClientCommit);
    }
    const QString rawTargetClientVer = readJsonString(root, "target_client_version");
    m_TargetClientVersion = isSafeVersionToken(rawTargetClientVer) ? rawTargetClientVer.trimmed() : QString();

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
        item.insert(QStringLiteral("statusChecked"), true);
        if (prev.value(QStringLiteral("fromComputerManager")).toBool()) {
            item.insert(QStringLiteral("fromComputerManager"), true);
        }

        const QString jsonHostOs = normalizeHostOs(readJsonString(obj, "host_os"));
        const QString prevHostOs = normalizeHostOs(prev.value(QStringLiteral("hostOs")).toString());
        const QString effectiveHostOs = !jsonHostOs.isEmpty() ? jsonHostOs : prevHostOs;
        if (!effectiveHostOs.isEmpty()) {
            item.insert(QStringLiteral("hostOs"), effectiveHostOs);
        }
        const bool nonLinux = isNonLinuxHostOs(effectiveHostOs);

        const QString rawCurCommit = readJsonString(obj, "current_commit");
        const QString curCommit = isSafeCommitHex(rawCurCommit) ? rawCurCommit.trimmed().toLower() : QString();
        item.insert(QStringLiteral("currentCommit"), curCommit);
        item.insert(QStringLiteral("currentCommitShort"), shortCommit(curCommit));
        const QString rawCurVer = readJsonString(obj, "current_version");
        const QString curVer = isSafeVersionToken(rawCurVer) ? rawCurVer.trimmed() : QString();
        item.insert(QStringLiteral("currentVersion"), curVer);
        item.insert(QStringLiteral("currentBinarySha256"), readJsonString(obj, "current_binary_sha256"));

        const QString rawTgtCommit = readJsonString(obj, "target_commit");
        const QString tgtCommit = isSafeCommitHex(rawTgtCommit) ? rawTgtCommit.trimmed().toLower() : QString();
        item.insert(QStringLiteral("targetCommit"), tgtCommit);
        item.insert(QStringLiteral("targetCommitShort"), shortCommit(tgtCommit));
        const QString rawTgtVer = readJsonString(obj, "target_version");
        const QString tgtVer = isSafeVersionToken(rawTgtVer) ? rawTgtVer.trimmed() : m_TargetSunshineVersion;
        item.insert(QStringLiteral("targetVersion"), tgtVer);
        const QString hostError = readJsonString(obj, "error");
        item.insert(QStringLiteral("error"), hostError);

        const QString commitRelation = normalizeCommitRelation(readJsonString(obj, "commit_relation"));
        if (!commitRelation.isEmpty()) {
            item.insert(QStringLiteral("commitRelation"), commitRelation);
        }
        const QJsonValue uaVal = obj.value(QStringLiteral("update_available"));
        const QString effectiveTgtCommit = !tgtCommit.isEmpty()
            ? tgtCommit
            : (obj.contains(QStringLiteral("target_commit")) ? QString() : m_TargetSunshineCommit.trimmed().toLower());
        if (isSafeCommitHex(effectiveTgtCommit) && isSafeCommitHex(curCommit)) {
            const bool commitOk = commitsMatch(curCommit, effectiveTgtCommit);
            if (commitOk) {
                item.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
                if (!tgtVer.isEmpty() && !curVer.isEmpty()) {
                    item.insert(QStringLiteral("updateAvailable"), !versionsMatch(curVer, tgtVer));
                } else if (tgtVer.isEmpty()) {
                    item.insert(QStringLiteral("updateAvailable"), false);
                } else if (uaVal.isBool()) {
                    item.insert(QStringLiteral("updateAvailable"), uaVal.toBool());
                }
            } else if (commitRelation == QLatin1String("behind")) {
                item.insert(QStringLiteral("updateAvailable"), true);
            } else if (commitRelation == QLatin1String("ahead") ||
                       commitRelation == QLatin1String("diverged") ||
                       commitRelation == QLatin1String("unknown")) {
                item.insert(QStringLiteral("updateAvailable"), false);
            } else if (uaVal.isBool()) {
                item.insert(QStringLiteral("updateAvailable"), uaVal.toBool());
            }
        } else {
            const bool hasExplicitTrue = uaVal.isBool() && uaVal.toBool();
            if (hasExplicitTrue) {
                item.insert(QStringLiteral("updateAvailable"), true);
            } else if (!tgtCommit.isEmpty() && uaVal.isBool() && hostError.isEmpty()) {
                item.insert(QStringLiteral("updateAvailable"), false);
            }
        }

        item.insert(QStringLiteral("online"), prev.value(QStringLiteral("online"), item.value(QStringLiteral("pqTlsOk")).toBool()));
        item.insert(QStringLiteral("paired"), prev.value(QStringLiteral("paired"), true));
        item.insert(QStringLiteral("streaming"), prev.value(QStringLiteral("streaming"), false));
        if (nonLinux || isHostOffline(item)) {
            item.insert(QStringLiteral("selected"), false);
        } else {
            const bool wasOffline = !prev.isEmpty() && isHostOffline(prev);
            item.insert(QStringLiteral("selected"),
                        (!prev.contains(QStringLiteral("selected")) || wasOffline)
                            ? QVariant(true)
                            : prev.value(QStringLiteral("selected")));
        }
        item.insert(QStringLiteral("deployStatus"), QString());
        item.insert(QStringLiteral("deployProgress"), 0);
        item.insert(QStringLiteral("deployMessage"), QString());

        mergedHosts.append(item);
    }
    m_Hosts = mergedHosts;
    refreshKnownHostsFromComputerManager(true, false);
    sortHostsForDisplay(m_Hosts);

    const QJsonObject clientObj = root.value(QStringLiteral("client")).toObject();
    QVariantMap clientMap;
    const QString installedPath = readJsonString(clientObj, "installed_path");
    clientMap.insert(QStringLiteral("installedPath"), installedPath);
    const QString curClient = readJsonString(clientObj, "current_commit").trimmed().toLower();
    clientMap.insert(QStringLiteral("currentCommit"), curClient);
    clientMap.insert(QStringLiteral("currentCommitShort"), shortCommit(curClient));
    const QString rawCurClientVer = readJsonString(clientObj, "current_version");
    QString curClientVer = isSafeVersionToken(rawCurClientVer) ? rawCurClientVer.trimmed() : QString();
    if (curClientVer.isEmpty() && !installedPath.isEmpty()) {
        const QString currentBundle = detectCurrentMacAppBundlePath();
        const bool sameBundle = !currentBundle.isEmpty() &&
                                QFileInfo(installedPath).canonicalFilePath() == QFileInfo(currentBundle).canonicalFilePath();
        if (sameBundle) {
            const QString appVer = QCoreApplication::applicationVersion().trimmed();
            if (isSafeVersionToken(appVer)) {
                curClientVer = appVer;
            }
        }
    }
    clientMap.insert(QStringLiteral("currentVersion"), curClientVer);
    const QString curProto = readJsonString(clientObj, "current_protocol_commit").trimmed().toLower();
    clientMap.insert(QStringLiteral("currentProtocolCommit"), curProto);
    const bool clientDirty = clientObj.value(QStringLiteral("client_dirty")).toBool();
    clientMap.insert(QStringLiteral("clientDirty"), clientDirty);
    const QString rawTgtClient = readJsonString(clientObj, "target_commit");
    QString tgtClient = isSafeCommitHex(rawTgtClient) ? rawTgtClient.trimmed().toLower() : QString();
    if (tgtClient.isEmpty() && !clientObj.contains(QStringLiteral("target_commit")) &&
        isSafeCommitHex(m_TargetClientCommit)) {
        tgtClient = m_TargetClientCommit.trimmed().toLower();
    }
    clientMap.insert(QStringLiteral("targetCommit"), tgtClient);
    clientMap.insert(QStringLiteral("targetCommitShort"), shortCommit(tgtClient));
    const QString rawTgtClientVer = readJsonString(clientObj, "target_version");
    const QString tgtClientVer = isSafeVersionToken(rawTgtClientVer) ? rawTgtClientVer.trimmed() : m_TargetClientVersion;
    clientMap.insert(QStringLiteral("targetVersion"), tgtClientVer);
    const QString tgtProto = readJsonString(clientObj, "target_protocol_commit").trimmed().toLower();
    clientMap.insert(QStringLiteral("targetProtocolCommit"), tgtProto);
    const QString clientErr = readJsonString(clientObj, "error");
    clientMap.insert(QStringLiteral("error"), clientErr);
    const QString clientCommitRelation = normalizeCommitRelation(readJsonString(clientObj, "commit_relation"));
    if (!clientCommitRelation.isEmpty()) {
        clientMap.insert(QStringLiteral("commitRelation"), clientCommitRelation);
    }
    const QString clientProtoRelation = normalizeCommitRelation(readJsonString(clientObj, "protocol_commit_relation"));
    if (!clientProtoRelation.isEmpty()) {
        clientMap.insert(QStringLiteral("protocolCommitRelation"), clientProtoRelation);
    }
    const QJsonValue clientUaVal = clientObj.value(QStringLiteral("update_available"));
    if (isSafeCommitHex(tgtClient) && isSafeCommitHex(curClient)) {
        const bool commitOk = commitsMatch(curClient, tgtClient);
        const bool protoOk = !isSafeCommitHex(tgtProto) || commitsMatch(curProto, tgtProto);
        const bool versionOk = tgtClientVer.isEmpty() || curClientVer.isEmpty() || versionsMatch(curClientVer, tgtClientVer);
        if (commitOk) {
            clientMap.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
            const bool protoUpdate = !protoOk && (clientProtoRelation.isEmpty()
                ? (clientUaVal.isBool() && clientUaVal.toBool())
                : (clientProtoRelation == QLatin1String("behind")));
            if (clientDirty || protoUpdate || !versionOk) {
                clientMap.insert(QStringLiteral("updateAvailable"), true);
            } else if (tgtClientVer.isEmpty() || !curClientVer.isEmpty()) {
                clientMap.insert(QStringLiteral("updateAvailable"), false);
            } else if (clientUaVal.isBool()) {
                clientMap.insert(QStringLiteral("updateAvailable"), clientUaVal.toBool());
            }
        } else if (clientCommitRelation == QLatin1String("behind")) {
            clientMap.insert(QStringLiteral("updateAvailable"), true);
        } else if (clientCommitRelation == QLatin1String("ahead") ||
                   clientCommitRelation == QLatin1String("diverged") ||
                   clientCommitRelation == QLatin1String("unknown")) {
            clientMap.insert(QStringLiteral("updateAvailable"), false);
        } else if (clientUaVal.isBool()) {
            clientMap.insert(QStringLiteral("updateAvailable"), clientUaVal.toBool());
        }
    } else if (clientUaVal.isBool() && clientUaVal.toBool()) {
        clientMap.insert(QStringLiteral("updateAvailable"), true);
    } else if (!tgtClient.isEmpty() && clientUaVal.isBool() && clientErr.isEmpty()) {
        clientMap.insert(QStringLiteral("updateAvailable"), false);
    }
    clientMap.insert(QStringLiteral("deployStatus"), QString());
    clientMap.insert(QStringLiteral("deployProgress"), 0);
    clientMap.insert(QStringLiteral("deployMessage"), QString());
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

    const bool hostsDiff = (m_Hosts != prevHosts);
    const bool clientDiff = (m_ClientStatus != prevClient);
    const bool errDiff = (m_LastError != prevError);
    const bool metaDiff = (m_RepoRoot != prevRepoRoot) ||
                          (m_BuildHostSsh != prevBuildHost) ||
                          (m_TargetSunshineCommit != prevTargetSunshine) ||
                          (m_TargetSunshineCommitShort != prevTargetSunshineShort) ||
                          (m_TargetSunshineVersion != prevTargetSunshineVer) ||
                          (m_TargetSunshineSubject != prevTargetSunshineSubject) ||
                          (m_TargetClientCommit != prevTargetClient) ||
                          (m_TargetClientCommitShort != prevTargetClientShort) ||
                          (m_TargetClientVersion != prevTargetClientVer);

    if (hostsDiff) {
        emit hostsChanged();
    }
    if (clientDiff) {
        emit clientStatusChanged();
    }
    if (errDiff) {
        emit lastErrorChanged();
    }
    if (hostsDiff || clientDiff || errDiff || metaDiff) {
        emit stateChanged();
    }
    return true;
}

void UpdateManager::startUpdate(bool includeHosts,
                                bool includeClient,
                                const QStringList& selectedKeys,
                                bool runHostTests,
                                bool forceRebuild)
{
    if (m_Updating || m_Checking || m_SavingHost) {
        return;
    }

    QStringList chosenKeys;
    if (includeHosts) {
        if (selectedKeys.isEmpty()) {
            for (const QVariant& v : std::as_const(m_Hosts)) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("selected"), true).toBool() &&
                    !isNonLinuxHostOs(m.value(QStringLiteral("hostOs")).toString()) &&
                    !isHostOffline(m)) {
                    const QString key = hostPrimaryKey(m);
                    if (!key.isEmpty()) {
                        chosenKeys.append(key);
                    }
                }
            }
        } else {
            for (const QVariant& v : std::as_const(m_Hosts)) {
                const QVariantMap m = v.toMap();
                if (isNonLinuxHostOs(m.value(QStringLiteral("hostOs")).toString()) ||
                    isHostOffline(m)) {
                    continue;
                }
                const QString key = hostPrimaryKey(m);
                if (hostMatchesSelectedKeys(m, selectedKeys, key) && !key.isEmpty()) {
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
        emit lastErrorChanged();
        emit stateChanged();
        return;
    }

    refreshToolchainPaths();
    if (m_InstallerPath.isEmpty()) {
        m_LastError = allowEnvOverrides()
            ? tr("sds-installer binary not found. Install Secure Desktop Stream Installer or set SDS_INSTALLER_BIN.")
            : tr("sds-installer binary not found. Install Secure Desktop Stream Installer.");
        emit lastErrorChanged();
        emit stateChanged();
        return;
    }

    // Reset per-target deployment status and stale errors cleanly before launch
    for (int i = 0; i < m_Hosts.size(); ++i) {
        QVariantMap m = m_Hosts.at(i).toMap();
        const QString k = hostPrimaryKey(m);
        const bool active = includeHosts &&
                            !isNonLinuxHostOs(m.value(QStringLiteral("hostOs")).toString()) &&
                            !isHostOffline(m) &&
                            hostMatchesSelectedKeys(m, chosenKeys, k);
        m.insert(QStringLiteral("deployStatus"), active ? QStringLiteral("pending") : QString());
        m.insert(QStringLiteral("deployProgress"), 0);
        m.insert(QStringLiteral("deployMessage"), active ? tr("Queued...") : QString());
        m.insert(QStringLiteral("error"), QString());
        m_Hosts[i] = m;
    }
    m_ClientStatus.insert(QStringLiteral("deployStatus"), includeClient ? QStringLiteral("pending") : QString());
    m_ClientStatus.insert(QStringLiteral("deployProgress"), 0);
    m_ClientStatus.insert(QStringLiteral("deployMessage"), includeClient ? tr("Queued...") : QString());
    m_ClientStatus.insert(QStringLiteral("error"), QString());

    const bool wasCancelling = m_Cancelling;
    const bool hadError = !m_LastError.isEmpty();
    m_Updating = true;
    m_Cancelling = false;
    m_CancelRequested = false;
    m_SawFinalResult = false;
    m_FinalResultOk = false;
    m_UpdateRequestedClient = includeClient;
    m_RestartEmitted = false;
    m_LastError.clear();
    m_StdoutBuffer.clear();
    m_StderrBuffer.clear();
    m_StdoutLineOverflow = false;
    m_StderrLineOverflow = false;
    m_OverallProgress = 2;
    m_CurrentStage = tr("Starting fleet update...");
    appendLogLine(m_CurrentStage);
    emit updatingChanged();
    if (wasCancelling) {
        emit cancellingChanged();
    }
    if (hadError) {
        emit lastErrorChanged();
    }
    emit hostsChanged();
    emit clientStatusChanged();
    emit progressChanged();
    emit stateChanged();

    stopProcessSafely(m_UpdateProcess);
    cleanupCancelControlDir();
    m_CancelTempDir = std::make_unique<QTemporaryDir>();
    if (m_CancelTempDir->isValid()) {
        QFile::setPermissions(m_CancelTempDir->path(),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        m_CancelFilePath = m_CancelTempDir->filePath(QStringLiteral("cancel.ndjson"));
    } else {
        m_CancelTempDir.reset();
        m_CancelFilePath.clear();
    }

    m_UpdateProcess = new QProcess(this);
    configureProcessGroup(m_UpdateProcess);
    m_UpdateProcess->setProcessEnvironment(buildCleanProcessEnvironment());
    if (!m_RepoRoot.isEmpty() && QFileInfo(m_RepoRoot).isDir()) {
        m_UpdateProcess->setWorkingDirectory(m_RepoRoot);
    }

    QStringList args = {
        QStringLiteral("fleet-update"),
        QStringLiteral("--hosts-stdin"),
        QStringLiteral("--ndjson"),
        QStringLiteral("--moonlight-pid"),
        QString::number(QCoreApplication::applicationPid()),
    };
    if (!m_CancelFilePath.isEmpty()) {
        args << QStringLiteral("--cancel-file") << m_CancelFilePath;
    }
    if (!m_RepoRoot.isEmpty() && m_PassRepoRoot) {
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
    if (forceRebuild) {
        args << QStringLiteral("--force");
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
            const bool wasCancelling = m_Cancelling;
            const bool cancelled = m_CancelRequested;
            m_Updating = false;
            m_Cancelling = false;
            m_CancelRequested = false;
            stopProcessSafely(m_UpdateProcess);
            cleanupCancelControlDir();
            m_LastError = tr("Fleet update process error (%1)").arg(static_cast<int>(err));
            m_CurrentStage = tr("Update failed to start");
            m_OverallProgress = 0;
            appendLogLine(m_LastError);
            finalizeInProgressTargets(cancelled);
            emit updatingChanged();
            if (wasCancelling) {
                emit cancellingChanged();
            }
            emit lastErrorChanged();
            emit progressChanged();
            emit stateChanged();
            emit updateCompleted(false, m_LastError);
        }
    });

    m_UpdateProcess->start(m_InstallerPath, args);
    if (m_UpdateProcess) {
        m_UpdateProcess->write(payload);
        m_UpdateProcess->closeWriteChannel();
    }
}

void UpdateManager::onUpdateReadyReadStdout()
{
    if (!m_UpdateProcess) {
        return;
    }
    const QByteArray chunk = m_UpdateProcess->readAllStandardOutput();
    if (chunk.isEmpty()) {
        return;
    }
    qsizetype start = 0;
    while (start < chunk.size()) {
        const qsizetype nl = chunk.indexOf('\n', start);
        const bool hasNewline = (nl >= 0);
        const qsizetype end = hasNewline ? nl : chunk.size();
        const qsizetype sliceLen = end - start;

        if (m_StdoutLineOverflow) {
            if (hasNewline) {
                m_StdoutLineOverflow = false;
                m_StdoutBuffer.clear();
            }
        } else if (m_StdoutBuffer.size() + sliceLen > kMaxUpdateStdoutLineBytes) {
            m_StdoutLineOverflow = true;
            m_StdoutBuffer.clear();
            appendLogLine(tr("Dropped oversized stdout NDJSON line (>256 KiB)."));
        } else {
            m_StdoutBuffer.append(chunk.constData() + start, static_cast<int>(sliceLen));
            if (hasNewline) {
                const QByteArray line = m_StdoutBuffer.trimmed();
                m_StdoutBuffer.clear();
                if (!line.isEmpty()) {
                    processNdjsonLine(line);
                }
            }
        }
        start = hasNewline ? (nl + 1) : chunk.size();
    }
}

void UpdateManager::onUpdateReadyReadStderr()
{
    if (!m_UpdateProcess) {
        return;
    }
    const QByteArray chunk = m_UpdateProcess->readAllStandardError();
    if (chunk.isEmpty()) {
        return;
    }
    qsizetype start = 0;
    while (start < chunk.size()) {
        const qsizetype nl = chunk.indexOf('\n', start);
        const bool hasNewline = (nl >= 0);
        const qsizetype end = hasNewline ? nl : chunk.size();
        const qsizetype sliceLen = end - start;

        if (m_StderrLineOverflow) {
            if (hasNewline) {
                m_StderrLineOverflow = false;
                m_StderrBuffer.clear();
            }
        } else if (m_StderrBuffer.size() + sliceLen > kMaxUpdateStderrLineBytes) {
            const qsizetype take = qMax<qsizetype>(0, kMaxUpdateStderrLineBytes - m_StderrBuffer.size());
            if (take > 0) {
                m_StderrBuffer.append(chunk.constData() + start, static_cast<int>(take));
            }
            const QString partial = QString::fromUtf8(m_StderrBuffer).trimmed();
            m_StderrBuffer.clear();
            m_StderrLineOverflow = !hasNewline;
            if (!partial.isEmpty()) {
                appendLogLine(QStringLiteral("[stderr] ") + partial + QStringLiteral(" [truncated]"));
            }
        } else {
            m_StderrBuffer.append(chunk.constData() + start, static_cast<int>(sliceLen));
            if (hasNewline) {
                const QString trimmed = QString::fromUtf8(m_StderrBuffer).trimmed();
                m_StderrBuffer.clear();
                if (!trimmed.isEmpty()) {
                    appendLogLine(QStringLiteral("[stderr] ") + trimmed);
                }
            }
        }
        start = hasNewline ? (nl + 1) : chunk.size();
    }
}

void UpdateManager::finalizeInProgressTargets(bool cancelled)
{
    const QString fallbackFailMsg = !m_LastError.isEmpty() ? m_LastError : tr("Failed before starting.");
    const QString queuedText = tr("Queued...");
    bool hostsChangedFlag = false;
    for (int i = 0; i < m_Hosts.size(); ++i) {
        QVariantMap m = m_Hosts.at(i).toMap();
        const QString ds = m.value(QStringLiteral("deployStatus")).toString();
        const bool wasCancelling = (ds == QStringLiteral("cancelling"));
        if (ds == QStringLiteral("pending") ||
            ds == QStringLiteral("running") ||
            ds == QStringLiteral("info") ||
            wasCancelling) {
            const bool targetCancelled = cancelled || wasCancelling;
            m.insert(QStringLiteral("deployStatus"),
                     targetCancelled ? QStringLiteral("cancelled") : QStringLiteral("failed"));
            if (targetCancelled) {
                m.insert(QStringLiteral("deployProgress"), 100);
                m.insert(QStringLiteral("deployMessage"), tr("Cancelled"));
            } else {
                const QString msg = m.value(QStringLiteral("deployMessage")).toString();
                if (msg.isEmpty() || msg == queuedText) {
                    m.insert(QStringLiteral("deployMessage"),
                             ds == QStringLiteral("pending") ? tr("Failed before starting.") : fallbackFailMsg);
                }
            }
            m_Hosts[i] = m;
            hostsChangedFlag = true;
        }
    }
    if (hostsChangedFlag) {
        emit hostsChanged();
    }

    const QString cds = m_ClientStatus.value(QStringLiteral("deployStatus")).toString();
    const bool clientWasCancelling = (cds == QStringLiteral("cancelling"));
    if (cds == QStringLiteral("pending") ||
        cds == QStringLiteral("running") ||
        cds == QStringLiteral("info") ||
        clientWasCancelling) {
        const bool targetCancelled = cancelled || clientWasCancelling;
        m_ClientStatus.insert(QStringLiteral("deployStatus"),
                              targetCancelled ? QStringLiteral("cancelled") : QStringLiteral("failed"));
        if (targetCancelled) {
            m_ClientStatus.insert(QStringLiteral("deployProgress"), 100);
            m_ClientStatus.insert(QStringLiteral("deployMessage"), tr("Cancelled"));
        } else {
            const QString msg = m_ClientStatus.value(QStringLiteral("deployMessage")).toString();
            if (msg.isEmpty() || msg == queuedText) {
                m_ClientStatus.insert(QStringLiteral("deployMessage"),
                                      cds == QStringLiteral("pending") ? tr("Failed before starting.") : fallbackFailMsg);
            }
        }
        emit clientStatusChanged();
    }
}

void UpdateManager::onUpdateProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    onUpdateReadyReadStdout();
    onUpdateReadyReadStderr();
    const QByteArray tail = m_StdoutBuffer.trimmed();
    m_StdoutBuffer.clear();
    m_StdoutLineOverflow = false;
    if (!tail.isEmpty()) {
        processNdjsonLine(tail);
    }
    const QString errTail = QString::fromUtf8(m_StderrBuffer).trimmed();
    m_StderrBuffer.clear();
    m_StderrLineOverflow = false;
    if (!errTail.isEmpty()) {
        appendLogLine(QStringLiteral("[stderr] ") + errTail);
    }
    stopProcessSafely(m_UpdateProcess);
    cleanupCancelControlDir();

    if (!m_Updating) {
        return;
    }
    const bool wasCancelled = m_CancelRequested;
    const bool wasCancelling = m_Cancelling;
    m_Updating = false;
    m_Cancelling = false;
    m_CancelRequested = false;
    emit updatingChanged();
    if (wasCancelling) {
        emit cancellingChanged();
    }

    const QString prevError = m_LastError;
    const QString prevStage = m_CurrentStage;
    const int prevProgress = m_OverallProgress;

    const bool ok = !wasCancelled &&
                    m_SawFinalResult &&
                    m_FinalResultOk &&
                    exitStatus == QProcess::NormalExit &&
                    exitCode == 0 &&
                    m_LastError.isEmpty();
    if (wasCancelled) {
        m_LastError = tr("Fleet update cancelled.");
        m_CurrentStage = tr("Update cancelled");
    } else if (!m_SawFinalResult && exitStatus == QProcess::NormalExit && exitCode == 0 && m_LastError.isEmpty()) {
        m_LastError = tr("Installer exited without a final result.");
        m_CurrentStage = tr("Update failed");
    } else if (!ok && m_LastError.isEmpty()) {
        m_LastError = tr("Fleet update finished with exit code %1").arg(exitCode);
        m_CurrentStage = tr("Update failed");
    }
    if (!ok || wasCancelled || !m_SawFinalResult) {
        finalizeInProgressTargets(wasCancelled);
    }
    if (ok && m_OverallProgress < 100) {
        m_OverallProgress = 100;
    }
    if (m_LastError != prevError) {
        emit lastErrorChanged();
    }
    if (m_CurrentStage != prevStage || m_OverallProgress != prevProgress) {
        emit progressChanged();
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
    const QString type = readJsonString(obj, "type");

    if (type == QStringLiteral("final_result")) {
        m_SawFinalResult = true;
        const QVariantList prevHosts = m_Hosts;
        const QVariantMap prevClient = m_ClientStatus;
        const QString prevError = m_LastError;
        const QString prevStage = m_CurrentStage;
        const int prevProgress = m_OverallProgress;

        const QJsonObject res = obj.value(QStringLiteral("result")).toObject();
        const bool ok = res.value(QStringLiteral("ok")).toBool();
        m_FinalResultOk = ok;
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
                if (status == QStringLiteral("updated") || status == QStringLiteral("up_to_date")) {
                    if (isSafeCommitHex(newCommit)) {
                        item.insert(QStringLiteral("currentCommit"), newCommit);
                        item.insert(QStringLiteral("currentCommitShort"), shortCommit(newCommit));
                        item.insert(QStringLiteral("deployedCommit"), newCommit);
                        item.insert(QStringLiteral("updateAvailable"), false);
                        if (status == QStringLiteral("updated") ||
                            commitsMatch(newCommit, m_TargetSunshineCommit)) {
                            item.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
                        }
                    }
                    const QString newVer = readJsonString(ho, "new_version").trimmed();
                    if (isSafeVersionToken(newVer)) {
                        item.insert(QStringLiteral("currentVersion"), newVer);
                    } else if (!m_TargetSunshineVersion.isEmpty()) {
                        item.insert(QStringLiteral("currentVersion"), m_TargetSunshineVersion);
                    }
                }
                if (status == QStringLiteral("cancelled") &&
                    item.value(QStringLiteral("deployMessage")).toString() == tr("Cancelling...")) {
                    item.insert(QStringLiteral("deployMessage"), tr("Cancelled"));
                }
                const QString hostErr = readJsonString(ho, "error");
                if (!hostErr.isEmpty()) {
                    if (status == QStringLiteral("skipped")) {
                        item.insert(QStringLiteral("deployMessage"), hostErr);
                    } else {
                        item.insert(QStringLiteral("error"), hostErr);
                        item.insert(QStringLiteral("deployMessage"), hostErr);
                    }
                }
                item.insert(QStringLiteral("pqTlsOk"), ho.value(QStringLiteral("pq_tls_verified")).toBool());
                m_Hosts[idx] = item;
            }
        }
        const bool clientSwapSpawned = res.value(QStringLiteral("client_swap_spawned")).toBool();
        if (ok &&
            !res.value(QStringLiteral("dry_run")).toBool() &&
            clientSwapSpawned) {
            if (!m_TargetClientCommit.isEmpty()) {
                m_ClientStatus.insert(QStringLiteral("currentCommit"), m_TargetClientCommit);
                m_ClientStatus.insert(QStringLiteral("currentCommitShort"), shortCommit(m_TargetClientCommit));
            }
            if (!m_TargetClientVersion.isEmpty()) {
                m_ClientStatus.insert(QStringLiteral("currentVersion"), m_TargetClientVersion);
            }
            m_ClientStatus.insert(QStringLiteral("clientDirty"), false);
            m_ClientStatus.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
            m_ClientStatus.insert(QStringLiteral("updateAvailable"), false);
            m_ClientStatus.insert(QStringLiteral("deployProgress"), 100);
            const QString clientStatusStr = m_ClientStatus.value(QStringLiteral("deployStatus")).toString();
            if (clientStatusStr == QStringLiteral("pending") || clientStatusStr == QStringLiteral("running")) {
                m_ClientStatus.insert(QStringLiteral("deployStatus"), QStringLiteral("updated"));
            }
        }
        if (!ok) {
            const QJsonArray errs = res.value(QStringLiteral("errors")).toArray();
            QStringList errList;
            auto appendUniqueErr = [&errList](const QString& s) {
                const QString trimmed = s.trimmed();
                if (!trimmed.isEmpty() && !errList.contains(trimmed)) {
                    errList.append(trimmed);
                }
            };
            for (const QJsonValue& ev : errs) {
                if (ev.isString()) {
                    appendUniqueErr(ev.toString());
                }
            }
            if (!m_LastError.isEmpty()) {
                appendUniqueErr(m_LastError);
            }
            if (!errList.isEmpty()) {
                m_LastError = errList.join(QStringLiteral("; "));
            } else if (!summary.isEmpty()) {
                m_LastError = summary;
            } else {
                m_LastError = tr("Fleet update failed.");
            }

            const QString clientDeployStatus = m_ClientStatus.value(QStringLiteral("deployStatus")).toString();
            const QString clientErr = m_ClientStatus.value(QStringLiteral("error")).toString();
            bool clientErrorMentioned = !clientErr.isEmpty() ||
                                        clientDeployStatus == QStringLiteral("error");
            if (!clientErrorMentioned) {
                for (const QString& e : std::as_const(errList)) {
                    if (e.contains(QStringLiteral("Mac client"), Qt::CaseInsensitive) ||
                        e.contains(QStringLiteral("swap failed"), Qt::CaseInsensitive) ||
                        e.contains(QStringLiteral("client swap"), Qt::CaseInsensitive) ||
                        e.contains(QStringLiteral("client-swap"), Qt::CaseInsensitive) ||
                        e.contains(QStringLiteral("apply-client-swap"), Qt::CaseInsensitive) ||
                        e.contains(QStringLiteral("build-client"), Qt::CaseInsensitive) ||
                        e.contains(QStringLiteral("Moonlight"), Qt::CaseInsensitive)) {
                        clientErrorMentioned = true;
                        break;
                    }
                }
            }
            const bool clientInProgress =
                clientDeployStatus == QStringLiteral("pending") ||
                clientDeployStatus == QStringLiteral("running") ||
                clientDeployStatus == QStringLiteral("info");
            const bool clientBuiltButFailed =
                clientDeployStatus == QStringLiteral("ok") &&
                !clientSwapSpawned &&
                clientErrorMentioned;
            const bool clientProtected =
                clientDeployStatus == QStringLiteral("cancelled") ||
                clientDeployStatus == QStringLiteral("cancelling") ||
                clientDeployStatus == QStringLiteral("warn") ||
                clientDeployStatus == QStringLiteral("updated") ||
                clientDeployStatus == QStringLiteral("up_to_date");
            const bool clientHadActivity = m_UpdateRequestedClient ||
                                           !clientDeployStatus.isEmpty() ||
                                           !clientErr.isEmpty();
            if (clientHadActivity &&
                !clientProtected &&
                (clientInProgress || clientErrorMentioned || clientBuiltButFailed)) {
                m_ClientStatus.insert(QStringLiteral("deployStatus"), QStringLiteral("failed"));
                if (m_ClientStatus.value(QStringLiteral("deployMessage")).toString() == tr("Queued...")) {
                    m_ClientStatus.insert(QStringLiteral("deployMessage"), tr("Failed before starting."));
                }
            }
        }
        if (ok) {
            m_OverallProgress = 100;
        }
        const bool hostsDiff = (m_Hosts != prevHosts);
        const bool clientDiff = (m_ClientStatus != prevClient);
        const bool errDiff = (m_LastError != prevError);
        if (hostsDiff) {
            emit hostsChanged();
        }
        if (clientDiff) {
            emit clientStatusChanged();
        }
        if (errDiff) {
            emit lastErrorChanged();
        }
        if (m_CurrentStage != prevStage || m_OverallProgress != prevProgress) {
            emit progressChanged();
        }
        if (hostsDiff || clientDiff || errDiff) {
            emit stateChanged();
        }
        return true;
    }

    const QString phase = readJsonString(obj, "phase");
    const QString target = readJsonString(obj, "target");
    const QString status = readJsonString(obj, "status");
    const int pct = qBound(0, obj.value(QStringLiteral("progress_pct")).toInt(m_OverallProgress), 100);
    const QString message = readJsonString(obj, "message");

    const QString prevStage = m_CurrentStage;
    const int prevProgress = m_OverallProgress;
    const QString prevError = m_LastError;

    const bool isTerminalSummary =
        (phase == QStringLiteral("summary") || type == QStringLiteral("summary")) &&
        status != QStringLiteral("error") &&
        status != QStringLiteral("failed");
    if (isTerminalSummary && pct == 100) {
        m_OverallProgress = 100;
    } else if (pct > m_OverallProgress && pct < 100) {
        m_OverallProgress = pct;
    }
    if (!message.isEmpty()) {
        m_CurrentStage = message;
        appendLogLine(QStringLiteral("[%1] %2").arg(target.isEmpty() ? phase : target, message));
    }

    bool hostsModified = false;
    bool clientModified = false;
    bool emitRestart = false;

    const bool isInfoOnly = (status == QStringLiteral("info") && !obj.contains(QStringLiteral("host_result")));
    auto isTerminalForCancelling = [](const QString& s, int p, bool isClient) {
        if (s == QStringLiteral("cancelled") ||
            s == QStringLiteral("skipped") ||
            s == QStringLiteral("updated") ||
            s == QStringLiteral("up_to_date") ||
            s == QStringLiteral("failed") ||
            s == QStringLiteral("rolled_back") ||
            s == QStringLiteral("error") ||
            s == QStringLiteral("restarting_client")) {
            return true;
        }
        if (s == QStringLiteral("ok")) {
            return !isClient || p >= 100;
        }
        return false;
    };
    auto isAlreadyTerminalState = [](const QString& s, int curPct, bool isClient) {
        if (s == QStringLiteral("cancelled") ||
            s == QStringLiteral("skipped") ||
            s == QStringLiteral("updated") ||
            s == QStringLiteral("up_to_date") ||
            s == QStringLiteral("failed") ||
            s == QStringLiteral("rolled_back") ||
            s == QStringLiteral("error") ||
            s == QStringLiteral("restarting_client")) {
            return true;
        }
        if (s == QStringLiteral("ok")) {
            return !isClient || curPct >= 100;
        }
        return false;
    };

    if (phase == QStringLiteral("build-host") || target == QStringLiteral("build-host")) {
        for (int i = 0; i < m_Hosts.size(); ++i) {
            const QVariantMap prevItem = m_Hosts.at(i).toMap();
            const QString ds = prevItem.value(QStringLiteral("deployStatus")).toString();
            if (ds != QStringLiteral("pending") && ds != QStringLiteral("running")) {
                continue;
            }
            QVariantMap item = prevItem;
            const int prevPct = item.value(QStringLiteral("deployProgress")).toInt(0);
            item.insert(QStringLiteral("deployProgress"), qMax(prevPct, qMin(pct, 55)));
            if (!isInfoOnly) {
                if (status == QStringLiteral("running") || status == QStringLiteral("ok")) {
                    item.insert(QStringLiteral("deployStatus"), QStringLiteral("running"));
                } else if (status == QStringLiteral("cancelled")) {
                    item.insert(QStringLiteral("deployStatus"), QStringLiteral("cancelled"));
                    item.insert(QStringLiteral("deployProgress"), 100);
                }
                if (!message.isEmpty()) {
                    item.insert(QStringLiteral("deployMessage"), message);
                }
            }
            if (item != prevItem) {
                m_Hosts[i] = item;
                hostsModified = true;
            }
        }
    } else if (target == QStringLiteral("client")) {
        QVariantMap updatedClient = m_ClientStatus;
        const QString prevDs = updatedClient.value(QStringLiteral("deployStatus")).toString();
        const int prevPct = updatedClient.value(QStringLiteral("deployProgress")).toInt(0);
        const bool alreadyTerminal = isAlreadyTerminalState(prevDs, prevPct, true);
        if (!alreadyTerminal) {
            if (!isInfoOnly || prevDs == QStringLiteral("pending") || prevDs == QStringLiteral("running")) {
                updatedClient.insert(QStringLiteral("deployProgress"), qMax(prevPct, pct));
            }
            if (!isInfoOnly) {
                const bool canUpdateFromCancelling =
                    (prevDs != QStringLiteral("cancelling")) || isTerminalForCancelling(status, pct, true);
                if (!status.isEmpty() && status != QStringLiteral("info") && canUpdateFromCancelling) {
                    updatedClient.insert(QStringLiteral("deployStatus"), status);
                }
                if (!message.isEmpty() && canUpdateFromCancelling) {
                    updatedClient.insert(QStringLiteral("deployMessage"), message);
                }
                if (status == QStringLiteral("restarting_client")) {
                    if (!m_TargetClientCommit.isEmpty()) {
                        updatedClient.insert(QStringLiteral("currentCommit"), m_TargetClientCommit);
                        updatedClient.insert(QStringLiteral("currentCommitShort"), shortCommit(m_TargetClientCommit));
                    }
                    if (!m_TargetClientVersion.isEmpty()) {
                        updatedClient.insert(QStringLiteral("currentVersion"), m_TargetClientVersion);
                    }
                    updatedClient.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
                    updatedClient.insert(QStringLiteral("updateAvailable"), false);
                    if (!m_RestartEmitted) {
                        m_RestartEmitted = true;
                        emitRestart = true;
                    }
                }
            }
        }
        if (updatedClient != m_ClientStatus) {
            m_ClientStatus = updatedClient;
            clientModified = true;
        }
    } else if (!target.isEmpty() && target != QStringLiteral("fleet")) {
        const int idx = findHostIndexByKey(target);
        if (idx >= 0) {
            const QVariantMap prevItem = m_Hosts.at(idx).toMap();
            QVariantMap item = prevItem;
            const QString prevDs = prevItem.value(QStringLiteral("deployStatus")).toString();
            const int prevPct = prevItem.value(QStringLiteral("deployProgress")).toInt(0);
            const bool alreadyTerminal = isAlreadyTerminalState(prevDs, prevPct, false);
            if (!alreadyTerminal) {
                if (!isInfoOnly || prevDs == QStringLiteral("pending") || prevDs == QStringLiteral("running")) {
                    item.insert(QStringLiteral("deployProgress"), qMax(prevPct, pct));
                }
                if (!isInfoOnly) {
                    const bool canUpdateFromCancelling =
                        (prevDs != QStringLiteral("cancelling")) || isTerminalForCancelling(status, pct, false);
                    if (!status.isEmpty() && status != QStringLiteral("info") && canUpdateFromCancelling) {
                        item.insert(QStringLiteral("deployStatus"), status);
                    }
                    if (!message.isEmpty() && canUpdateFromCancelling) {
                        item.insert(QStringLiteral("deployMessage"), message);
                    }
                    if (obj.contains(QStringLiteral("host_result")) && obj.value(QStringLiteral("host_result")).isObject()) {
                        const QJsonObject hr = obj.value(QStringLiteral("host_result")).toObject();
                        const QString hrStatus = readJsonString(hr, "status");
                        if (!hrStatus.isEmpty() && hrStatus != QStringLiteral("info") &&
                            (prevDs != QStringLiteral("cancelling") || isTerminalForCancelling(hrStatus, pct, false))) {
                            item.insert(QStringLiteral("deployStatus"), hrStatus);
                        }
                        const QString newCommit = readJsonString(hr, "new_commit").trimmed().toLower();
                        if (hrStatus == QStringLiteral("updated") || hrStatus == QStringLiteral("up_to_date")) {
                            if (isSafeCommitHex(newCommit)) {
                                item.insert(QStringLiteral("currentCommit"), newCommit);
                                item.insert(QStringLiteral("currentCommitShort"), shortCommit(newCommit));
                                item.insert(QStringLiteral("deployedCommit"), newCommit);
                                item.insert(QStringLiteral("updateAvailable"), false);
                                if (hrStatus == QStringLiteral("updated") ||
                                    commitsMatch(newCommit, m_TargetSunshineCommit)) {
                                    item.insert(QStringLiteral("commitRelation"), QStringLiteral("equal"));
                                }
                            }
                            const QString newVer = readJsonString(hr, "new_version").trimmed();
                            if (isSafeVersionToken(newVer)) {
                                item.insert(QStringLiteral("currentVersion"), newVer);
                            } else if (!m_TargetSunshineVersion.isEmpty()) {
                                item.insert(QStringLiteral("currentVersion"), m_TargetSunshineVersion);
                            }
                        }
                        const QString hrErr = readJsonString(hr, "error");
                        if (!hrErr.isEmpty()) {
                            if (hrStatus == QStringLiteral("skipped")) {
                                if (message.isEmpty() || !canUpdateFromCancelling) {
                                    item.insert(QStringLiteral("deployMessage"), hrErr);
                                }
                            } else {
                                item.insert(QStringLiteral("error"), hrErr);
                            }
                        }
                        item.insert(QStringLiteral("pqTlsOk"), hr.value(QStringLiteral("pq_tls_verified")).toBool());
                    }
                }
            }
            if (item != prevItem) {
                m_Hosts[idx] = item;
                hostsModified = true;
            }
        }
    }

    if (status == QStringLiteral("error") && !message.isEmpty() && m_LastError.isEmpty()) {
        m_LastError = message;
    }

    if (hostsModified) {
        emit hostsChanged();
    }
    if (clientModified) {
        emit clientStatusChanged();
    }
    if (m_LastError != prevError) {
        emit lastErrorChanged();
    }
    if (m_CurrentStage != prevStage || m_OverallProgress != prevProgress) {
        emit progressChanged();
    }
    if (hostsModified || clientModified || m_LastError != prevError) {
        emit stateChanged();
    }
    if (emitRestart) {
        QTimer::singleShot(150, this, &UpdateManager::restartingForClientUpdate);
    }
    return true;
}

void UpdateManager::setHostSelected(const QString& key, bool selected)
{
    const int idx = findHostIndexByKey(key);
    if (idx < 0) {
        return;
    }
    QVariantMap item = m_Hosts.at(idx).toMap();
    if (isNonLinuxHostOs(item.value(QStringLiteral("hostOs")).toString()) || isHostOffline(item)) {
        selected = false;
    }
    if (item.value(QStringLiteral("selected")).toBool() == selected) {
        return;
    }
    item.insert(QStringLiteral("selected"), selected);
    m_Hosts[idx] = item;
    emit hostsChanged();
    emit stateChanged();
}

bool UpdateManager::saveHostSshTarget(const QString& uuid,
                                      const QString& hostIp,
                                      const QString& sshTarget)
{
    if (m_Updating || m_Checking || m_SavingHost ||
        (m_SaveHostProcess && m_SaveHostProcess->state() != QProcess::NotRunning)) {
        return false;
    }

    if (!m_LastError.isEmpty()) {
        m_LastError.clear();
        emit lastErrorChanged();
        emit stateChanged();
    }

    const QString cleanUuid = uuid.trimmed();
    const QString cleanIp = hostIp.trimmed();
    const QString cleanSsh = sshTarget.trimmed();
    const QString hostKey = !cleanUuid.isEmpty() ? cleanUuid : cleanIp;
    if (!isSafeUuid(cleanUuid) || !isSafeHostIpOrName(cleanIp) || !isSafeSshTarget(cleanSsh)) {
        m_LastError = cleanSsh.contains(QLatin1Char('%'))
            ? tr("Invalid SSH target (link-local IPv6 zone IDs with '%' are not supported).")
            : tr("Invalid host or SSH target (must be non-empty, no leading '-', shell-safe characters only).");
        emit lastErrorChanged();
        emit stateChanged();
        emit saveHostCompleted(false, hostKey);
        return false;
    }
    refreshToolchainPaths();
    if (m_InstallerPath.isEmpty()) {
        m_LastError = allowEnvOverrides()
            ? tr("sds-installer binary not found. Install Secure Desktop Stream Installer or set SDS_INSTALLER_BIN.")
            : tr("sds-installer binary not found. Install Secure Desktop Stream Installer.");
        emit lastErrorChanged();
        emit stateChanged();
        emit saveHostCompleted(false, hostKey);
        return false;
    }

    m_PendingSaveUuid = cleanUuid;
    m_PendingSaveHostIp = cleanIp;
    m_PendingSaveSshTarget = cleanSsh;
    m_SaveHostStdoutBuffer.clear();
    m_SaveHostStderrBuffer.clear();
    m_SavingHost = true;
    emit savingHostChanged();
    emit stateChanged();

    stopProcessSafely(m_SaveHostProcess);
    m_SaveHostProcess = new QProcess(this);
    configureProcessGroup(m_SaveHostProcess);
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
    connect(m_SaveHostProcess, &QProcess::readyReadStandardOutput, this, [this]() {
        if (m_SaveHostProcess) {
            appendCappedBytes(m_SaveHostStdoutBuffer, m_SaveHostProcess->readAllStandardOutput(), kMaxProcessErrorBytes);
        }
    });
    connect(m_SaveHostProcess, &QProcess::readyReadStandardError, this, [this]() {
        if (m_SaveHostProcess) {
            appendCappedBytes(m_SaveHostStderrBuffer, m_SaveHostProcess->readAllStandardError(), kMaxProcessErrorBytes);
        }
    });
    connect(m_SaveHostProcess,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this,
            &UpdateManager::onSaveHostFinished);
    connect(m_SaveHostProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            appendLogLine(tr("Save SSH target process warning (%1)").arg(static_cast<int>(err)));
            return;
        }
        if (m_SaveHostTimeoutTimer) {
            m_SaveHostTimeoutTimer->stop();
        }
        const QString failedKey = !m_PendingSaveUuid.isEmpty() ? m_PendingSaveUuid : m_PendingSaveHostIp;
        m_PendingSaveUuid.clear();
        m_PendingSaveHostIp.clear();
        m_PendingSaveSshTarget.clear();
        m_SaveHostStdoutBuffer.clear();
        m_SaveHostStderrBuffer.clear();
        stopProcessSafely(m_SaveHostProcess);
        if (m_SavingHost) {
            m_SavingHost = false;
            emit savingHostChanged();
        }
        m_LastError = tr("Failed starting fleet-save-host (%1)").arg(static_cast<int>(err));
        emit lastErrorChanged();
        emit stateChanged();
        emit saveHostCompleted(false, failedKey);
    });
    if (m_SaveHostTimeoutTimer) {
        m_SaveHostTimeoutTimer->start();
    }
    m_SaveHostProcess->start(m_InstallerPath, args);
    if (m_SaveHostProcess) {
        m_SaveHostProcess->closeWriteChannel();
    }
    return m_SavingHost;
}

void UpdateManager::onSaveHostTimeout()
{
    if (!m_SavingHost) {
        return;
    }
    const QString hostKey = !m_PendingSaveUuid.isEmpty() ? m_PendingSaveUuid : m_PendingSaveHostIp;
    m_PendingSaveUuid.clear();
    m_PendingSaveHostIp.clear();
    m_PendingSaveSshTarget.clear();
    m_SaveHostStdoutBuffer.clear();
    m_SaveHostStderrBuffer.clear();
    m_SavingHost = false;
    stopProcessSafely(m_SaveHostProcess);
    m_LastError = tr("Saving SSH target timed out after 15 seconds.");
    appendLogLine(m_LastError);
    emit savingHostChanged();
    emit lastErrorChanged();
    emit stateChanged();
    emit saveHostCompleted(false, hostKey);
}

void UpdateManager::onSaveHostFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (m_SaveHostTimeoutTimer) {
        m_SaveHostTimeoutTimer->stop();
    }
    if (m_SaveHostProcess) {
        appendCappedBytes(m_SaveHostStdoutBuffer, m_SaveHostProcess->readAllStandardOutput(), kMaxProcessErrorBytes);
        appendCappedBytes(m_SaveHostStderrBuffer, m_SaveHostProcess->readAllStandardError(), kMaxProcessErrorBytes);
    }
    stopProcessSafely(m_SaveHostProcess);

    const QByteArray errText = m_SaveHostStderrBuffer;
    const QString pendingUuid = m_PendingSaveUuid;
    const QString pendingIp = m_PendingSaveHostIp;
    const QString pendingSsh = m_PendingSaveSshTarget;
    m_PendingSaveUuid.clear();
    m_PendingSaveHostIp.clear();
    m_PendingSaveSshTarget.clear();
    m_SaveHostStdoutBuffer.clear();
    m_SaveHostStderrBuffer.clear();

    if (!m_SavingHost) {
        return;
    }
    m_SavingHost = false;
    emit savingHostChanged();

    const QString hostKey = !pendingUuid.isEmpty() ? pendingUuid : pendingIp;
    if (exitStatus != QProcess::NormalExit || exitCode != 0) {
        m_LastError = QString::fromUtf8(errText).trimmed();
        if (m_LastError.isEmpty()) {
            m_LastError = tr("Failed saving SSH target (exit %1)").arg(exitCode);
        }
        emit lastErrorChanged();
        emit stateChanged();
        emit saveHostCompleted(false, hostKey);
        return;
    }

    const int idx = findHostIndexByKey(hostKey);
    if (idx >= 0) {
        QVariantMap item = m_Hosts.at(idx).toMap();
        item.insert(QStringLiteral("sshTarget"), pendingSsh);
        item.insert(QStringLiteral("installDir"), QString());
        item.insert(QStringLiteral("serviceName"), QString());
        item.insert(QStringLiteral("error"), QString());
        item.insert(QStringLiteral("deployStatus"), QString());
        item.insert(QStringLiteral("deployProgress"), 0);
        item.insert(QStringLiteral("deployMessage"), QString());
        m_Hosts[idx] = item;
        emit hostsChanged();
        emit stateChanged();
    }
    emit saveHostCompleted(true, hostKey);
    checkForUpdates();
}

void UpdateManager::cleanupCancelControlDir()
{
    m_CancelFilePath.clear();
    m_CancelTempDir.reset();
}

bool UpdateManager::cancelTarget(const QString& targetKey)
{
    if (!m_Updating || m_Cancelling || m_CancelFilePath.isEmpty()) {
        return false;
    }
    const QString key = targetKey.trimmed();
    if (key.isEmpty() || key.size() > 128) {
        return false;
    }
    for (const QChar ch : key) {
        if (ch.unicode() < 0x20 || ch.unicode() == 0x7f) {
            return false;
        }
    }

    int hostIdx = -1;
    const bool isClient = (key == QLatin1String("client"));
    if (isClient) {
        const QString ds = m_ClientStatus.value(QStringLiteral("deployStatus")).toString();
        if (ds != QStringLiteral("pending") && ds != QStringLiteral("running")) {
            return false;
        }
    } else {
        hostIdx = findHostIndexByKey(key);
        if (hostIdx < 0) {
            return false;
        }
        const QString ds = m_Hosts.at(hostIdx).toMap().value(QStringLiteral("deployStatus")).toString();
        if (ds != QStringLiteral("pending") && ds != QStringLiteral("running")) {
            return false;
        }
    }

    if (QFileInfo(m_CancelFilePath).isSymLink()) {
        return false;
    }
    const QByteArray payload = QJsonDocument(QJsonObject{{QStringLiteral("target"), key}}).toJson(QJsonDocument::Compact) + '\n';
#ifdef Q_OS_UNIX
    const QByteArray nativePath = QFile::encodeName(m_CancelFilePath);
    const int fd = ::open(nativePath.constData(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return false;
    }
    QFile f;
    if (!f.open(fd, QIODevice::WriteOnly | QIODevice::Append, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
#else
    QFile f(m_CancelFilePath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) {
        return false;
    }
    QFile::setPermissions(m_CancelFilePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif
    if (f.write(payload) != payload.size() || !f.flush()) {
        f.close();
        return false;
    }
    f.close();

    if (isClient) {
        m_ClientStatus.insert(QStringLiteral("deployStatus"), QStringLiteral("cancelling"));
        m_ClientStatus.insert(QStringLiteral("deployMessage"), tr("Cancelling..."));
        emit clientStatusChanged();
    } else {
        QVariantMap item = m_Hosts.at(hostIdx).toMap();
        item.insert(QStringLiteral("deployStatus"), QStringLiteral("cancelling"));
        item.insert(QStringLiteral("deployMessage"), tr("Cancelling..."));
        m_Hosts[hostIdx] = item;
        emit hostsChanged();
    }
    appendLogLine(tr("Requested cancellation for %1").arg(key));
    emit stateChanged();
    return true;
}

void UpdateManager::cancelUpdate()
{
    if (!m_Updating || m_Cancelling) {
        return;
    }
    if (!m_UpdateProcess) {
        return;
    }
    m_Cancelling = true;
    m_CancelRequested = true;
    m_CurrentStage = tr("Cancelling update...");
    appendLogLine(tr("Cancelling active update..."));
    emit cancellingChanged();
    emit progressChanged();
    emit stateChanged();

    QPointer<QProcess> proc(m_UpdateProcess);
#if defined(Q_OS_UNIX) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const qint64 pid = proc->processId();
    if (pid > 0) {
        ::kill(-static_cast<pid_t>(pid), SIGTERM);
    }
#endif
    proc->terminate();
    QTimer::singleShot(3000, this, [proc]() {
        if (proc && proc->state() != QProcess::NotRunning) {
#if defined(Q_OS_UNIX) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            const qint64 killPid = proc->processId();
            if (killPid > 0) {
                ::kill(-static_cast<pid_t>(killPid), SIGKILL);
            }
#endif
            proc->kill();
        }
    });
}

void UpdateManager::cancelAndWaitForShutdown()
{
    if (m_Updating) {
        cancelUpdate();
    }
    QPointer<QProcess> proc(m_UpdateProcess);
    if (proc && proc->state() != QProcess::NotRunning) {
        if (!proc->waitForFinished(2500) && proc && proc->state() != QProcess::NotRunning) {
#if defined(Q_OS_UNIX) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            const qint64 killPid = proc->processId();
            if (killPid > 0) {
                ::kill(-static_cast<pid_t>(killPid), SIGKILL);
            }
#endif
            proc->kill();
            proc->waitForFinished(500);
        }
    }
    if (m_Updating) {
        stopProcessSafely(m_UpdateProcess);
        m_Updating = false;
        m_Cancelling = false;
        m_CancelRequested = false;
        finalizeInProgressTargets(true);
        emit updatingChanged();
        emit cancellingChanged();
    }
    stopProcessSafely(m_StatusProcess);
    stopProcessSafely(m_SaveHostProcess);
    cleanupCancelControlDir();
}

void UpdateManager::clearLogs()
{
    m_LogLines.clear();
    ++m_LogSequence;
    emit logLinesChanged();
}

void UpdateManager::appendLogLine(const QString& line)
{
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    m_LogLines.append(QStringLiteral("[%1] %2").arg(stamp, line));
    while (m_LogLines.size() > kMaxLogLines) {
        m_LogLines.removeFirst();
    }
    ++m_LogSequence;
    emit logLinesChanged();
}
