#include "streamsessionmanager.h"

#include "backend/certpinning.h"
#include "backend/identitymanager.h"
#include "backend/lanpolicy.h"
#include "backend/nvcomputer.h"
#include "backend/streamwindowlaunch.h"
#include "backend/windowactivation.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcessEnvironment>
#include <QScreen>
#include <QSslConfiguration>
#include <QTimer>
#include <QUrl>
#include <QWindow>
#include <QtDebug>

#include <algorithm>
#include <cmath>

namespace {

constexpr qsizetype kMaxStdoutLineBytes = 4096;
constexpr qsizetype kMaxStderrTailBytes = 2048;
constexpr qint64 kMaxHostMetricsBodyBytes = 16384;
constexpr qint64 kMaxControlPipeBacklogBytes = 4096;
constexpr int kMetricsPollIntervalMs = 2000;
constexpr const char kClientGpuPrefix[] = "SDS_CLIENT_GPU ";
constexpr const char kShortcutConflictPrefix[] = "SDS_SHORTCUT_CONFLICT ";
constexpr const char kControlFocusCommand[] = "FOCUS\n";

bool parseOptionalPercent(const QJsonValue& val, double& out)
{
    if (val.isNull() || val.isUndefined()) {
        out = -1.0;
        return true;
    }
    if (!val.isDouble()) {
        return false;
    }
    const double d = val.toDouble();
    if (!std::isfinite(d) || d < 0.0 || d > 100.0) {
        return false;
    }
    out = std::round(d * 10.0) / 10.0;
    return true;
}

bool parseOptionalByteCount(const QJsonValue& val, bool allowMinusOne, qint64& out)
{
    if (val.isNull() || val.isUndefined()) {
        out = -1;
        return true;
    }
    if (!val.isDouble()) {
        return false;
    }
    const double d = val.toDouble();
    if (!std::isfinite(d) || std::floor(d) != d) {
        return false;
    }
    if (allowMinusOne && d == -1.0) {
        out = -1;
        return true;
    }
    if (d < 0.0 || d > 9007199254740992.0) {
        return false;
    }
    out = static_cast<qint64>(d);
    return true;
}

} // namespace

StreamSessionManager::StreamSessionManager(QObject* parent)
    : QObject(parent)
{
    m_Nam = new QNetworkAccessManager(this);
    m_Nam->setProxy(QNetworkProxy::NoProxy);
    m_Nam->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);

    m_MetricsTimer = new QTimer(this);
    m_MetricsTimer->setInterval(kMetricsPollIntervalMs);
    connect(m_MetricsTimer, &QTimer::timeout, this, &StreamSessionManager::pollAllStreamMetrics);
}

