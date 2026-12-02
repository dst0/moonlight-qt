#include "streamsessionmanager.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QDir>
#include <QtDebug>

StreamSessionManager::StreamSessionManager(QObject* parent)
    : QObject(parent)
{
}

StreamSessionManager::~StreamSessionManager()
{
    const auto keys = m_Streams.keys();
    for (const QString& uuid : keys) {
        auto it = m_Streams.find(uuid);
        if (it == m_Streams.end()) {
            continue;
        }
        QProcess* proc = it->process;
        m_Streams.erase(it);
        if (!proc) {
            continue;
        }
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->terminate();
            if (!proc->waitForFinished(3000)) {
                proc->kill();
                proc->waitForFinished(1000);
            }
        }
        delete proc;
    }
}

int StreamSessionManager::activeStreamCount() const
{
    return m_Streams.size();
}

QStringList StreamSessionManager::activeComputerUuids() const
{
    return m_Streams.keys();
}

bool StreamSessionManager::isComputerStreaming(const QString& computerUuid) const
{
    return !computerUuid.isEmpty() && m_Streams.contains(computerUuid);
}

void StreamSessionManager::setExecutableOverrideForTest(const QString& path, const QStringList& prefixArgs)
{
    m_ExecutableOverride = path;
    m_PrefixArgsOverride = prefixArgs;
}

bool StreamSessionManager::launchStream(const QString& computerUuid, const QString& computerName, const QString& appName)
{
    const QString trimmedUuid = computerUuid.trimmed();
    const QString trimmedApp = appName.trimmed();
    const QString displayName = computerName.trimmed().isEmpty() ? trimmedUuid : computerName.trimmed();

    if (trimmedUuid.isEmpty() || trimmedApp.isEmpty()) {
        emit streamLaunchFailed(displayName, tr("Missing host or application information."));
        return false;
    }

    if (m_Streams.contains(trimmedUuid)) {
        emit streamAlreadyRunning(displayName);
        return false;
    }

    // Flush latest global and per-PC preferences to disk so the child process reads them.
    StreamingPreferences::get()->save();

    auto* process = new QProcess(this);
    process->setWorkingDirectory(QDir::currentPath());

    ActiveStream entry;
    entry.computerUuid = trimmedUuid;
    entry.computerName = displayName;
    entry.appName = trimmedApp;
    entry.process = process;
    m_Streams.insert(trimmedUuid, entry);

    connect(process, &QProcess::readyReadStandardOutput,
            this, [this, trimmedUuid, process]() {
                handleProcessReadyReadStdOut(trimmedUuid, process);
            });
    connect(process, &QProcess::readyReadStandardError,
            this, [this, trimmedUuid, process]() {
                handleProcessReadyReadStdErr(trimmedUuid, process);
            });
    connect(process, &QProcess::errorOccurred,
            this, [this, trimmedUuid, process](QProcess::ProcessError error) {
                handleProcessError(trimmedUuid, process, error);
            });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, trimmedUuid, process](int exitCode, QProcess::ExitStatus exitStatus) {
                handleProcessFinished(trimmedUuid, process, exitCode, exitStatus);
            });

    const QString program = m_ExecutableOverride.isEmpty()
            ? QCoreApplication::applicationFilePath()
            : m_ExecutableOverride;
    QStringList args = m_PrefixArgsOverride;
    args << QStringLiteral("stream") << QStringLiteral("--") << trimmedUuid << trimmedApp;

    qInfo() << "Launching separate stream window for" << displayName << "(" << trimmedUuid << ") app:" << trimmedApp;
    process->start(program, args);

    // If FailedToStart fired synchronously inside start(), m_Streams no longer contains trimmedUuid.
    if (!m_Streams.contains(trimmedUuid)) {
        return false;
    }

    emit activeStreamsChanged();
    return true;
}

bool StreamSessionManager::stopStream(const QString& computerUuid)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end()) {
        return false;
    }

    it->stopping = true;
    if (it->process && it->process->state() != QProcess::NotRunning) {
        it->process->terminate();
    }
    return true;
}

void StreamSessionManager::stopAllStreams()
{
    for (auto it = m_Streams.begin(); it != m_Streams.end(); ++it) {
        it->stopping = true;
        if (it->process && it->process->state() != QProcess::NotRunning) {
            it->process->terminate();
        }
    }
}

void StreamSessionManager::handleProcessReadyReadStdOut(const QString& computerUuid, QProcess* process)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || it->process != process || !process) {
        return;
    }
    // Drain stdout continuously so child processes never block on a full OS pipe buffer.
    process->readAllStandardOutput();
}

void StreamSessionManager::handleProcessReadyReadStdErr(const QString& computerUuid, QProcess* process)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || it->process != process || !process) {
        return;
    }
    constexpr qsizetype kMaxStderrTailBytes = 2048;
    it->stderrTail.append(process->readAllStandardError());
    if (it->stderrTail.size() > kMaxStderrTailBytes) {
        it->stderrTail = it->stderrTail.right(kMaxStderrTailBytes);
    }
}

void StreamSessionManager::handleProcessError(const QString& computerUuid, QProcess* process, QProcess::ProcessError error)
{
    if (error != QProcess::FailedToStart) {
        return;
    }

    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || it->process != process) {
        return;
    }

    const QString displayName = it->computerName;
    const bool stopping = it->stopping;
    const QString errorText = process ? process->errorString() : tr("Failed to start stream process.");
    m_Streams.erase(it);

    if (process) {
        process->disconnect(this);
        process->deleteLater();
    }

    emit activeStreamsChanged();

    if (!stopping) {
        emit streamLaunchFailed(displayName, errorText);
    }
}

void StreamSessionManager::handleProcessFinished(const QString& computerUuid, QProcess* process, int exitCode, QProcess::ExitStatus exitStatus)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || it->process != process) {
        return;
    }

    const QString displayName = it->computerName;
    const bool stopping = it->stopping;
    QByteArray tail = it->stderrTail;
    if (process) {
        tail.append(process->readAllStandardError());
    }
    const QString stderrText = QString::fromUtf8(tail).trimmed();
    m_Streams.erase(it);

    if (process) {
        process->disconnect(this);
        process->deleteLater();
    }

    emit activeStreamsChanged();

    if (!stopping && (exitStatus != QProcess::NormalExit || exitCode != 0)) {
        QString detail = stderrText;
        if (detail.length() > 300) {
            detail = detail.right(300);
        }
        const QString msg = detail.isEmpty()
                ? tr("Stream process exited unexpectedly (code %1).").arg(exitCode)
                : detail;
        emit streamLaunchFailed(displayName, msg);
    }
}
