#include "computermanager.h"
#include "boxartmanager.h"
#include "certpinning.h"
#include "identitymanager.h"
#include "lanpolicy.h"
#include "nvhttp.h"
#include "nvpairingmanager.h"

#include <Limelight.h>
#include <QtEndian>

#include <QCryptographicHash>
#include <QThread>
#include <QThreadPool>
#include <QCoreApplication>
#include <QRandomGenerator>

#define SER_HOSTS "hosts"
#define SER_HOSTS_BACKUP "hostsbackup"

class PcMonitorThread : public QThread
{
    Q_OBJECT

#define TRIES_BEFORE_OFFLINING 2
#define POLLS_PER_APPLIST_FETCH 10

public:
    PcMonitorThread(NvComputer* computer)
        : m_Computer(computer)
    {
        setObjectName("Polling thread for " + computer->name);
    }

private:
    bool tryPollComputer(QNetworkAccessManager* nam, NvAddress address, bool& changed)
    {
        uint16_t httpsPort = 0;
        QSslCertificate serverCert;
        bool useTrueUid = false;
        {
            QReadLocker lock(&m_Computer->lock);
            serverCert = m_Computer->serverCert;
            useTrueUid = !m_Computer->isNvidiaServerSoftware;
            if (!serverCert.isNull()) {
                httpsPort = m_Computer->activeHttpsPort ? m_Computer->activeHttpsPort : NvHTTP::inferHttpsPort(address.port(), 0);
            }
        }
        NvHTTP http(address, httpsPort, serverCert, useTrueUid, nam);

        QString serverInfo;
        try {
            serverInfo = http.getServerInfo(NvHTTP::NvLogLevel::NVLL_NONE, true);
        } catch (const GfeHttpResponseException& e) {
            // If our pinned cert is non-CNSA-2.0 (legacy RSA-2048) and TLS verification rejected it,
            // probe unpinned TLS 1.3 /serverinfo and clear the stale pin only if the matching host
            // explicitly reports PairStatus=0 (forcing user PIN re-pair instead of trusting unverified certs).
            if (e.getStatusCode() == 495 && !serverCert.isNull() && !CertPinning::isCnsa2CompliantCert(serverCert)) {
                NvHTTP probeHttp(address, httpsPort, QSslCertificate(), useTrueUid, nam);
                try {
                    const QString probeInfo = probeHttp.getServerInfo(NvHTTP::NvLogLevel::NVLL_NONE, true);
                    NvComputer probeState(probeHttp, probeInfo);
                    if (NvComputer::isValidUuid(probeState.uuid) &&
                            probeState.uuid == m_Computer->uuid &&
                            probeState.pairState == NvComputer::PS_NOT_PAIRED) {
                        {
                            QWriteLocker writeLock(&m_Computer->lock);
                            m_Computer->serverCert = QSslCertificate();
                            m_Computer->pairState = NvComputer::PS_NOT_PAIRED;
                        }
                        m_Computer->update(probeState);
                        changed = true;
                        return true;
                    }
                } catch (...) {
                }
            }
            return false;
        } catch (...) {
            return false;
        }

        NvComputer newState(http, serverInfo);

        // Ensure the machine that responded is the one we intended to contact
        if (!NvComputer::isValidUuid(newState.uuid) || m_Computer->uuid != newState.uuid) {
            qInfo() << "Found unexpected PC" << newState.name << "looking for" << m_Computer->name;
            return false;
        }

        changed = m_Computer->update(newState);
        return true;
    }

    bool updateAppList(QNetworkAccessManager* nam, bool& changed)
    {
        NvHTTP http(m_Computer, nam);

        QVector<NvApp> appList;

        try {
            appList = http.getAppList();
            if (appList.isEmpty()) {
                return false;
            }
        } catch (...) {
            return false;
        }

        QWriteLocker lock(&m_Computer->lock);
        changed = m_Computer->updateAppList(appList);
        return true;
    }

    void run() override
    {
        // Reduce the power and performance impact of our
        // computer status polling while it's running.
        setPriority(QThread::LowPriority);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        setServiceLevel(QThread::QualityOfService::Eco);
#endif

        // Share the QNetworkAccessManager to conserve resources when polling.
        // Each instance creates a worker thread, so sharing them ensures that
        // we are not spamming a new thread for every single polling attempt.
        //
        // Since QThread inherit the priority of the current thread, this also
        // ensures that the NAM's worker thread will inherit our lower priority.
        QNetworkAccessManager nam;

        // Always fetch the applist the first time
        int pollsSinceLastAppListFetch = POLLS_PER_APPLIST_FETCH;
        while (!isInterruptionRequested()) {
            bool stateChanged = false;
            bool online = false;
            bool wasOnline = m_Computer->state == NvComputer::CS_ONLINE;
            for (int i = 0; i < (wasOnline ? TRIES_BEFORE_OFFLINING : 1) && !online; i++) {
                for (auto& address : m_Computer->uniqueAddresses()) {
                    if (isInterruptionRequested()) {
                        return;
                    }

                    if (tryPollComputer(&nam, address, stateChanged)) {
                        if (!wasOnline) {
                            qInfo() << m_Computer->name << "is now online at" << m_Computer->activeAddress.toString();
                        }
                        online = true;
                        break;
                    }
                }
            }

            // Check if we failed after all retry attempts
            if (!online && m_Computer->state != NvComputer::CS_OFFLINE) {
                qInfo() << m_Computer->name << "is now offline";
                {
                    QWriteLocker writeLocker(&m_Computer->lock);
                    m_Computer->state = NvComputer::CS_OFFLINE;
                }
                stateChanged = true;
            }

            // Grab the applist if it's empty or it's been long enough that we need to refresh
            pollsSinceLastAppListFetch++;
            if (m_Computer->state == NvComputer::CS_ONLINE &&
                    m_Computer->pairState == NvComputer::PS_PAIRED &&
                    (m_Computer->appList.isEmpty() || pollsSinceLastAppListFetch >= POLLS_PER_APPLIST_FETCH)) {
                // Notify prior to the app list poll since it may take a while, and we don't
                // want to delay onlining of a machine, especially if we already have a cached list.
                if (stateChanged) {
                    emit computerStateChanged(m_Computer);
                    stateChanged = false;
                }

                if (updateAppList(&nam, stateChanged)) {
                    pollsSinceLastAppListFetch = 0;
                }
            }

            if (stateChanged) {
                // Tell anyone listening that we've changed state
                emit computerStateChanged(m_Computer);
            }

            // Wait a bit to poll again, but do it in 100 ms chunks
            // so we can be interrupted reasonably quickly.
            // FIXME: QWaitCondition would be better.
            for (int i = 0; i < 30 && !isInterruptionRequested(); i++) {
                QThread::msleep(100);
            }
        }
    }

signals:
   void computerStateChanged(NvComputer* computer);

private:
    NvComputer* m_Computer;
};