StreamSessionManager::~StreamSessionManager()
{
    if (m_MetricsTimer) {
        m_MetricsTimer->stop();
    }

    struct PendingProcess {
        QProcess* proc = nullptr;
        bool alreadyStopping = false;
    };
    QList<PendingProcess> processes;
    processes.reserve(m_Streams.size());

    const auto keys = m_Streams.keys();
    for (const QString& uuid : keys) {
        auto it = m_Streams.find(uuid);
        if (it == m_Streams.end()) {
            continue;
        }
        cancelHostMetricsReply(*it);
        cancelStopKillTimer(*it);
        const bool alreadyStopping = it->stopping;
        QProcess* proc = it->process;
        m_Streams.erase(it);
        if (!proc) {
            continue;
        }
        proc->disconnect(this);
        processes.append({proc, alreadyStopping});
    }

    // Pass 1: send terminate() to all non-stopping running children in parallel
    for (const PendingProcess& entry : std::as_const(processes)) {
        if (entry.proc->state() != QProcess::NotRunning && !entry.alreadyStopping) {
            entry.proc->terminate();
        }
    }

    // Pass 2: wait up to a single shared 3000 ms deadline across all still-running children
    QElapsedTimer termDeadline;
    termDeadline.start();
    for (const PendingProcess& entry : std::as_const(processes)) {
        if (entry.proc->state() != QProcess::NotRunning) {
            const qint64 remaining = std::max<qint64>(0, 3000 - termDeadline.elapsed());
            entry.proc->waitForFinished(static_cast<int>(remaining));
        }
    }

    // Pass 3: kill any survivors in parallel and wait up to a single shared 1000 ms deadline
    QList<QProcess*> survivors;
    for (const PendingProcess& entry : std::as_const(processes)) {
        if (entry.proc->state() != QProcess::NotRunning) {
            entry.proc->kill();
            survivors.append(entry.proc);
        }
    }
    QElapsedTimer killDeadline;
    killDeadline.start();
    for (QProcess* proc : std::as_const(survivors)) {
        if (proc->state() != QProcess::NotRunning) {
            const qint64 remaining = std::max<qint64>(0, 1000 - killDeadline.elapsed());
            proc->waitForFinished(static_cast<int>(remaining));
        }
    }

    for (const PendingProcess& entry : std::as_const(processes)) {
        delete entry.proc;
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

QStringList StreamSessionManager::stoppingComputerUuids() const
{
    QStringList uuids;
    for (auto it = m_Streams.cbegin(); it != m_Streams.cend(); ++it) {
        if (it->stopping) {
            uuids.append(it.key());
        }
    }
    return uuids;
}

int StreamSessionManager::metricsRevision() const
{
    return m_MetricsRevision;
}

QVariantMap StreamSessionManager::totalClientMetrics() const
{
    double cpuSum = 0.0;
    bool hasCpu = false;
    double gpuSum = 0.0;
    bool hasGpu = false;
    qint64 ramSum = 0;
    bool hasRam = false;
    qint64 vramSum = 0;
    bool hasVram = false;

    for (auto it = m_Streams.cbegin(); it != m_Streams.cend(); ++it) {
        if (it->clientCpuPercent >= 0.0) {
            cpuSum += it->clientCpuPercent;
            hasCpu = true;
        }
        if (it->clientGpuPercent >= 0.0) {
            gpuSum += it->clientGpuPercent;
            hasGpu = true;
        }
        if (it->clientRamBytes >= 0) {
            ramSum += it->clientRamBytes;
            hasRam = true;
        }
        if (it->clientVramBytes >= 0) {
            vramSum += it->clientVramBytes;
            hasVram = true;
        }
    }

    QVariantMap out;
    out.insert(QStringLiteral("activeCount"), m_Streams.size());
    out.insert(QStringLiteral("clientCpu"), hasCpu ? std::clamp(std::round(cpuSum * 10.0) / 10.0, 0.0, 100.0) : -1.0);
    out.insert(QStringLiteral("clientGpu"), hasGpu ? std::clamp(std::round(gpuSum * 10.0) / 10.0, 0.0, 100.0) : -1.0);
    out.insert(QStringLiteral("clientRamBytes"), hasRam ? ramSum : -1);
    out.insert(QStringLiteral("clientVramBytes"), hasVram ? vramSum : -1);
    return out;
}

void StreamSessionManager::setComputerManager(QObject* computerManager)
{
    m_ComputerManagerObj = computerManager;
}

bool StreamSessionManager::isComputerStreaming(const QString& computerUuid) const
{
    const QString trimmed = computerUuid.trimmed();
    return !trimmed.isEmpty() && m_Streams.contains(trimmed);
}

bool StreamSessionManager::isComputerStopping(const QString& computerUuid) const
{
    const QString trimmed = computerUuid.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    const auto it = m_Streams.constFind(trimmed);
    return it != m_Streams.constEnd() && it->stopping;
}

QVariantMap StreamSessionManager::streamMetrics(const QString& computerUuid) const
{
    QVariantMap out;
    const QString trimmed = computerUuid.trimmed();
    auto it = trimmed.isEmpty() ? m_Streams.constEnd() : m_Streams.constFind(trimmed);
    if (it == m_Streams.constEnd()) {
        out.insert(QStringLiteral("clientCpu"), -1.0);
        out.insert(QStringLiteral("clientGpu"), -1.0);
        out.insert(QStringLiteral("clientRamBytes"), -1);
        out.insert(QStringLiteral("clientVramBytes"), -1);
        out.insert(QStringLiteral("hostCpu"), -1.0);
        out.insert(QStringLiteral("hostGpu"), -1.0);
        out.insert(QStringLiteral("hostRamBytes"), -1);
        out.insert(QStringLiteral("hostVramBytes"), -1);
        out.insert(QStringLiteral("hasHostMetrics"), false);
        return out;
    }

    out.insert(QStringLiteral("clientCpu"), it->clientCpuPercent);
    out.insert(QStringLiteral("clientGpu"), it->clientGpuPercent);
    out.insert(QStringLiteral("clientRamBytes"), it->clientRamBytes);
    out.insert(QStringLiteral("clientVramBytes"), it->clientVramBytes);
    out.insert(QStringLiteral("hostCpu"), it->hostCpuPercent);
    out.insert(QStringLiteral("hostGpu"), it->hostGpuPercent);
    out.insert(QStringLiteral("hostRamBytes"), it->hostRamBytes);
    out.insert(QStringLiteral("hostVramBytes"), it->hostVramBytes);
    out.insert(QStringLiteral("hasHostMetrics"), it->hasHostMetrics);
    return out;
}

QString StreamSessionManager::formatWindowTitle(const QString& computerName)
{
    return WindowActivation::formatPcWindowTitle(computerName);
}

void StreamSessionManager::setExecutableOverrideForTest(const QString& path, const QStringList& prefixArgs)
{
    m_ExecutableOverride = path;
    m_PrefixArgsOverride = prefixArgs;
}

void StreamSessionManager::setHostMetricsTargetForTest(const QString& computerUuid, const HostMetricsTarget& target)
{
    if (target.host.isEmpty()) {
        m_TestHostTargets.remove(computerUuid);
    } else {
        m_TestHostTargets.insert(computerUuid, target);
    }
}

void StreamSessionManager::setStopKillEscalationMsForTest(int ms)
{
    m_StopKillEscalationMs = std::clamp(ms, 50, 300000);
}

void StreamSessionManager::setForceKillGraceMsForTest(int ms)
{
    m_ForceKillGraceMs = std::clamp(ms, 0, 60000);
}

void StreamSessionManager::setMetricsPollIntervalMsForTest(int ms)
{
    if (m_MetricsTimer) {
        m_MetricsTimer->setInterval(std::clamp(ms, 50, 300000));
    }
}

void StreamSessionManager::setHostMetricsTimeoutMsForTest(int ms)
{
    m_HostMetricsTimeoutMs = std::clamp(ms, 50, 300000);
}

void StreamSessionManager::setHostMetricsWatchdogMsForTest(int ms)
{
    m_HostMetricsWatchdogMs = std::clamp(ms, 50, 300000);
}

void StreamSessionManager::pollMetricsNowForTest()
{
    pollAllStreamMetrics();
}

bool StreamSessionManager::isHostMetricsRequestInFlightForTest(const QString& computerUuid) const
{
    const auto it = m_Streams.constFind(computerUuid);
    return it != m_Streams.constEnd() && it->hostMetricsReply != nullptr;
}

QString StreamSessionManager::sanitizeChildErrorText(const QByteArray& stderrTail)
{
    const QString raw = QString::fromUtf8(stderrTail.right(kMaxStderrTailBytes));
    QString text = NvComputer::sanitizeHostString(raw, static_cast<int>(kMaxStderrTailBytes));
    if (text.size() > kMaxShownErrorChars) {
        text = text.right(kMaxShownErrorChars);
        // Never start with the second half of a surrogate pair (at() returns a QChar on every Qt; front() is a QCharRef before Qt 6)
        if (!text.isEmpty() && text.at(0).isLowSurrogate()) {
            text.remove(0, 1);
        }
        text = text.trimmed();
    }
    return text;
}

bool StreamSessionManager::parseClientGpuMetricsLine(const QByteArray& line, double& gpuPercent, qint64& vramBytes)
{
    const QByteArray trimmed = line.trimmed();
    constexpr qsizetype prefixLen = static_cast<qsizetype>(sizeof(kClientGpuPrefix) - 1);
    if (!trimmed.startsWith(kClientGpuPrefix) || trimmed.size() <= prefixLen) {
        return false;
    }

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed.mid(prefixLen), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }

    const QJsonObject obj = doc.object();
    double gpu = -1.0;
    qint64 vram = -1;
    if (!parseOptionalPercent(obj.value(QStringLiteral("gpu_percent")), gpu) ||
        !parseOptionalByteCount(obj.value(QStringLiteral("vram_bytes")), true, vram)) {
        return false;
    }
    gpuPercent = gpu;
    vramBytes = vram;
    return true;
}

bool StreamSessionManager::parseShortcutConflictLine(const QByteArray& line, QString& outConflictId)
{
    const QByteArray trimmed = line.trimmed();
    constexpr qsizetype prefixLen = static_cast<qsizetype>(sizeof(kShortcutConflictPrefix) - 1);
    if (!trimmed.startsWith(kShortcutConflictPrefix) || trimmed.size() <= prefixLen) {
        return false;
    }

    const QByteArray raw = trimmed.mid(prefixLen).trimmed();
    if (raw.isEmpty() || raw.size() > 64) {
        return false;
    }
    for (char ch : raw) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '.' || ch == '_' || ch == '-')) {
            return false;
        }
    }
    outConflictId = QString::fromLatin1(raw);
    return true;
}

