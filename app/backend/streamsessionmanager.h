#pragma once

#include <QHash>
#include <QObject>
#include <QProcess>
#include <QStringList>

/**
 * Manages isolated child Moonlight processes for simultaneous multi-PC streaming.
 */
class StreamSessionManager : public QObject
{
    Q_OBJECT

    Q_PROPERTY(int activeStreamCount READ activeStreamCount NOTIFY activeStreamsChanged)
    Q_PROPERTY(QStringList activeComputerUuids READ activeComputerUuids NOTIFY activeStreamsChanged)

public:
    explicit StreamSessionManager(QObject* parent = nullptr);
    ~StreamSessionManager() override;

    int activeStreamCount() const;
    QStringList activeComputerUuids() const;

    Q_INVOKABLE bool isComputerStreaming(const QString& computerUuid) const;
    Q_INVOKABLE bool launchStream(const QString& computerUuid, const QString& computerName, const QString& appName);
    Q_INVOKABLE bool stopStream(const QString& computerUuid);
    Q_INVOKABLE void stopAllStreams();

    void setExecutableOverrideForTest(const QString& path, const QStringList& prefixArgs = QStringList());

signals:
    void activeStreamsChanged();
    void streamAlreadyRunning(const QString& computerName);
    void streamLaunchFailed(const QString& computerName, const QString& errorMessage);

private:
    struct ActiveStream
    {
        QString computerUuid;
        QString computerName;
        QString appName;
        QProcess* process = nullptr;
        QByteArray stderrTail;
        bool stopping = false;
    };

    void handleProcessReadyReadStdOut(const QString& computerUuid, QProcess* process);
    void handleProcessReadyReadStdErr(const QString& computerUuid, QProcess* process);
    void handleProcessFinished(const QString& computerUuid, QProcess* process, int exitCode, QProcess::ExitStatus exitStatus);
    void handleProcessError(const QString& computerUuid, QProcess* process, QProcess::ProcessError error);

    QHash<QString, ActiveStream> m_Streams;
    QString m_ExecutableOverride;
    QStringList m_PrefixArgsOverride;
};