ComputerManager::ComputerManager(StreamingPreferences* prefs,
                                 std::optional<bool> rotatedIdentityOverride)
    : m_Prefs(prefs),
      m_PollingRef(0),
      m_MdnsBrowser(nullptr),
      m_NeedsDelayedFlush(false),
      m_RotatedLegacyPairedHostCount(0)
{
    QSettings settings;

    // If there's a hosts backup copy, we must have failed to commit
    // a previous update before exiting. Restore the backup now.
    int hosts = settings.beginReadArray(SER_HOSTS_BACKUP);
    if (hosts == 0) {
        // If there's no host backup, read from the primary location.
        settings.endArray();
        hosts = settings.beginReadArray(SER_HOSTS);
    }

    const bool rotatedIdentity = rotatedIdentityOverride.has_value()
                                     ? *rotatedIdentityOverride
                                     : IdentityManager::get()->rotatedLegacyIdentity();
    bool clearedAnyLegacyPins = false;

    // Inflate our hosts from QSettings
    for (int i = 0; i < hosts; i++) {
        settings.setArrayIndex(i);
        NvComputer* computer = new NvComputer(settings);
        if (!NvComputer::isValidUuid(computer->uuid)) {
            qWarning() << "Ignoring persisted host with invalid UUID";
            delete computer;
            continue;
        }
        m_KnownHosts[computer->uuid] = computer;
        m_LastSerializedHosts[computer->uuid] = *computer;
        if (rotatedIdentity && !computer->serverCert.isNull()) {
            qInfo() << "Clearing pinned server certificate for" << computer->name
                    << "after client identity rotation to CNSA 2.0";
            computer->serverCert = QSslCertificate();
            computer->pairState = NvComputer::PS_NOT_PAIRED;
            clearedAnyLegacyPins = true;
            m_RotatedLegacyPairedHostCount++;
        }
    }
    settings.endArray();

    // Start the delayed flush thread to handle saveHosts() calls
    m_DelayedFlushThread = new DelayedFlushThread(this);
    m_DelayedFlushThread->start();
    if (clearedAnyLegacyPins) {
        saveHosts();
    }
    if (m_RotatedLegacyPairedHostCount > 0) {
        qWarning() << "Moonlight upgraded its client certificate to CNSA 2.0 (ECDSA P-384) and cleared"
                   << m_RotatedLegacyPairedHostCount
                   << "legacy host pairing(s); one-time re-pairing via the Sunshine Web UI is required.";
    }

    // To quit in a timely manner, we must block additional requests
    // after we receive the aboutToQuit() signal. This is necessary
    // because NvHTTP uses aboutToQuit() to abort requests in progress
    // while quitting, however this is a one time signal - additional
    // requests would not be aborted and block termination.
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &ComputerManager::handleAboutToQuit);
}

ComputerManager::~ComputerManager()
{
    // Stop the delayed flush thread before acquiring the lock in write mode
    // to avoid deadlocking with a flush that needs the lock in read mode.
    {
        // Acquire the delayed flush mutex before requesting interruption and
        // waking the thread so we cannot race with its predicate check and wait().
        {
            QMutexLocker locker(&m_DelayedFlushMutex);
            m_DelayedFlushThread->requestInterruption();
            m_DelayedFlushCondition.wakeOne();
        }

        // Wait for it to terminate (and finish any pending flush)
        m_DelayedFlushThread->wait();
        delete m_DelayedFlushThread;

        // Delayed flushes should have completed by now
        Q_ASSERT(!m_NeedsDelayedFlush);
    }

    QWriteLocker lock(&m_Lock);

    // Delete machines that haven't been resolved yet
    while (!m_PendingResolution.isEmpty()) {
        MdnsPendingComputer* computer = m_PendingResolution.first();
        delete computer;
        m_PendingResolution.removeFirst();
    }

    // Delete the browser to stop discovery
    delete m_MdnsBrowser;
    m_MdnsBrowser = nullptr;

    // Interrupt polling
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }

    // Delete all polling entries (and associated threads)
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        delete entry;
    }

    // Cancel and wait for any in-flight pairing tasks before deleting NvComputer objects
    QList<std::shared_ptr<NvHttpCancelToken>> pendingCancels;
    {
        QMutexLocker pairingLocker(&m_PairingMutex);
        m_ActivePairingCancel.reset();
        m_ActivePairingId = 0;
        for (const auto& entry : std::as_const(m_InFlightPairingCancels)) {
            if (entry.second) {
                pendingCancels.append(entry.second);
            }
        }
        m_InFlightPairingCancels.clear();
    }
    for (const auto& token : std::as_const(pendingCancels)) {
        token->cancel();
    }
    for (const auto& token : std::as_const(pendingCancels)) {
        token->waitForFinished(3000);
    }

    // Destroy all NvComputer objects now that polling is halted
    for (NvComputer* computer : std::as_const(m_KnownHosts)) {
        delete computer;
    }
}