bool StreamSessionManager::parseHostMetricsJson(const QByteArray& jsonBytes,
                                                double& cpuPercent,
                                                double& gpuPercent,
                                                qint64& ramBytes,
                                                qint64& vramBytes)
{
    if (jsonBytes.isEmpty() || jsonBytes.size() > kMaxHostMetricsBodyBytes) {
        return false;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }

    const QJsonObject obj = doc.object();
    double cpu = -1.0;
    double gpu = -1.0;
    qint64 ram = -1;
    qint64 vram = -1;
    if (!parseOptionalPercent(obj.value(QStringLiteral("cpu_percent")), cpu) ||
        !parseOptionalPercent(obj.value(QStringLiteral("gpu_percent")), gpu) ||
        !parseOptionalByteCount(obj.value(QStringLiteral("ram_bytes")), false, ram) ||
        !parseOptionalByteCount(obj.value(QStringLiteral("vram_bytes")), false, vram)) {
        return false;
    }

    cpuPercent = cpu;
    gpuPercent = gpu;
    ramBytes = ram;
    vramBytes = vram;
    return true;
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

    if (m_Streams.size() >= kMaxConcurrentStreams) {
        emit streamLaunchFailed(displayName, tr("At most %1 stream windows can run at the same time.")
                                                 .arg(kMaxConcurrentStreams));
        return false;
    }

    // Flush latest global and per-PC preferences to disk so the child process reads them.
    StreamingPreferences::get()->save();

    QString sanitizedName = NvComputer::sanitizeHostName(computerName);
    if (sanitizedName.isEmpty()) {
        sanitizedName = trimmedUuid;
    }

    auto* process = new QProcess(this);
    process->setWorkingDirectory(QDir::currentPath());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MOONLIGHT_METRICS_PIPE"), QStringLiteral("1"));
    env.insert(QStringLiteral("MOONLIGHT_CONTROL_PIPE"), QStringLiteral("1"));
    env.insert(QStringLiteral("MOONLIGHT_COMPUTER_NAME"), sanitizedName);
    env.remove(QString::fromLatin1(StreamWindowLaunch::kTargetScreenXEnv));
    env.remove(QString::fromLatin1(StreamWindowLaunch::kTargetScreenYEnv));

    QWindow* sourceWindow = QGuiApplication::focusWindow();
    if (sourceWindow == nullptr || !sourceWindow->isVisible()) {
        sourceWindow = nullptr;
        const QWindowList windows = QGuiApplication::topLevelWindows();
        for (QWindow* w : windows) {
            if (w != nullptr && w->isVisible()) {
                sourceWindow = w;
                break;
            }
        }
    }
    if (sourceWindow != nullptr && sourceWindow->screen() != nullptr) {
        const QRect screenGeo = sourceWindow->screen()->geometry();
        env.insert(QString::fromLatin1(StreamWindowLaunch::kTargetScreenXEnv), QString::number(screenGeo.x()));
        env.insert(QString::fromLatin1(StreamWindowLaunch::kTargetScreenYEnv), QString::number(screenGeo.y()));
    }
    process->setProcessEnvironment(env);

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
    // The UUID and the app name come from the host: they reach the child only hex-encoded,
    // never as arguments Qt or AppKit could read as options (StreamWindowLaunch)
    QStringList args = m_PrefixArgsOverride;
    args << StreamWindowLaunch::childArguments(trimmedUuid, trimmedApp);

    qInfo() << "Launching separate stream window for" << displayName << "(" << trimmedUuid << ") app:" << trimmedApp;
    process->start(program, args);

    // If FailedToStart fired synchronously inside start(), m_Streams no longer contains trimmedUuid.
    if (!m_Streams.contains(trimmedUuid)) {
        updateMetricsTimerState();
        return false;
    }

    // Seed CPU/RAM baseline immediately for this child PID.
    if (auto it = m_Streams.find(trimmedUuid); it != m_Streams.end() && it->process) {
        const qint64 pid = it->process->processId();
        if (pid > 0) {
            WindowActivation::prepareAndRaiseProcess(pid);
            const ProcessMetrics::Snapshot snap = ProcessMetrics::sampleProcess(pid, it->localState);
            if (snap.ramBytes >= 0) {
                it->clientRamBytes = snap.ramBytes;
            }
        }
    }

    updateMetricsTimerState();
    ++m_MetricsRevision;
    emit activeStreamsChanged();
    emit streamMetricsChanged();
    return true;
}

