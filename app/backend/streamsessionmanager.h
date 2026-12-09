#pragma once

#include "backend/processmetrics.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QSslCertificate>
#include <QSslKey>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

class QNetworkAccessManager;
class QNetworkReply;

/**
 * Manages isolated child Moonlight processes for simultaneous multi-PC streaming,
 * including per-stream Client (Moonlight) and Host (Sunshine) resource metrics.
 */
class StreamSessionManager : public QObject
{
    Q_OBJECT

    Q_PROPERTY(int activeStreamCount READ activeStreamCount NOTIFY activeStreamsChanged)
    Q_PROPERTY(QStringList activeComputerUuids READ activeComputerUuids NOTIFY activeStreamsChanged)
    Q_PROPERTY(QStringList stoppingComputerUuids READ stoppingComputerUuids NOTIFY streamStoppingChanged)
    Q_PROPERTY(int metricsRevision READ metricsRevision NOTIFY streamMetricsChanged)
    Q_PROPERTY(QVariantMap totalClientMetrics READ totalClientMetrics NOTIFY streamMetricsChanged)

public:
    struct HostMetricsTarget
    {
        QString host;
        quint16 httpsPort = 0;
        QSslCertificate serverCert;
        QSslCertificate clientCert;
        QSslKey clientKey;
        QString skipReason;
    };

    explicit StreamSessionManager(QObject* parent = nullptr);
    ~StreamSessionManager() override;

    int activeStreamCount() const;
    QStringList activeComputerUuids() const;
    QStringList stoppingComputerUuids() const;
    int metricsRevision() const;
    QVariantMap totalClientMetrics() const;

    Q_INVOKABLE void setComputerManager(QObject* computerManager);
    Q_INVOKABLE bool isComputerStreaming(const QString& computerUuid) const;
    Q_INVOKABLE bool isComputerStopping(const QString& computerUuid) const;
    Q_INVOKABLE bool launchStream(const QString& computerUuid, const QString& computerName, const QString& appName);
    Q_INVOKABLE bool focusStream(const QString& computerUuid);
    Q_INVOKABLE bool stopStream(const QString& computerUuid, bool force = false);
    Q_INVOKABLE void stopAllStreams();
    Q_INVOKABLE QVariantMap streamMetrics(const QString& computerUuid) const;
    Q_INVOKABLE static QString formatWindowTitle(const QString& computerName);

    void setExecutableOverrideForTest(const QString& path, const QStringList& prefixArgs = QStringList());
    void setHostMetricsTargetForTest(const QString& computerUuid, const HostMetricsTarget& target);
    void setStopKillEscalationMsForTest(int ms);
    void setForceKillGraceMsForTest(int ms);
    void setMetricsPollIntervalMsForTest(int ms);
    void setHostMetricsTimeoutMsForTest(int ms);
    void setHostMetricsWatchdogMsForTest(int ms);
    void pollMetricsNowForTest();
    bool isHostMetricsRequestInFlightForTest(const QString& computerUuid) const;

    // At most this many stream windows (child processes) run at once, so the client memory
    // bound of one stream (DESIGN.md section 8) also bounds the total.
    static constexpr int kMaxConcurrentStreams = 8;
    // At most this many characters of a failed child's stderr are shown to the user
    static constexpr int kMaxShownErrorChars = 300;

    // The stderr tail of a child process as shown in the failure dialog. It can carry
    // host-provided text (log lines), so it is reduced to printable text (no control, format,
    // bidi or markup characters, whitespace collapsed) and its last kMaxShownErrorChars.
    static QString sanitizeChildErrorText(const QByteArray& stderrTail);

    static bool parseClientGpuMetricsLine(const QByteArray& line, double& gpuPercent, qint64& vramBytes);
    static bool parseShortcutConflictLine(const QByteArray& line, QString& outConflictId);
    static bool parseHostMetricsJson(const QByteArray& jsonBytes,
                                     double& cpuPercent,
                                     double& gpuPercent,
                                     qint64& ramBytes,
                                     qint64& vramBytes);

signals:
    void activeStreamsChanged();
    void streamStoppingChanged();
    void streamMetricsChanged();
    void streamAlreadyRunning(const QString& computerName);
    void streamLaunchFailed(const QString& computerName, const QString& errorMessage);
    void shortcutConflictReported(const QString& conflictId);

private:
    struct ActiveStream
    {
        QString computerUuid;
        QString computerName;
        QString appName;
        QProcess* process = nullptr;
        QByteArray stderrTail;
        QByteArray stdoutLineBuffer;
        bool discardingOversizedStdoutLine = false;
        bool stopping = false;
        QElapsedTimer stoppingStarted;
        QPointer<QTimer> stopKillTimer;

        ProcessMetrics::SampleState localState;
        double clientCpuPercent = -1.0;
        double clientGpuPercent = -1.0;
        qint64 clientRamBytes = -1;
        qint64 clientVramBytes = -1;

        double hostCpuPercent = -1.0;
        double hostGpuPercent = -1.0;
        qint64 hostRamBytes = -1;
        qint64 hostVramBytes = -1;
        bool hasHostMetrics = false;
        bool hostMetricsUnsupported = false;
        QString hostMetricsLastErrorKey;
        int hostMetricsConsecutiveFailures = 0;
        QPointer<QNetworkReply> hostMetricsReply;
        QElapsedTimer hostMetricsReplyStarted;
    };

    void handleProcessReadyReadStdOut(const QString& computerUuid, QProcess* process);
    void handleProcessReadyReadStdErr(const QString& computerUuid, QProcess* process);
    void handleProcessFinished(const QString& computerUuid, QProcess* process, int exitCode, QProcess::ExitStatus exitStatus);
    void handleProcessError(const QString& computerUuid, QProcess* process, QProcess::ProcessError error);

    void updateMetricsTimerState();
    void pollAllStreamMetrics();
    void pollHostMetricsForStream(const QString& computerUuid, bool watchdogCountedThisTick = false);
    HostMetricsTarget resolveHostMetricsTarget(const QString& computerUuid) const;
    void cancelHostMetricsReply(ActiveStream& stream);
    void cancelStopKillTimer(ActiveStream& stream);
    void stopStreamInternal(ActiveStream& stream, bool force = false);

    QHash<QString, ActiveStream> m_Streams;
    QHash<QString, HostMetricsTarget> m_TestHostTargets;
    QPointer<QObject> m_ComputerManagerObj;
    QNetworkAccessManager* m_Nam = nullptr;
    QTimer* m_MetricsTimer = nullptr;
    int m_MetricsRevision = 0;
    int m_StopKillEscalationMs = 10000;
    int m_ForceKillGraceMs = 1500;
    int m_HostMetricsTimeoutMs = 3000;
    int m_HostMetricsWatchdogMs = 5000;

    QString m_ExecutableOverride;
    QStringList m_PrefixArgsOverride;
};