void DelayedFlushThread::run() {
    for (;;) {
        // Wait for a delayed flush request or an interruption
        {
            QMutexLocker locker(&m_ComputerManager->m_DelayedFlushMutex);

            while (!QThread::currentThread()->isInterruptionRequested() && !m_ComputerManager->m_NeedsDelayedFlush) {
                m_ComputerManager->m_DelayedFlushCondition.wait(&m_ComputerManager->m_DelayedFlushMutex);
            }

            // Bail without flushing if we woke up for an interruption alone.
            // If we have both an interruption and a flush request, do the flush.
            if (!m_ComputerManager->m_NeedsDelayedFlush) {
                Q_ASSERT(QThread::currentThread()->isInterruptionRequested());
                break;
            }

            // Reset the delayed flush flag to ensure any racing saveHosts() call will set it again
            m_ComputerManager->m_NeedsDelayedFlush = false;

            // Update the last serialized hosts map under the delayed flush mutex
            m_ComputerManager->m_LastSerializedHosts.clear();
            for (const NvComputer* computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                // Copy the current state of the NvComputer to allow us to check later if we need
                // to serialize it again when attribute updates occur.
                QReadLocker computerLock(&computer->lock);
                m_ComputerManager->m_LastSerializedHosts[computer->uuid] = *computer;
            }
        }

        // Perform the flush
        {
            QSettings settings;

            // First, write to the backup location
            settings.beginWriteArray(SER_HOSTS_BACKUP);
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                int i = 0;
                for (const NvComputer* computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    settings.setArrayIndex(i++);
                    computer->serialize(settings, false);
                }
            }
            settings.endArray();

            // Next, write to the primary location
            settings.remove(SER_HOSTS);
            settings.beginWriteArray(SER_HOSTS);
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                int i = 0;
                for (const NvComputer* computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    settings.setArrayIndex(i++);
                    computer->serialize(settings, true);
                }
            }
            settings.endArray();

            // Finally, delete the backup copy
            settings.remove(SER_HOSTS_BACKUP);
        }
    }
}

void ComputerManager::saveHosts()
{
    Q_ASSERT(m_DelayedFlushThread != nullptr && m_DelayedFlushThread->isRunning());

    // Punt to a worker thread because QSettings on macOS can take ages (> 500 ms)
    // to persist our host list to disk (especially when a host has a bunch of apps).
    QMutexLocker locker(&m_DelayedFlushMutex);
    m_NeedsDelayedFlush = true;
    m_DelayedFlushCondition.wakeOne();
}

QHostAddress ComputerManager::getBestLanAddressV6(QVector<QHostAddress> &addresses)
{
    QHostAddress fallbackLinkLocal;
    for (const QHostAddress& address : addresses) {
        if (address.protocol() == QAbstractSocket::IPv6Protocol &&
                LanPolicy::isPermittedConnectionTarget(address)) {
            if (address.isInSubnet(QHostAddress(QStringLiteral("fc00::")), 7)) {
                return address;
            }
            if (fallbackLinkLocal.isNull()) {
                fallbackLinkLocal = address;
            }
        }
    }

    return fallbackLinkLocal;
}

void ComputerManager::startPolling()
{
    QWriteLocker lock(&m_Lock);

    if (++m_PollingRef > 1) {
        return;
    }

    if (m_Prefs->enableMdns) {
        // Start an MDNS query for GameStream hosts
        m_MdnsServer.reset(new QMdnsEngine::Server());
        m_MdnsBrowser = new QMdnsEngine::Browser(m_MdnsServer.data(), "_nvstream._tcp.local.");
        connect(m_MdnsBrowser, &QMdnsEngine::Browser::serviceAdded,
                this, [this](const QMdnsEngine::Service& service) {
            qInfo() << "Discovered mDNS host:" << service.hostname();

            MdnsPendingComputer* pendingComputer = new MdnsPendingComputer(m_MdnsServer, service);
            connect(pendingComputer, &MdnsPendingComputer::resolvedHost,
                    this, &ComputerManager::handleMdnsServiceResolved);
            m_PendingResolution.append(pendingComputer);
        });
    }
    else {
        qWarning() << "mDNS is disabled by user preference";
    }

    // Start polling threads for each known host
    QMapIterator<QString, NvComputer*> i(m_KnownHosts);
    while (i.hasNext()) {
        i.next();
        startPollingComputer(i.value());
    }
}

// Must hold m_Lock for write
void ComputerManager::startPollingComputer(NvComputer* computer)
{
    if (m_PollingRef == 0) {
        return;
    }

    ComputerPollingEntry* pollingEntry;

    if (!m_PollEntries.contains(computer->uuid)) {
        pollingEntry = m_PollEntries[computer->uuid] = new ComputerPollingEntry();
    }
    else {
        pollingEntry = m_PollEntries[computer->uuid];
    }

    if (!pollingEntry->isActive()) {
        PcMonitorThread* thread = new PcMonitorThread(computer);
        connect(thread, &PcMonitorThread::computerStateChanged,
                this, &ComputerManager::handleComputerStateChanged);
        pollingEntry->setActiveThread(thread);
        thread->start();
    }
}

void ComputerManager::handleMdnsServiceResolved(MdnsPendingComputer* computer,
                                                QVector<QHostAddress>& addresses)
{
    QHostAddress v6Lan = getBestLanAddressV6(addresses);
    NvAddress v6Address = v6Lan.isNull() ? NvAddress() : NvAddress(v6Lan, computer->port());
    bool added = false;

    // Add the host using a permitted LAN IPv4 address
    for (const QHostAddress& address : std::as_const(addresses)) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol &&
                LanPolicy::isPermittedConnectionTarget(address)) {
            addNewHost(NvAddress(address, computer->port()),
                       true, computer->hostname(),
                       v6Address);
            added = true;
            break;
        }
    }

    if (!added) {
        // If we get here, there wasn't a permitted IPv4 address so we'll try permitted IPv6
        if (!v6Lan.isNull()) {
            addNewHost(NvAddress(v6Lan, computer->port()),
                       true, computer->hostname(),
                       v6Address);
        }
    }

    m_PendingResolution.removeOne(computer);
    computer->deleteLater();
}