void StreamSessionManager::cancelStopKillTimer(ActiveStream& stream)
{
    if (stream.stopKillTimer) {
        QTimer* timer = stream.stopKillTimer;
        stream.stopKillTimer = nullptr;
        timer->stop();
        timer->disconnect(this);
        timer->deleteLater();
    }
}

bool StreamSessionManager::focusStream(const QString& computerUuid)
{
    const QString trimmedUuid = computerUuid.trimmed();
    if (trimmedUuid.isEmpty()) {
        return false;
    }

    auto it = m_Streams.find(trimmedUuid);
    if (it == m_Streams.end() || it->stopping || !it->process || it->process->state() == QProcess::NotRunning) {
        return false;
    }

    const bool osRaised = WindowActivation::prepareAndRaiseProcess(it->process->processId());

    bool commandSent = false;
    if (it->process->isWritable() && it->process->bytesToWrite() < kMaxControlPipeBacklogBytes) {
        constexpr qint64 kCmdLen = static_cast<qint64>(sizeof(kControlFocusCommand) - 1);
        commandSent = (it->process->write(kControlFocusCommand, kCmdLen) == kCmdLen);
    }

    return osRaised || commandSent;
}

void StreamSessionManager::stopStreamInternal(ActiveStream& stream, bool force)
{
    if (!stream.process || stream.process->state() == QProcess::NotRunning) {
        const bool wasStopping = stream.stopping;
        stream.stopping = true;
        cancelHostMetricsReply(stream);
        cancelStopKillTimer(stream);
        if (!wasStopping) {
            emit streamStoppingChanged();
        }
        return;
    }

    if (stream.stopping) {
        if (!force && stream.stoppingStarted.isValid() && stream.stoppingStarted.elapsed() < m_ForceKillGraceMs) {
            qInfo() << "Ignoring rapid duplicate stop for" << stream.computerName << "(" << stream.computerUuid << ") during graceful shutdown";
            return;
        }
        cancelStopKillTimer(stream);
        qWarning() << "Force-killing stream window for" << stream.computerName << "(" << stream.computerUuid << ")";
        stream.process->kill();
        return;
    }

    const QString uuid = stream.computerUuid;
    const QString computerName = stream.computerName;
    const QPointer<QProcess> proc(stream.process);

    stream.stopping = true;
    stream.stoppingStarted.start();
    cancelHostMetricsReply(stream);
    cancelStopKillTimer(stream);
    qInfo() << "Stopping stream window for" << computerName << "(" << uuid << ")";
    if (proc) {
        proc->terminate();
    }

    auto* timer = new QTimer(this);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, [this, uuid, proc, timer]() {
        timer->deleteLater();
        const auto it = m_Streams.find(uuid);
        if (it != m_Streams.end() && it->stopKillTimer == timer) {
            it->stopKillTimer = nullptr;
        }
        if (proc && proc->state() != QProcess::NotRunning) {
            qWarning() << "Stream window for"
                       << (it != m_Streams.end() ? it->computerName : uuid)
                       << "did not exit after terminate(); killing process";
            proc->kill();
        }
    });
    stream.stopKillTimer = timer;
    timer->start(m_StopKillEscalationMs);

    // Emit after finishing all mutations on `stream` so listeners that modify
    // `m_Streams` (causing QHash rehashing) cannot dangle the reference.
    emit streamStoppingChanged();
}

