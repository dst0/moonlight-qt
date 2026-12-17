#pragma once

#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <memory>

class ComputerManager;
class QTemporaryDir;
class QTimer;

/**
 * Coordinates one-click fleet updates of Linux Sunshine hosts and the macOS Moonlight
 * client through the external `sds-installer` binary over hardened PQ-SSH/PQ-mTLS.
 */
class UpdateManager : public QObject
{
    Q_OBJECT

    Q_PROPERTY(bool checking READ checking NOTIFY checkingChanged)
    Q_PROPERTY(bool updating READ updating NOTIFY updatingChanged)
    Q_PROPERTY(bool savingHost READ savingHost NOTIFY savingHostChanged)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY cancellingChanged)
    Q_PROPERTY(bool updateAvailable READ updateAvailable NOTIFY stateChanged)
    Q_PROPERTY(bool installerAvailable READ installerAvailable NOTIFY stateChanged)
    Q_PROPERTY(QString installerPath READ installerPath NOTIFY stateChanged)
    Q_PROPERTY(QString repoRoot READ repoRoot NOTIFY stateChanged)
    Q_PROPERTY(QString buildHostSsh READ buildHostSsh NOTIFY stateChanged)
    Q_PROPERTY(QString targetSunshineCommit READ targetSunshineCommit NOTIFY stateChanged)
    Q_PROPERTY(QString targetSunshineCommitShort READ targetSunshineCommitShort NOTIFY stateChanged)
    Q_PROPERTY(QString targetSunshineVersion READ targetSunshineVersion NOTIFY stateChanged)
    Q_PROPERTY(QString targetSunshineSubject READ targetSunshineSubject NOTIFY stateChanged)
    Q_PROPERTY(QString targetClientCommit READ targetClientCommit NOTIFY stateChanged)
    Q_PROPERTY(QString targetClientCommitShort READ targetClientCommitShort NOTIFY stateChanged)
    Q_PROPERTY(QString targetClientVersion READ targetClientVersion NOTIFY stateChanged)
    Q_PROPERTY(QVariantList hosts READ hosts NOTIFY hostsChanged)
    Q_PROPERTY(QVariantMap clientStatus READ clientStatus NOTIFY clientStatusChanged)
    Q_PROPERTY(int overallProgress READ overallProgress NOTIFY progressChanged)
    Q_PROPERTY(QString currentStage READ currentStage NOTIFY progressChanged)
    Q_PROPERTY(QStringList logLines READ logLines NOTIFY logLinesChanged)
    Q_PROPERTY(int logSequence READ logSequence NOTIFY logLinesChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    Q_PROPERTY(bool hasRunningStream READ hasRunningStream NOTIFY stateChanged)
    Q_PROPERTY(int outdatedHostCount READ outdatedHostCount NOTIFY stateChanged)

public:
    explicit UpdateManager(QObject* parent = nullptr);
    ~UpdateManager() override;

    Q_INVOKABLE void setComputerManager(QObject* computerManager);
    Q_INVOKABLE void initialize(QObject* computerManager);

    bool checking() const { return m_Checking; }
    bool updating() const { return m_Updating; }
    bool savingHost() const { return m_SavingHost; }
    bool cancelling() const { return m_Cancelling; }
    bool updateAvailable() const;
    bool installerAvailable() const;
    QString installerPath() const;
    QString repoRoot() const;
    QString buildHostSsh() const { return m_BuildHostSsh; }
    QString targetSunshineCommit() const { return m_TargetSunshineCommit; }
    QString targetSunshineCommitShort() const { return m_TargetSunshineCommitShort; }
    QString targetSunshineVersion() const { return m_TargetSunshineVersion; }
    QString targetSunshineSubject() const { return m_TargetSunshineSubject; }
    QString targetClientCommit() const { return m_TargetClientCommit; }
    QString targetClientCommitShort() const { return m_TargetClientCommitShort; }
    QString targetClientVersion() const { return m_TargetClientVersion; }
    QVariantList hosts() const { return m_Hosts; }
    QVariantMap clientStatus() const { return m_ClientStatus; }
    int overallProgress() const { return m_OverallProgress; }
    QString currentStage() const { return m_CurrentStage; }
    QStringList logLines() const { return m_LogLines; }
    int logSequence() const { return m_LogSequence; }
    QString lastError() const { return m_LastError; }
    bool hasRunningStream() const;
    int outdatedHostCount() const;

    Q_INVOKABLE void checkForUpdates();
    Q_INVOKABLE void startUpdate(bool includeHosts = true,
                                 bool includeClient = true,
                                 const QStringList& selectedKeys = QStringList(),
                                 bool runHostTests = false,
                                 bool forceRebuild = false);
    Q_INVOKABLE void setHostSelected(const QString& key, bool selected);
    Q_INVOKABLE bool saveHostSshTarget(const QString& uuid,
                                       const QString& hostIp,
                                       const QString& sshTarget);
    Q_INVOKABLE void cancelUpdate();
    Q_INVOKABLE bool cancelTarget(const QString& targetKey);
    Q_INVOKABLE void cancelAndWaitForShutdown();
    Q_INVOKABLE void clearLogs();

    // Testability & path discovery helpers
    void setInstallerPathOverride(const QString& path);
    void setRepoRootOverride(const QString& path);
    void setActiveStreamOverrideForTest(int count);

    QByteArray buildHostSpecsJson(const QStringList& selectedKeys = QStringList()) const;
    QByteArray buildHostSpecsJson(const QStringList& selectedKeys, bool filterByKeys) const;
    bool parseStatusReportJson(const QByteArray& jsonBytes);
    bool processNdjsonLine(const QByteArray& line);

    static QString trustedUserHomePath();
    static QString detectCurrentMacAppBundlePath();
    static QString detectMacAppBundleFromExecutable(const QString& executablePath);
    static QString resolveInstallerExecutable(const QString& overridePath,
                                              const QString& repoRoot,
                                              bool includeSystemLocations = true);
    static QString resolveInstallerInPathDirs(const QString& home,
                                              bool includeSystemBins = true);
    static QString resolveRepoRoot(const QString& overrideRoot,
                                   const QString& startDir = QString(),
                                   bool includeProcessDirs = true);
    static QProcessEnvironment buildCleanProcessEnvironment();
    static bool isSafeSshTarget(const QString& target);
    static bool isSafeCommitHex(const QString& commit);
    static bool isSafeVersionToken(const QString& version);
    static bool isSafeHostIpOrName(const QString& host);
    static bool isSafeUuid(const QString& uuid);
    static bool commitsMatch(const QString& a, const QString& b);
    static bool versionsMatch(const QString& a, const QString& b);
    static QString shortCommit(const QString& commit);

signals:
    void checkingChanged();
    void updatingChanged();
    void savingHostChanged();
    void cancellingChanged();
    void hostsChanged();
    void clientStatusChanged();
    void progressChanged();
    void lastErrorChanged();
    void stateChanged();
    void logLinesChanged();
    void saveHostCompleted(bool ok, const QString& hostKey);
    void updateCompleted(bool ok, const QString& summary);
    void restartingForClientUpdate();

private slots:
    void onComputerStateChanged();
    void onStatusProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onStatusProcessTimeout();
    void onUpdateReadyReadStdout();
    void onUpdateReadyReadStderr();
    void onUpdateProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onSaveHostFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onSaveHostTimeout();

private:
    void ensureToolchainPathsResolved(bool refreshInstaller = false,
                                      bool refreshConfigRepo = false) const;
    void refreshToolchainPaths(bool refreshConfigRepo = false);
    void refreshKnownHostsFromComputerManager(bool preserveAuthoritativeCommits = false,
                                              bool emitSignals = true);
    void appendLogLine(const QString& line);
    void cleanupCancelControlDir();
    int findHostIndexByKey(const QString& key) const;
    void finalizeInProgressTargets(bool cancelled);
    static QString hostPrimaryKey(const QVariantMap& host);
    static void stopProcessSafely(QProcess*& proc, bool immediateDelete = false);
    static void configureProcessGroup(QProcess* proc);

    QPointer<QObject> m_ComputerManager;
    QProcess* m_StatusProcess = nullptr;
    QProcess* m_UpdateProcess = nullptr;
    QProcess* m_SaveHostProcess = nullptr;
    QTimer* m_StatusTimeoutTimer = nullptr;
    QTimer* m_SaveHostTimeoutTimer = nullptr;

    QString m_InstallerOverride;
    QString m_RepoRootOverride;
    mutable QString m_InstallerPath;
    mutable QString m_RepoRoot;
    QString m_BuildHostSsh;

    QString m_TargetSunshineCommit;
    QString m_TargetSunshineCommitShort;
    QString m_TargetSunshineVersion;
    QString m_TargetSunshineSubject;
    QString m_TargetClientCommit;
    QString m_TargetClientCommitShort;
    QString m_TargetClientVersion;
    std::unique_ptr<QTemporaryDir> m_CancelTempDir;
    QString m_CancelFilePath;

    QVariantList m_Hosts;
    QVariantMap m_ClientStatus;
    QByteArray m_StdoutBuffer;
    QByteArray m_StderrBuffer;
    QByteArray m_StatusStdoutBuffer;
    QByteArray m_StatusStderrBuffer;
    QByteArray m_SaveHostStdoutBuffer;
    QByteArray m_SaveHostStderrBuffer;
    QStringList m_LogLines;
    QString m_CurrentStage;
    QString m_LastError;

    QString m_PendingSaveUuid;
    QString m_PendingSaveHostIp;
    QString m_PendingSaveSshTarget;

    int m_OverallProgress = 0;
    int m_LogSequence = 0;
    int m_ActiveStreamOverride = -1;
    bool m_Checking = false;
    bool m_Updating = false;
    bool m_SavingHost = false;
    bool m_Cancelling = false;
    bool m_CancelRequested = false;
    bool m_SawFinalResult = false;
    bool m_FinalResultOk = false;
    bool m_UpdateRequestedClient = false;
    bool m_RestartEmitted = false;
    mutable bool m_ToolchainResolved = false;
    mutable bool m_RepoRootResolved = false;
    mutable bool m_PassRepoRoot = false;
    mutable bool m_RepoRootFromStatus = false;
    bool m_StdoutLineOverflow = false;
    bool m_StderrLineOverflow = false;
    bool m_StatusStdoutOverflow = false;
};