void ComputerManager::saveHost(NvComputer *computer)
{
    // If no serializable properties changed, don't bother saving hosts
    QMutexLocker lock(&m_DelayedFlushMutex);
    QReadLocker computerLock(&computer->lock);
    if (!m_LastSerializedHosts.value(computer->uuid).isEqualSerialized(*computer)) {
        // Queue a request for a delayed flush to QSettings outside of the lock
        computerLock.unlock();
        lock.unlock();
        saveHosts();
    }
}

void ComputerManager::handleComputerStateChanged(NvComputer* computer)
{
    emit computerStateChanged(computer);

    if (computer->pendingQuit && computer->currentGameId == 0) {
        computer->pendingQuit = false;
        emit quitAppCompleted(QVariant());
    }

    // Save updates to this host
    saveHost(computer);
}

QVector<NvComputer*> ComputerManager::getComputers()
{
    QReadLocker lock(&m_Lock);

    // Return a sorted host list
    auto hosts = QVector<NvComputer*>::fromList(m_KnownHosts.values());
    std::stable_sort(hosts.begin(), hosts.end(), [](const NvComputer* host1, const NvComputer* host2) {
        return host1->name.toLower() < host2->name.toLower();
    });
    return hosts;
}

QVariantMap ComputerManager::sdsMetricsTarget(const QString& uuid)
{
    QVariantMap result;
    if (uuid.isEmpty()) {
        result.insert(QStringLiteral("skipReason"), QStringLiteral("empty_uuid"));
        return result;
    }

    QReadLocker cmLock(&m_Lock);
    NvComputer* computer = m_KnownHosts.value(uuid, nullptr);
    if (!computer) {
        result.insert(QStringLiteral("skipReason"), QStringLiteral("unknown_host"));
        return result;
    }

    QReadLocker pcLock(&computer->lock);
    if (computer->pairState != NvComputer::PS_PAIRED) {
        result.insert(QStringLiteral("skipReason"), QStringLiteral("not_paired"));
        return result;
    }
    if (computer->state != NvComputer::CS_ONLINE) {
        result.insert(QStringLiteral("skipReason"), QStringLiteral("offline"));
        return result;
    }
    if (computer->serverCert.isNull()) {
        result.insert(QStringLiteral("skipReason"), QStringLiteral("missing_server_cert"));
        return result;
    }

    const QString host = computer->activeAddress.address();
    if (host.isEmpty()) {
        result.insert(QStringLiteral("skipReason"), QStringLiteral("empty_address"));
        return result;
    }

    const quint16 httpsPort = computer->activeHttpsPort != 0
            ? computer->activeHttpsPort
            : DEFAULT_HTTPS_PORT;

    result.insert(QStringLiteral("host"), host);
    result.insert(QStringLiteral("httpsPort"), static_cast<int>(httpsPort));
    result.insert(QStringLiteral("serverCertPem"), computer->serverCert.toPem());
    return result;
}

QVariantList ComputerManager::sdsFleetHosts() const
{
    QVariantList result;
    QReadLocker cmLock(&m_Lock);
    const QList<NvComputer*> hosts = m_KnownHosts.values();

    for (NvComputer* pc : hosts) {
        if (!pc) {
            continue;
        }
        QReadLocker pcLock(&pc->lock);
        const bool isPaired = (pc->pairState == NvComputer::PS_PAIRED) ||
                              (pc->pairState == NvComputer::PS_UNKNOWN && !pc->serverCert.isNull());
        if (!isPaired) {
            continue;
        }
        QString ip = pc->activeAddress.address().trimmed();
        if (ip.isEmpty()) {
            ip = pc->localAddress.address().trimmed();
        }
        if (ip.isEmpty()) {
            ip = pc->manualAddress.address().trimmed();
        }
        if (ip.isEmpty()) {
            ip = pc->ipv6Address.address().trimmed();
        }
        if (ip.isEmpty()) {
            continue;
        }

        QVariantMap item;
        item.insert(QStringLiteral("uuid"), pc->uuid);
        item.insert(QStringLiteral("name"), pc->name);
        item.insert(QStringLiteral("hostIp"), ip);
        item.insert(QStringLiteral("httpsPort"),
                    pc->activeHttpsPort != 0 ? static_cast<int>(pc->activeHttpsPort) : DEFAULT_HTTPS_PORT);
        if (!pc->serverCert.isNull()) {
            const QString sha = QString::fromLatin1(
                QCryptographicHash::hash(pc->serverCert.toDer(), QCryptographicHash::Sha256).toHex());
            item.insert(QStringLiteral("pinnedCertSha256"), sha);
        }
        item.insert(QStringLiteral("online"), pc->state == NvComputer::CS_ONLINE);
        item.insert(QStringLiteral("paired"), true);
        item.insert(QStringLiteral("streaming"), pc->state == NvComputer::CS_ONLINE && pc->currentGameId != 0);
        if (!pc->sdsBuildCommit.isEmpty()) {
            item.insert(QStringLiteral("currentCommit"), pc->sdsBuildCommit);
        }
        if (!pc->sdsBuildVersion.isEmpty()) {
            item.insert(QStringLiteral("currentVersion"), pc->sdsBuildVersion);
        }
        item.insert(QStringLiteral("hostOs"), pc->sdsHostOs.trimmed().toLower());
        result.append(item);
    }
    std::stable_sort(result.begin(), result.end(), [](const QVariant& a, const QVariant& b) {
        return a.toMap().value(QStringLiteral("name")).toString().toLower() <
               b.toMap().value(QStringLiteral("name")).toString().toLower();
    });
    return result;
}