bool StreamSessionManager::stopStream(const QString& computerUuid, bool force)
{
    const QString trimmedUuid = computerUuid.trimmed();
    auto it = m_Streams.find(trimmedUuid);
    if (it == m_Streams.end()) {
        return false;
    }

    stopStreamInternal(*it, force);
    return true;
}

void StreamSessionManager::stopAllStreams()
{
    const QStringList uuids = m_Streams.keys();
    for (const QString& uuid : uuids) {
        auto it = m_Streams.find(uuid);
        if (it != m_Streams.end()) {
            stopStreamInternal(*it);
        }
    }
}

void StreamSessionManager::handleProcessReadyReadStdOut(const QString& computerUuid, QProcess* process)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || it->process != process || !process) {
        return;
    }

    // Drain stdout continuously so child processes never block on a full OS pipe buffer,
    // while keeping line assembly strictly bounded.
    const QByteArray chunk = process->readAllStandardOutput();
    qsizetype start = 0;
    bool updated = false;

    while (start < chunk.size()) {
        const qsizetype nl = chunk.indexOf('\n', start);
        if (nl < 0) {
            if (!it->discardingOversizedStdoutLine) {
                const qsizetype rem = chunk.size() - start;
                if (it->stdoutLineBuffer.size() + rem > kMaxStdoutLineBytes) {
                    it->stdoutLineBuffer.clear();
                    it->discardingOversizedStdoutLine = true;
                } else {
                    it->stdoutLineBuffer.append(chunk.constData() + start, rem);
                }
            }
            break;
        }

        if (it->discardingOversizedStdoutLine) {
            it->discardingOversizedStdoutLine = false;
            it->stdoutLineBuffer.clear();
        } else {
            const qsizetype segLen = nl - start;
            QByteArray fullLine;
            if (it->stdoutLineBuffer.size() + segLen <= kMaxStdoutLineBytes) {
                fullLine = std::move(it->stdoutLineBuffer);
                fullLine.append(chunk.constData() + start, segLen);
            }
            it->stdoutLineBuffer.clear();

            double gpu = -1.0;
            qint64 vram = -1;
            QString conflictId;
            if (!fullLine.isEmpty()) {
                if (parseClientGpuMetricsLine(fullLine, gpu, vram)) {
                    it->clientGpuPercent = gpu;
                    if (vram >= 0) {
                        it->clientVramBytes = vram;
                    }
                    updated = true;
                }
                else if (parseShortcutConflictLine(fullLine, conflictId)) {
                    emit shortcutConflictReported(conflictId);
                }
            }
        }
        start = nl + 1;
    }

    if (updated) {
        ++m_MetricsRevision;
        emit streamMetricsChanged();
    }
}