class DeferredHostDeletionTask : public QRunnable
{
public:
    DeferredHostDeletionTask(ComputerManager* cm, NvComputer* computer)
        : m_Computer(computer),
          m_ComputerManager(cm) {}

    void run()
    {
        ComputerPollingEntry* pollingEntry;
        QString removedUuid;

        // Only do the minimum amount of work while holding the writer lock.
        // We must release it before calling saveHosts().
        {
            QWriteLocker lock(&m_ComputerManager->m_Lock);
            {
                QReadLocker pcLock(&m_Computer->lock);
                removedUuid = m_Computer->uuid;
            }

            pollingEntry = m_ComputerManager->m_PollEntries.take(removedUuid);

            m_ComputerManager->m_KnownHosts.remove(removedUuid);
        }

        // Persist the new host list with this computer deleted
        m_ComputerManager->saveHosts();
        QMetaObject::invokeMethod(m_ComputerManager,
                                  "computerRemoved",
                                  Qt::QueuedConnection,
                                  Q_ARG(QString, removedUuid));

        // Delete the polling entry first. This will stop all polling threads too.
        delete pollingEntry;

        // Delete cached box art
        BoxArtManager::deleteBoxArt(m_Computer);

        // Wait for any cancelled pairing task referencing this computer to exit
        QList<std::shared_ptr<NvHttpCancelToken>> hostPairingCancels;
        {
            QMutexLocker pairingLocker(&m_ComputerManager->m_PairingMutex);
            for (auto it = m_ComputerManager->m_InFlightPairingCancels.begin();
                 it != m_ComputerManager->m_InFlightPairingCancels.end(); ) {
                if (it->first == m_Computer) {
                    if (it->second) {
                        hostPairingCancels.append(it->second);
                    }
                    it = m_ComputerManager->m_InFlightPairingCancels.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& token : std::as_const(hostPairingCancels)) {
            token->cancel();
        }
        for (const auto& token : std::as_const(hostPairingCancels)) {
            token->waitForFinished(3000);
        }

        // Finally, delete the computer itself. This must be done
        // last because the polling thread might be using it.
        delete m_Computer;
    }

private:
    NvComputer* m_Computer;
    ComputerManager* m_ComputerManager;
};

void ComputerManager::deleteHost(NvComputer* computer)
{
    if (computer != nullptr) {
        QList<std::shared_ptr<NvHttpCancelToken>> hostPairingCancels;
        {
            QMutexLocker pairingLocker(&m_PairingMutex);
            for (const auto& entry : std::as_const(m_InFlightPairingCancels)) {
                if (entry.first == computer && entry.second) {
                    hostPairingCancels.append(entry.second);
                    if (entry.second == m_ActivePairingCancel) {
                        m_ActivePairingCancel.reset();
                        m_ActivePairingId = 0;
                    }
                }
            }
        }
        for (const auto& token : std::as_const(hostPairingCancels)) {
            token->cancel();
        }
    }

    if (m_Prefs != nullptr && computer != nullptr) {
        QByteArray deletedFingerprint;
        {
            QReadLocker lock(&computer->lock);
            if (!computer->serverCert.isNull()) {
                deletedFingerprint = computer->serverCert.digest(QCryptographicHash::Sha256).toHex();
            }
        }
        if (!deletedFingerprint.isEmpty()) {
            const QString fp = QString::fromLatin1(deletedFingerprint);
            auto removeFingerprint = [prefs = m_Prefs, fp]() {
                bool changed = prefs->fileClipboardHosts.removeAll(fp) > 0;
                changed = prefs->clearHostOverrides(fp) || changed;
                if (changed) {
                    prefs->save();
                }
            };
            if (QThread::currentThread() == m_Prefs->thread()) {
                removeFingerprint();
            }
            else {
                QMetaObject::invokeMethod(m_Prefs, removeFingerprint, Qt::BlockingQueuedConnection);
            }
        }
    }

    // Punt to a worker thread to avoid stalling the
    // UI while waiting for the polling thread to die
    QThreadPool::globalInstance()->start(new DeferredHostDeletionTask(this, computer));
}

void ComputerManager::renameHost(NvComputer* computer, QString name)
{
    {
        QWriteLocker lock(&computer->lock);

        computer->name = name;
        computer->hasCustomName = true;
    }

    // Notify the UI of the state change
    handleComputerStateChanged(computer);
}

void ComputerManager::clientSideAttributeUpdated(NvComputer* computer)
{
    // Notify the UI of the state change
    handleComputerStateChanged(computer);
}

void ComputerManager::handleAboutToQuit()
{
    QReadLocker lock(&m_Lock);

    // Interrupt polling threads immediately, so they
    // avoid making additional requests while quitting
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }
}

class PendingPairingTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingPairingTask(ComputerManager* computerManager,
                       NvComputer* computer,
                       QString pin,
                       std::shared_ptr<NvHttpCancelToken> cancelToken)
        : m_ComputerManager(computerManager),
          m_Computer(computer),
          m_Pin(pin),
          m_CancelToken(std::move(cancelToken))
    {
    }

signals:
    void pairingCompleted(NvComputer* computer, QString error);

private:
    void run()
    {
        struct FinishGuard {
            std::shared_ptr<NvHttpCancelToken> token;
            ~FinishGuard() {
                if (token) {
                    token->markFinished();
                }
            }
        } finishGuard{m_CancelToken};

        if (m_CancelToken && m_CancelToken->isCancelled()) {
            return;
        }

        NvPairingManager pairingManager(m_Computer);
        pairingManager.setCancelToken(m_CancelToken);

        QString appVersion;
        QSslCertificate serverCert;
        {
            QReadLocker readLock(&m_Computer->lock);
            appVersion = m_Computer->appVersion;
            serverCert = m_Computer->serverCert;
        }

        try {
           NvPairingManager::PairState result = pairingManager.pair(appVersion, m_Pin, serverCert);
           if (m_CancelToken && m_CancelToken->isCancelled()) {
               return;
           }
           switch (result)
           {
           case NvPairingManager::PairState::PIN_WRONG:
               emit pairingCompleted(m_Computer, tr("The PIN from the PC didn't match. Please try again."));
               break;
           case NvPairingManager::PairState::FAILED:
           {
               int currentGameId = 0;
               {
                   QReadLocker readLock(&m_Computer->lock);
                   currentGameId = m_Computer->currentGameId;
               }
               if (currentGameId != 0) {
                   emit pairingCompleted(m_Computer, tr("You cannot pair while a previous session is still running on the host PC. Quit any running games or reboot the host PC, then try pairing again."));
               }
               else {
                   emit pairingCompleted(m_Computer, tr("Pairing failed. Please try again."));
               }
               break;
           }
           case NvPairingManager::PairState::ALREADY_IN_PROGRESS:
               emit pairingCompleted(m_Computer, tr("Another pairing attempt is already in progress."));
               break;
           case NvPairingManager::PairState::PAIRED:
               {
                   QWriteLocker writeLock(&m_Computer->lock);
                   m_Computer->serverCert = serverCert;
               }
               // Persist the newly pinned server certificate for this host
               m_ComputerManager->saveHost(m_Computer);

               emit pairingCompleted(m_Computer, nullptr);
               break;
           }
        } catch (const GfeHttpResponseException& e) {
            if (m_CancelToken && m_CancelToken->isCancelled()) {
                return;
            }
            emit pairingCompleted(m_Computer, tr("GeForce Experience returned error: %1").arg(e.toQString()));
        } catch (const QtNetworkReplyException& e) {
            if (m_CancelToken && m_CancelToken->isCancelled()) {
                return;
            }
            emit pairingCompleted(m_Computer, e.toQString());
        }
    }

    ComputerManager* m_ComputerManager;
    NvComputer* m_Computer;
    QString m_Pin;
    std::shared_ptr<NvHttpCancelToken> m_CancelToken;
};

void ComputerManager::pairHost(NvComputer* computer, QString pin)
{
    std::shared_ptr<NvHttpCancelToken> previousCancel;
    auto cancelToken = std::make_shared<NvHttpCancelToken>();
    quint64 pairingId = 0;

    {
        QMutexLocker locker(&m_PairingMutex);
        for (auto it = m_InFlightPairingCancels.begin(); it != m_InFlightPairingCancels.end(); ) {
            if (!it->second || it->second->isFinished()) {
                it = m_InFlightPairingCancels.erase(it);
            } else {
                ++it;
            }
        }
        previousCancel = m_ActivePairingCancel;
        m_ActivePairingCancel = cancelToken;
        pairingId = ++m_NextPairingId;
        m_ActivePairingId = pairingId;
        m_InFlightPairingCancels.append(qMakePair(computer, cancelToken));
    }

    if (previousCancel) {
        previousCancel->cancel();
    }

    // Punt to a worker thread to avoid stalling the
    // UI while waiting for pairing to complete
    PendingPairingTask* pairing = new PendingPairingTask(this, computer, pin, cancelToken);
    connect(pairing, &PendingPairingTask::pairingCompleted,
            this, [this, pairingId, cancelToken](NvComputer* completedComputer, QString error) {
        {
            QMutexLocker locker(&m_PairingMutex);
            if (cancelToken->isCancelled() || m_ActivePairingId != pairingId) {
                return;
            }
            m_ActivePairingCancel.reset();
            m_ActivePairingId = 0;
        }
        emit pairingCompleted(completedComputer, error);
    });
    QThreadPool::globalInstance()->start(pairing);
}

void ComputerManager::cancelPairing()
{
    std::shared_ptr<NvHttpCancelToken> activeCancel;
    {
        QMutexLocker locker(&m_PairingMutex);
        activeCancel = m_ActivePairingCancel;
        m_ActivePairingCancel.reset();
        m_ActivePairingId = 0;
    }

    if (activeCancel) {
        activeCancel->cancel();
    }
}

class PendingQuitTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingQuitTask(ComputerManager* computerManager, NvComputer* computer)
        : m_Computer(computer)
    {
        connect(this, &PendingQuitTask::quitAppFailed,
                computerManager, &ComputerManager::quitAppCompleted);
        // Queued to the manager's thread like the failure path. Completion must not depend on
        // polling: the CLI 'quit' stops polling as soon as it has found the host.
        connect(this, &PendingQuitTask::quitAppSucceeded,
                computerManager, [computerManager]() { emit computerManager->quitAppCompleted(QVariant()); });
    }

signals:
    void quitAppFailed(QString error);
    void quitAppSucceeded();

private:
    void run()
    {
        NvHTTP http(m_Computer);

        try {
            if (m_Computer->currentGameId != 0) {
                // Throws unless the host confirms that nothing is running any more
                http.quitApp();
            }
            {
                QWriteLocker lock(&m_Computer->lock);
                // Cleared here, so a later poll that sees no running app does not report it again
                m_Computer->pendingQuit = false;
                m_Computer->currentGameId = 0;
            }
            emit quitAppSucceeded();
        } catch (const GfeHttpResponseException& e) {
            {
                QWriteLocker lock(&m_Computer->lock);
                m_Computer->pendingQuit = false;
            }
            if (e.getStatusCode() == 599) {
                // 599 is a special code we make a custom message for
                emit quitAppFailed(tr("The running game wasn't started by this PC. "
                                      "You must quit the game on the host PC manually or use the device that originally started the game."));
            }
            else {
                emit quitAppFailed(e.toQString());
            }
        } catch (const QtNetworkReplyException& e) {
            {
                QWriteLocker lock(&m_Computer->lock);
                m_Computer->pendingQuit = false;
            }
            emit quitAppFailed(e.toQString());
        }
    }

    NvComputer* m_Computer;
};