void StreamSessionManager::handleProcessReadyReadStdErr(const QString& computerUuid, QProcess* process)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || it->process != process || !process) {
        return;
    }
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
    cancelHostMetricsReply(*it);
    cancelStopKillTimer(*it);
    m_Streams.erase(it);

    if (process) {
        process->disconnect(this);
        process->deleteLater();
    }

    updateMetricsTimerState();
    ++m_MetricsRevision;
    emit activeStreamsChanged();
    if (stopping) {
        emit streamStoppingChanged();
    }
    emit streamMetricsChanged();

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
    const QString stderrText = sanitizeChildErrorText(tail);
    cancelHostMetricsReply(*it);
    cancelStopKillTimer(*it);
    m_Streams.erase(it);

    if (process) {
        process->disconnect(this);
        process->deleteLater();
    }

    updateMetricsTimerState();
    ++m_MetricsRevision;
    emit activeStreamsChanged();
    if (stopping) {
        emit streamStoppingChanged();
    }
    emit streamMetricsChanged();

    if (!stopping && (exitStatus != QProcess::NormalExit || exitCode != 0)) {
        const QString msg = stderrText.isEmpty()
                ? tr("Stream process exited unexpectedly (code %1).").arg(exitCode)
                : stderrText;
        emit streamLaunchFailed(displayName, msg);
    }
}

void StreamSessionManager::updateMetricsTimerState()
{
    if (!m_MetricsTimer) {
        return;
    }
    if (m_Streams.isEmpty()) {
        if (m_MetricsTimer->isActive()) {
            m_MetricsTimer->stop();
        }
    } else {
        if (!m_MetricsTimer->isActive()) {
            m_MetricsTimer->start();
        }
    }
}

void StreamSessionManager::cancelHostMetricsReply(ActiveStream& stream)
{
    stream.hostMetricsReplyStarted.invalidate();
    if (stream.hostMetricsReply) {
        QNetworkReply* reply = stream.hostMetricsReply;
        stream.hostMetricsReply = nullptr;
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
}

StreamSessionManager::HostMetricsTarget StreamSessionManager::resolveHostMetricsTarget(const QString& computerUuid) const
{
    if (const auto testIt = m_TestHostTargets.constFind(computerUuid); testIt != m_TestHostTargets.constEnd()) {
        return *testIt;
    }

    HostMetricsTarget target;
    if (!m_ComputerManagerObj) {
        target.skipReason = QStringLiteral("no_computer_manager");
        return target;
    }

    QVariantMap info;
    if (!QMetaObject::invokeMethod(m_ComputerManagerObj,
                                   "sdsMetricsTarget",
                                   Qt::DirectConnection,
                                   Q_RETURN_ARG(QVariantMap, info),
                                   Q_ARG(QString, computerUuid))) {
        target.skipReason = QStringLiteral("invoke_failed");
        return target;
    }

    target.host = info.value(QStringLiteral("host")).toString();
    if (target.host.isEmpty()) {
        target.skipReason = info.value(QStringLiteral("skipReason")).toString();
        if (target.skipReason.isEmpty()) {
            target.skipReason = QStringLiteral("empty_host");
        }
    }
    const int port = info.value(QStringLiteral("httpsPort")).toInt();
    if (port > 0 && port <= 65535) {
        target.httpsPort = static_cast<quint16>(port);
    }
    const QByteArray certPem = info.value(QStringLiteral("serverCertPem")).toByteArray();
    if (!certPem.isEmpty()) {
        target.serverCert = QSslCertificate(certPem, QSsl::Pem);
    }

    QSslConfiguration identity = IdentityManager::get()->getSslConfig();
    target.clientCert = identity.localCertificate();
    target.clientKey = identity.privateKey();
    return target;
}

void StreamSessionManager::pollAllStreamMetrics()
{
    if (m_Streams.isEmpty()) {
        updateMetricsTimerState();
        return;
    }

    const QStringList uuids = m_Streams.keys();
    bool localUpdated = false;

    for (const QString& uuid : uuids) {
        auto it = m_Streams.find(uuid);
        if (it == m_Streams.end()) {
            continue;
        }
        if (it->process && it->process->state() == QProcess::Running) {
            const qint64 pid = it->process->processId();
            if (pid > 0) {
                const ProcessMetrics::Snapshot snap = ProcessMetrics::sampleProcess(pid, it->localState);
                if (snap.valid) {
                    if (snap.cpuPercent >= 0.0) {
                        it->clientCpuPercent = snap.cpuPercent;
                    }
                    if (snap.ramBytes >= 0) {
                        it->clientRamBytes = snap.ramBytes;
                    }
                    if (snap.gpuPercent >= 0.0) {
                        it->clientGpuPercent = snap.gpuPercent;
                    }
                    if (snap.vramBytes >= 0) {
                        it->clientVramBytes = snap.vramBytes;
                    }
                    localUpdated = true;
                }
            }
        }
        bool watchdogCounted = false;
        if (!it->stopping && !it->hostMetricsUnsupported &&
            it->hostMetricsReply && it->hostMetricsReplyStarted.isValid() &&
            it->hostMetricsReplyStarted.elapsed() >= m_HostMetricsWatchdogMs) {
            const QString stallKey = QStringLiteral("stalled");
            if (it->hostMetricsLastErrorKey != stallKey) {
                it->hostMetricsLastErrorKey = stallKey;
                qWarning() << "Host metrics request stalled for" << it->computerName << "(" << uuid << "); aborting and retrying";
            }
            cancelHostMetricsReply(*it);
            ++it->hostMetricsConsecutiveFailures;
            watchdogCounted = true;
            if (it->hostMetricsConsecutiveFailures >= 3 && it->hasHostMetrics) {
                it->hasHostMetrics = false;
                it->hostCpuPercent = -1.0;
                it->hostGpuPercent = -1.0;
                it->hostRamBytes = -1;
                it->hostVramBytes = -1;
                localUpdated = true;
            }
        }
        if (!it->stopping && !it->hostMetricsUnsupported && !it->hostMetricsReply) {
            pollHostMetricsForStream(uuid, watchdogCounted);
        }
    }

    if (localUpdated) {
        ++m_MetricsRevision;
        emit streamMetricsChanged();
    }
}

void StreamSessionManager::pollHostMetricsForStream(const QString& computerUuid, bool watchdogCountedThisTick)
{
    auto it = m_Streams.find(computerUuid);
    if (it == m_Streams.end() || !m_Nam) {
        return;
    }

    const HostMetricsTarget target = resolveHostMetricsTarget(computerUuid);
    QHostAddress parsedHost;
    QUrl url;
    QString skipReason;
    if (target.host.isEmpty()) {
        skipReason = target.skipReason.isEmpty() ? QStringLiteral("empty_host") : target.skipReason;
    } else if (!parsedHost.setAddress(target.host)) {
        skipReason = QStringLiteral("invalid_host_address");
    } else if (!LanPolicy::isPermittedConnectionTarget(parsedHost)) {
        skipReason = QStringLiteral("lan_policy_blocked");
    } else if (target.httpsPort == 0) {
        skipReason = QStringLiteral("invalid_https_port");
    } else if (target.serverCert.isNull()) {
        skipReason = QStringLiteral("missing_server_cert");
    } else if (target.clientCert.isNull() || target.clientKey.isNull()) {
        skipReason = QStringLiteral("missing_client_identity");
    } else {
        url.setScheme(QStringLiteral("https"));
        url.setHost(parsedHost.toString());
        url.setPort(target.httpsPort);
        url.setPath(QStringLiteral("/sds/v1/metrics"));
        if (!url.isValid()) {
            skipReason = QStringLiteral("invalid_url");
        }
    }

    if (!skipReason.isEmpty()) {
        const QString skipKey = QStringLiteral("skip:") + skipReason;
        if (it->hostMetricsLastErrorKey != skipKey) {
            it->hostMetricsLastErrorKey = skipKey;
            qWarning() << "Skipping host metrics poll for" << it->computerName << "reason:" << skipReason;
        }
        if (!watchdogCountedThisTick) {
            ++it->hostMetricsConsecutiveFailures;
            if (it->hostMetricsConsecutiveFailures >= 3 && it->hasHostMetrics) {
                it->hasHostMetrics = false;
                it->hostCpuPercent = -1.0;
                it->hostGpuPercent = -1.0;
                it->hostRamBytes = -1;
                it->hostVramBytes = -1;
                ++m_MetricsRevision;
                emit streamMetricsChanged();
            }
        }
        return;
    }

    // Strict pinning + TLS 1.3+ + post-quantum X25519MLKEM768 + mTLS client identity.
    QSslConfiguration ssl = CertPinning::restrictToPinned(QSslConfiguration::defaultConfiguration(), target.serverCert);
    ssl.setPeerVerifyMode(QSslSocket::VerifyPeer);
    ssl.setLocalCertificate(target.clientCert);
    ssl.setPrivateKey(target.clientKey);

    QNetworkRequest request(url);
    request.setSslConfiguration(ssl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
#endif
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    request.setTransferTimeout(m_HostMetricsTimeoutMs);
    const int fallbackAbortMs = m_HostMetricsTimeoutMs + 1000;
#else
    const int fallbackAbortMs = m_HostMetricsTimeoutMs;
#endif

    QNetworkReply* reply = m_Nam->get(request);
    const QPointer<QNetworkReply> guardedReply(reply);
    QTimer::singleShot(fallbackAbortMs, reply, [guardedReply]() {
        if (guardedReply && guardedReply->isRunning()) {
            guardedReply->abort();
        }
    });
    reply->setReadBufferSize(kMaxHostMetricsBodyBytes + 1);
    CertPinning::enforce(reply, target.serverCert);
    it->hostMetricsReply = reply;
    it->hostMetricsReplyStarted.start();

    connect(reply, &QNetworkReply::downloadProgress, this, [reply](qint64 bytesReceived, qint64 bytesTotal) {
        if (bytesReceived > kMaxHostMetricsBodyBytes || bytesTotal > kMaxHostMetricsBodyBytes) {
            reply->setProperty("sdsOversize", true);
            reply->abort();
        }
    });
    connect(reply, &QIODevice::readyRead, this, [reply]() {
        if (reply->bytesAvailable() > kMaxHostMetricsBodyBytes) {
            reply->setProperty("sdsOversize", true);
            reply->abort();
        }
    });

    connect(reply, &QNetworkReply::finished, this, [this, computerUuid, reply]() {
        auto streamIt = m_Streams.find(computerUuid);
        if (streamIt == m_Streams.end() || streamIt->hostMetricsReply != reply) {
            reply->deleteLater();
            return;
        }
        streamIt->hostMetricsReply = nullptr;
        streamIt->hostMetricsReplyStarted.invalidate();

        auto clearStaleHostMetrics = [this, &streamIt]() {
            if (streamIt->hasHostMetrics) {
                streamIt->hasHostMetrics = false;
                streamIt->hostCpuPercent = -1.0;
                streamIt->hostGpuPercent = -1.0;
                streamIt->hostRamBytes = -1;
                streamIt->hostVramBytes = -1;
                ++m_MetricsRevision;
                emit streamMetricsChanged();
            }
        };

        auto logFailureOnce = [&streamIt](const QString& key, const QString& detail, bool alwaysLog = false) {
            if (alwaysLog || streamIt->hostMetricsLastErrorKey != key) {
                streamIt->hostMetricsLastErrorKey = key;
                qWarning().noquote() << detail;
            }
        };

        const bool rejected = CertPinning::wasRejected(reply);
        const bool oversize = reply->property("sdsOversize").toBool();
        const bool hasRedirect = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).isValid();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QNetworkReply::NetworkError netErr = reply->error();
        const QByteArray payload = (!rejected && !oversize && !hasRedirect && httpStatus == 200 && netErr == QNetworkReply::NoError)
                ? reply->read(kMaxHostMetricsBodyBytes + 1)
                : QByteArray();
        reply->deleteLater();

        if (rejected || hasRedirect || (httpStatus >= 300 && httpStatus < 400)) {
            const QString key = rejected
                    ? QStringLiteral("rejected")
                    : QStringLiteral("redirect:") + QString::number(httpStatus);
            logFailureOnce(key,
                           QStringLiteral("Host metrics request rejected for %1 status: %2 err: %3")
                               .arg(streamIt->computerName)
                               .arg(httpStatus)
                               .arg(static_cast<int>(netErr)),
                           rejected);
            clearStaleHostMetrics();
            return;
        }
        if (httpStatus == 404) {
            logFailureOnce(QStringLiteral("http:404"),
                           QStringLiteral("Host metrics endpoint returned 404 for %1; disabling polling")
                               .arg(streamIt->computerName),
                           true);
            streamIt->hostMetricsUnsupported = true;
            clearStaleHostMetrics();
            return;
        }
        if (httpStatus == 401 || httpStatus == 403 || httpStatus == 409) {
            logFailureOnce(QStringLiteral("denied:") + QString::number(httpStatus),
                           QStringLiteral("Host metrics request denied for %1 status: %2 err: %3")
                               .arg(streamIt->computerName)
                               .arg(httpStatus)
                               .arg(static_cast<int>(netErr)));
            clearStaleHostMetrics();
            return;
        }
        if (oversize || payload.size() > kMaxHostMetricsBodyBytes || netErr != QNetworkReply::NoError || httpStatus != 200) {
            logFailureOnce(QStringLiteral("failed:%1:%2").arg(httpStatus).arg(static_cast<int>(netErr)),
                           QStringLiteral("Host metrics request failed for %1 status: %2 err: %3")
                               .arg(streamIt->computerName)
                               .arg(httpStatus)
                               .arg(static_cast<int>(netErr)));
            if (httpStatus != 429) {
                ++streamIt->hostMetricsConsecutiveFailures;
                if (streamIt->hostMetricsConsecutiveFailures >= 3) {
                    clearStaleHostMetrics();
                }
            }
            return;
        }

        double cpu = -1.0;
        double gpu = -1.0;
        qint64 ram = -1;
        qint64 vram = -1;
        if (!parseHostMetricsJson(payload, cpu, gpu, ram, vram)) {
            logFailureOnce(QStringLiteral("invalid_json"),
                           QStringLiteral("Host metrics response invalid JSON for %1")
                               .arg(streamIt->computerName));
            ++streamIt->hostMetricsConsecutiveFailures;
            if (streamIt->hostMetricsConsecutiveFailures >= 3) {
                clearStaleHostMetrics();
            }
            return;
        }

        if (!streamIt->hostMetricsLastErrorKey.isEmpty()) {
            qInfo() << "Host metrics recovered for" << streamIt->computerName;
            streamIt->hostMetricsLastErrorKey.clear();
        }
        streamIt->hostMetricsConsecutiveFailures = 0;
        streamIt->hostCpuPercent = cpu;
        streamIt->hostGpuPercent = gpu;
        streamIt->hostRamBytes = ram;
        streamIt->hostVramBytes = vram;
        streamIt->hasHostMetrics = true;
        ++m_MetricsRevision;
        emit streamMetricsChanged();
    });
}