void ComputerManager::quitRunningApp(NvComputer* computer)
{
    QWriteLocker lock(&computer->lock);
    computer->pendingQuit = true;

    PendingQuitTask* quit = new PendingQuitTask(this, computer);
    QThreadPool::globalInstance()->start(quit);
}

void ComputerManager::stopPollingAsync()
{
    QWriteLocker lock(&m_Lock);

    Q_ASSERT(m_PollingRef > 0);
    if (--m_PollingRef > 0) {
        return;
    }

    // Delete machines that haven't been resolved yet
    while (!m_PendingResolution.isEmpty()) {
        MdnsPendingComputer* computer = m_PendingResolution.first();
        computer->deleteLater();
        m_PendingResolution.removeFirst();
    }

    // Delete the browser and server to stop discovery and refresh polling
    delete m_MdnsBrowser;
    m_MdnsBrowser = nullptr;
    m_MdnsServer.reset();

    // Interrupt all threads, but don't wait for them to terminate
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }
}

void ComputerManager::addNewHostManually(QString address)
{
    QUrl url = QUrl::fromUserInput("moonlight://" + address);
    if (url.isValid() && !url.host().isEmpty() && url.scheme() == "moonlight") {
        // If there wasn't a port specified, use the default
        addNewHost(NvAddress(url.host(), url.port(DEFAULT_HTTP_PORT)), false);
    }
    else if (QHostAddress(address).protocol() == QAbstractSocket::IPv6Protocol) {
        // The user specified an IPv6 literal without URL escaping, so use the default port
        addNewHost(NvAddress(address, DEFAULT_HTTP_PORT), false);
    }
    else {
        emit computerAddCompleted(false, false);
    }
}

class PendingAddTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingAddTask(ComputerManager* computerManager, QString name, NvAddress address, NvAddress mdnsIpv6Address, bool mdns)
        : m_ComputerManager(computerManager),
          m_Name(name),
          m_Address(address),
          m_MdnsIpv6Address(mdnsIpv6Address),
          m_Mdns(mdns),
          m_AboutToQuit(false)
    {
        connect(this, &PendingAddTask::computerAddCompleted,
                computerManager, &ComputerManager::computerAddCompleted);
        connect(this, &PendingAddTask::computerStateChanged,
                computerManager, &ComputerManager::handleComputerStateChanged);
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                this, &PendingAddTask::handleAboutToQuit);
    }

signals:
    void computerAddCompleted(QVariant success, QVariant detectedPortBlocking);

    void computerStateChanged(NvComputer* computer);

private:
    void handleAboutToQuit()
    {
        m_AboutToQuit = true;
    }

    QString fetchServerInfo(NvHTTP& http)
    {
        QString serverInfo;

        // Do nothing if we're quitting
        if (m_AboutToQuit) {
            return QString();
        }

        try {
            // There's a race condition between GameStream servers reporting presence over
            // mDNS and the HTTPS server being ready to respond to our queries. To work
            // around this issue, we will issue the request again after a few seconds if
            // we see a ServiceUnavailableError error.
            try {
                serverInfo = http.getServerInfo(NvHTTP::NVLL_VERBOSE);
            } catch (const QtNetworkReplyException& e) {
                if (e.getError() == QNetworkReply::ServiceUnavailableError) {
                    qWarning() << "Retrying request in 5 seconds after ServiceUnavailableError";
                    QThread::sleep(5);
                    serverInfo = http.getServerInfo(NvHTTP::NVLL_VERBOSE);
                    qInfo() << "Retry successful";
                }
                else {
                    // Rethrow other errors
                    throw e;
                }
            }
            return serverInfo;
        } catch (...) {
            if (!m_Mdns) {
                // No Internet port test is performed (LAN-only client)
                emit computerAddCompleted(false, false);
            }
            return QString();
        }
    }

    void run()
    {
        const bool primaryPermitted = LanPolicy::isPermittedConnectionTarget(QHostAddress(m_Address.address()));
        const bool v6Permitted = !m_MdnsIpv6Address.isNull() &&
                LanPolicy::isPermittedConnectionTarget(QHostAddress(m_MdnsIpv6Address.address()));
        if (!primaryPermitted && !v6Permitted) {
            if (!m_Mdns) {
                emit computerAddCompleted(false, false);
            }
            return;
        }

        // Use the placeholder UID for the initial poll, then we'll switch to the real one if it's not GFE
        NvHTTP http(primaryPermitted ? m_Address : m_MdnsIpv6Address, 0, QSslCertificate(), false);

        if (m_Mdns) {
            if (m_MdnsIpv6Address.isNull()) {
                qInfo() << "Processing new PC" << m_Name << "from mDNS with local address" << m_Address.toString();
            }
            else {
                qInfo() << "Processing new PC" << m_Name << "from mDNS with local address" << m_Address.toString()
                        << "and IPv6 address" << m_MdnsIpv6Address.toString();
            }
        }
        else {
            qInfo() << "Processing new PC at" << m_Address.toString() << "from user";
        }

        // Perform initial serverinfo fetch over HTTP since we don't know which cert to use
        QString serverInfo = fetchServerInfo(http);
        if (serverInfo.isEmpty() && primaryPermitted && v6Permitted) {
            // Retry using the LAN IPv6 address if the primary address fails
            http.setAddress(m_MdnsIpv6Address);
            serverInfo = fetchServerInfo(http);
        }
        if (serverInfo.isEmpty()) {
            return;
        }

        // Create initial newComputer using HTTP serverinfo with no pinned cert
        NvComputer* newComputer = new NvComputer(http, serverInfo);
        if (!NvComputer::isValidUuid(newComputer->uuid)) {
            qWarning() << "Rejecting host with invalid UUID";
            delete newComputer;
            if (!m_Mdns) {
                emit computerAddCompleted(false, false);
            }
            return;
        }
        http.setTrueUid(!newComputer->isNvidiaServerSoftware);

        // Check if we have a record of this host UUID to pull the pinned cert
        NvComputer* existingComputer;
        QSslCertificate existingCert;
        uint16_t existingHttpsPort = 0;
        {
            QReadLocker lock(&m_ComputerManager->m_Lock);
            existingComputer = m_ComputerManager->m_KnownHosts.value(newComputer->uuid);
            if (existingComputer != nullptr) {
                QReadLocker computerLock(&existingComputer->lock);
                existingCert = existingComputer->serverCert;
                if (!existingCert.isNull()) {
                    existingHttpsPort = existingComputer->activeHttpsPort ?
                                existingComputer->activeHttpsPort :
                                (http.httpsPort() ? http.httpsPort() : DEFAULT_HTTPS_PORT);
                }
            }
        }

        // Fetch serverinfo again over HTTPS with the pinned cert (unless the existing cert is a
        // legacy non-CNSA-2.0 pin and the matching host already reports PairStatus=0 over TLS 1.3).
        if (existingComputer != nullptr && !existingCert.isNull() &&
                !CertPinning::isCnsa2CompliantCert(existingCert) &&
                newComputer->pairState == NvComputer::PS_NOT_PAIRED) {
            QWriteLocker lock(&existingComputer->lock);
            existingComputer->serverCert = QSslCertificate();
            existingComputer->pairState = NvComputer::PS_NOT_PAIRED;
            existingCert = QSslCertificate();
        }
        if (existingComputer != nullptr && !existingCert.isNull()) {
            http.setServerCert(existingCert);
            http.setHttpsPort(existingHttpsPort);
            serverInfo = fetchServerInfo(http);
            if (serverInfo.isEmpty()) {
                delete newComputer;
                return;
            }

            // Update the polled computer with the HTTPS information
            NvComputer httpsComputer(http, serverInfo);
            if (!NvComputer::isValidUuid(httpsComputer.uuid) ||
                    newComputer->uuid != httpsComputer.uuid) {
                delete newComputer;
                if (!m_Mdns) {
                    emit computerAddCompleted(false, false);
                }
                return;
            }
            newComputer->update(httpsComputer);
        }

        // Update addresses depending on the context
        if (m_Mdns) {
            // Only update local address if we actually reached the PC via this address.
            // If we reached it via the IPv6 address after the local address failed,
            // don't store the non-working local address.
            if (http.address() == m_Address && primaryPermitted) {
                newComputer->localAddress = m_Address;
            }

            if (v6Permitted) {
                Q_ASSERT(QHostAddress(m_MdnsIpv6Address.address()).protocol() == QAbstractSocket::IPv6Protocol);
                newComputer->ipv6Address = m_MdnsIpv6Address;
            }
        }
        else if (primaryPermitted) {
            newComputer->manualAddress = m_Address;
        }

        {
            // Check if this PC already exists using opportunistic read lock
            m_ComputerManager->m_Lock.lockForRead();
            NvComputer* existingComputer = m_ComputerManager->m_KnownHosts.value(newComputer->uuid);

            // If it doesn't already exist, convert to a write lock in preparation for updating.
            //
            // NB: ComputerManager's lock protects the host map itself, not the elements inside.
            // Those are protected by their individual locks. Since we only mutate the map itself
            // when the PC doesn't exist, we need the lock in write-mode for that case only.
            if (existingComputer == nullptr) {
                m_ComputerManager->m_Lock.unlock();
                m_ComputerManager->m_Lock.lockForWrite();

                // Since we had to unlock to lock for write, someone could have raced and added
                // this PC before us. We have to check again whether it already exists.
                existingComputer = m_ComputerManager->m_KnownHosts.value(newComputer->uuid);
            }

            if (existingComputer != nullptr) {
                // Fold it into the existing PC
                bool changed = existingComputer->update(*newComputer);
                delete newComputer;

                // Drop the lock before notifying
                m_ComputerManager->m_Lock.unlock();

                // For non-mDNS clients, let them know it succeeded
                if (!m_Mdns) {
                    emit computerAddCompleted(true, false);
                }

                // Tell our client if something changed
                if (changed) {
                    qInfo() << existingComputer->name << "is now at" << existingComputer->activeAddress.toString();
                    emit computerStateChanged(existingComputer);
                }
            }
            else {
                // Store this in our active sets
                m_ComputerManager->m_KnownHosts[newComputer->uuid] = newComputer;

                // Start polling if enabled (write lock required)
                m_ComputerManager->startPollingComputer(newComputer);

                // Drop the lock before notifying
                m_ComputerManager->m_Lock.unlock();

                // For non-mDNS clients, let them know it succeeded
                if (!m_Mdns) {
                    emit computerAddCompleted(true, false);
                }

                // Tell our client about this new PC
                emit computerStateChanged(newComputer);
            }
        }
    }

    ComputerManager* m_ComputerManager;
    QString m_Name;
    NvAddress m_Address;
    NvAddress m_MdnsIpv6Address;
    bool m_Mdns;
    bool m_AboutToQuit;
};

void ComputerManager::addNewHost(NvAddress address, bool mdns, QString name, NvAddress mdnsIpv6Address)
{
    // Punt to a worker thread to avoid stalling the
    // UI while waiting for serverinfo query to complete
    PendingAddTask* addTask = new PendingAddTask(this, name, address, mdnsIpv6Address, mdns);
    QThreadPool::globalInstance()->start(addTask);
}

QString ComputerManager::generatePinString()
{
    return QString::asprintf("%04u", QRandomGenerator::system()->bounded(10000));
}

#include "computermanager.moc"
