#include "lossless_client.h"

#include "backend/certpinning.h"
#include "backend/lanpolicy.h"

#include <QAbstractSocket>
#include <QDateTime>
#include <QHostAddress>
#include <QMetaObject>
#include <QMutexLocker>
#include <QNetworkProxy>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cstring>

namespace {

bool equalsIgnoreCase(const QByteArray& a, const char* b)
{
    return QByteArray(a).toLower() == QByteArray(b).toLower();
}

std::uint64_t maxPlausiblePayloadBytes(std::uint32_t width, std::uint32_t height)
{
    const std::uint64_t tilesX = (static_cast<std::uint64_t>(width) + sds::lossless::TILE_SIZE - 1u) / sds::lossless::TILE_SIZE;
    const std::uint64_t tilesY = (static_cast<std::uint64_t>(height) + sds::lossless::TILE_SIZE - 1u) / sds::lossless::TILE_SIZE;
    const std::uint64_t numTiles = tilesX * tilesY;
    const std::uint64_t skipBytes = (numTiles + 7u) / 8u;
    const std::uint64_t copyRectBytes = sds::lossless::MAX_COPY_RECTS * 16u;
    // Allow minor slack beyond worst-case raw tiles + per-tile 8B header
    return copyRectBytes + skipBytes + numTiles * (8u + sds::lossless::MAX_TILE_PAYLOAD) + 4096u;
}

} // namespace

class SdsLosslessWorker : public QObject
{
    Q_OBJECT
public:
    SdsLosslessWorker(SdsLosslessClient* owner, SdsLosslessClient::Config cfg)
        : m_Owner(owner)
        , m_Cfg(std::move(cfg))
    {
    }

    ~SdsLosslessWorker() override
    {
        cleanupSocket();
    }

    void signalStop()
    {
        m_Stopped.store(true, std::memory_order_release);
    }

public slots:
    void startWorker()
    {
        if (m_Stopped.load(std::memory_order_acquire)) {
            return;
        }
        m_RetryTimer = new QTimer(this);
        m_RetryTimer->setSingleShot(true);
        connect(m_RetryTimer, &QTimer::timeout, this, &SdsLosslessWorker::connectOnce);

        m_HandshakeTimer = new QTimer(this);
        m_HandshakeTimer->setSingleShot(true);
        connect(m_HandshakeTimer, &QTimer::timeout, this, [this]() {
            if (!m_Stopped.load(std::memory_order_acquire) && m_Socket && !m_Upgraded) {
                abortAndReconnect(QStringLiteral("Lossless TLS/HTTP upgrade timed out"));
            }
        });

        QHostAddress addr;
        if (!addr.setAddress(m_Cfg.host) || !LanPolicy::isPermittedConnectionTarget(addr)) {
            m_Owner->setPinFailure(QStringLiteral("Refused non-LAN / non-literal host: %1").arg(m_Cfg.host));
            return;
        }
        if (m_Cfg.serverCert.isNull() || m_Cfg.clientCert.isNull() || m_Cfg.clientKey.isNull() || m_Cfg.httpsPort == 0) {
            m_Owner->setPinFailure(QStringLiteral("Missing paired TLS certificates or port for lossless stream"));
            return;
        }

        m_RetryDelayMs = std::max(25, m_Cfg.retryBaseMs);
        connectOnce();
    }

    void stopWorker()
    {
        m_Stopped.store(true, std::memory_order_release);
        if (m_RetryTimer) {
            m_RetryTimer->stop();
        }
        if (m_HandshakeTimer) {
            m_HandshakeTimer->stop();
        }
        cleanupSocket();
    }

    void sendControlSlot(quint8 msgType, quint32 arg)
    {
        if (msgType == static_cast<quint8>(sds::lossless::control_msg_e::set_hash_algo) &&
            arg <= static_cast<quint32>(sds::lossless::hash_algo_e::blake3)) {
            m_Cfg.hashAlgo = static_cast<sds::lossless::hash_algo_e>(arg);
        }
        if (!m_Socket || !m_Upgraded || m_Socket->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        std::uint8_t buf[sds::lossless::CONTROL_MSG_SIZE] {};
        sds::lossless::serialize_control_msg(
            static_cast<sds::lossless::control_msg_e>(msgType),
            arg,
            buf
        );
        m_Socket->write(reinterpret_cast<const char*>(buf), sizeof(buf));
        m_Socket->flush();
    }

    void resumeReading()
    {
        if (m_Stopped.load(std::memory_order_acquire) || !m_ReadPaused) {
            return;
        }
        if (m_HasPendingPacket) {
            if (!m_Owner->tryPushFrame(std::move(m_PendingPacket))) {
                return;
            }
            m_HasPendingPacket = false;
            m_PendingPacket = {};
        }
        m_ReadPaused = false;
        drainSocket();
    }

private slots:
    void connectOnce()
    {
        if (m_Stopped.load(std::memory_order_acquire)) {
            return;
        }
        cleanupSocket();

        m_Upgraded = false;
        m_ReadPaused = false;
        m_RxBuffer.clear();
        m_RxConsumed = 0;
        resetRxStateMachine();

        m_Socket = new QSslSocket(this);
        m_Socket->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        m_Socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        m_Socket->setReadBufferSize(4 * 1024 * 1024);

        QSslConfiguration sslCfg = CertPinning::restrictToPinned(QSslConfiguration::defaultConfiguration(), m_Cfg.serverCert);
        sslCfg.setLocalCertificate(m_Cfg.clientCert);
        sslCfg.setPrivateKey(m_Cfg.clientKey);
        sslCfg.setPeerVerifyMode(QSslSocket::VerifyPeer);
        m_Socket->setSslConfiguration(sslCfg);

        connect(m_Socket, QOverload<const QList<QSslError>&>::of(&QSslSocket::sslErrors), this, [this](const QList<QSslError>& errors) {
            if (!m_Socket) {
                return;
            }
            if (CertPinning::errorsConcernOnlyPinned(m_Cfg.serverCert, errors) ||
                CertPinning::matchesPinned(m_Cfg.serverCert, m_Socket->peerCertificate())) {
                m_Socket->ignoreSslErrors(errors);
            } else {
                m_Owner->setPinFailure(QStringLiteral("TLS certificate pin mismatch"));
                m_Socket->abort();
            }
        });

        connect(m_Socket, &QSslSocket::encrypted, this, [this]() {
            if (!m_Socket || m_Stopped.load(std::memory_order_acquire)) {
                return;
            }
            if (!CertPinning::matchesPinned(m_Cfg.serverCert, m_Socket->peerCertificate())) {
                m_Owner->setPinFailure(QStringLiteral("Peer certificate does not match pinned host certificate"));
                m_Socket->abort();
                return;
            }
            m_RetryDelayMs = std::max(25, m_Cfg.retryBaseMs);
            const QString hostHeader = (m_Cfg.host.contains(':') && !m_Cfg.host.startsWith('['))
                ? (QStringLiteral("[") + m_Cfg.host + QStringLiteral("]"))
                : m_Cfg.host;
            const QByteArray req =
                "GET /sds/v1/lossless-stream HTTP/1.1\r\n"
                "Host: " + hostHeader.toUtf8() + ":" + QByteArray::number(m_Cfg.httpsPort) + "\r\n"
                "Upgrade: sds-lossless-v1\r\n"
                "Connection: Upgrade\r\n"
                "\r\n";
            m_Socket->write(req);
            m_Socket->flush();
        });

        connect(m_Socket, &QSslSocket::readyRead, this, &SdsLosslessWorker::drainSocket);
        connect(m_Socket, &QSslSocket::disconnected, this, &SdsLosslessWorker::handleSocketClosed);
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
        connect(m_Socket, &QAbstractSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
            handleSocketClosed();
        });
#else
        connect(m_Socket, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error), this, [this](QAbstractSocket::SocketError) {
            handleSocketClosed();
        });
#endif

        if (m_HandshakeTimer) {
            m_HandshakeTimer->start(7000);
        }
        m_Socket->connectToHostEncrypted(m_Cfg.host, m_Cfg.httpsPort);
    }

    void handleSocketClosed()
    {
        if (m_HandshakeTimer) {
            m_HandshakeTimer->stop();
        }
        if (m_Socket && m_Socket->error() != QAbstractSocket::UnknownSocketError) {
            QMutexLocker lk(&m_Owner->m_StateMutex);
            m_Owner->m_LastError = m_Socket->errorString();
        }
        m_Owner->setConnectedState(false);
        cleanupSocket();
        scheduleReconnect();
    }

    void drainSocket()
    {
        if (!m_Socket || m_Stopped.load(std::memory_order_acquire) || m_ReadPaused) {
            return;
        }

        if (!m_Upgraded) {
            if (m_Socket->bytesAvailable() > 0) {
                if (m_RxBuffer.size() + m_Socket->bytesAvailable() > 65536) {
                    abortAndReconnect(QStringLiteral("Oversized HTTP upgrade response"));
                    return;
                }
                m_RxBuffer.append(m_Socket->readAll());
            }

            const int headerEnd = m_RxBuffer.indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                if (m_RxBuffer.size() > 8192) {
                    abortAndReconnect(QStringLiteral("Oversized HTTP upgrade response"));
                }
                return;
            }

            const QByteArray head = m_RxBuffer.left(headerEnd);
            m_RxBuffer.remove(0, headerEnd + 4);
            m_RxConsumed = 0;

            const QList<QByteArray> lines = head.split('\n');
            if (lines.isEmpty()) {
                abortAndReconnect(QStringLiteral("Empty HTTP upgrade response"));
                return;
            }
            const QByteArray statusLine = lines.first().trimmed();
            if (statusLine != "HTTP/1.1 101" && !statusLine.startsWith("HTTP/1.1 101 ")) {
                abortAndReconnect(QStringLiteral("Unexpected upgrade status: %1").arg(QString::fromLatin1(statusLine)));
                return;
            }

            bool hasUpgradeHeader = false;
            bool hasConnectionUpgrade = false;
            for (int i = 1; i < lines.size(); ++i) {
                const QByteArray line = lines[i].trimmed();
                const int colon = line.indexOf(':');
                if (colon <= 0) {
                    continue;
                }
                const QByteArray name = line.left(colon).trimmed();
                const QByteArray val = line.mid(colon + 1).trimmed();
                if (equalsIgnoreCase(name, "Upgrade") && equalsIgnoreCase(val, "sds-lossless-v1")) {
                    hasUpgradeHeader = true;
                } else if (equalsIgnoreCase(name, "Connection")) {
                    const QList<QByteArray> parts = val.split(',');
                    for (const QByteArray& part : parts) {
                        if (equalsIgnoreCase(part.trimmed(), "upgrade")) {
                            hasConnectionUpgrade = true;
                            break;
                        }
                    }
                }
            }
            if (!hasUpgradeHeader || !hasConnectionUpgrade) {
                abortAndReconnect(QStringLiteral("Missing Upgrade/Connection headers on 101 response"));
                return;
            }

            if (m_HandshakeTimer) {
                m_HandshakeTimer->stop();
            }
            m_Upgraded = true;
            m_Owner->setConnectedState(true);

            // Enable end-to-end ACK pacing, sync hash mode, cursor mode & trigger immediate clean keyframe
            sendControlSlot(static_cast<quint8>(sds::lossless::control_msg_e::ack_frame), 0);
            if (m_Cfg.hashAlgo != sds::lossless::hash_algo_e::crc32c) {
                sendControlSlot(static_cast<quint8>(sds::lossless::control_msg_e::set_hash_algo),
                                static_cast<quint32>(m_Cfg.hashAlgo));
            }
            if (m_Cfg.clientCursor) {
                sendControlSlot(static_cast<quint8>(sds::lossless::control_msg_e::set_cursor_mode), 1);
            }
            sendControlSlot(static_cast<quint8>(sds::lossless::control_msg_e::request_keyframe), 0);
        }

        while (!m_Stopped.load(std::memory_order_acquire) && !m_ReadPaused) {
            if (m_RxStage == RxStage::ReadHeader) {
                if (m_HeaderFill < m_HeaderTarget) {
                    const qint64 got = readNextBytes(
                        reinterpret_cast<char*>(m_HeaderBuf.data() + m_HeaderFill),
                        m_HeaderTarget - m_HeaderFill);
                    if (got <= 0) {
                        break;
                    }
                    m_HeaderFill += static_cast<std::size_t>(got);
                    if (m_HeaderFill < m_HeaderTarget) {
                        continue;
                    }
                }

                if (m_HeaderTarget == 4u) {
                    if (std::memcmp(m_HeaderBuf.data(), sds::lossless::SDLL_MAGIC.data(), 4) == 0) {
                        m_HeaderKind = PacketKind::Frame;
                        m_HeaderTarget = sds::lossless::HEADER_SIZE;
                        continue;
                    }
                    if (std::memcmp(m_HeaderBuf.data(), sds::lossless::SDCU_MAGIC.data(), 4) == 0) {
                        m_HeaderKind = PacketKind::Cursor;
                        m_HeaderTarget = sds::lossless::CURSOR_HEADER_SIZE;
                        continue;
                    }
                    abortAndReconnect(QStringLiteral("Corrupt SDLL/SDCU header"));
                    return;
                }

                if (m_HeaderKind == PacketKind::Cursor) {
                    sds::lossless::cursor_packet_t curMeta {};
                    std::uint32_t shapeLen = 0;
                    if (!sds::lossless::parse_cursor_header(
                            m_HeaderBuf.data(), sds::lossless::CURSOR_HEADER_SIZE, curMeta, shapeLen)) {
                        abortAndReconnect(QStringLiteral("Corrupt SDCU cursor header"));
                        return;
                    }
                    m_HeaderFill = 0;
                    m_HeaderTarget = 4u;
                    if (shapeLen == 0u) {
                        m_Owner->pushCursorUpdate(std::move(curMeta));
                        continue;
                    }
                    m_CurCursor = std::move(curMeta);
                    m_CursorBuf.resize(shapeLen);
                    m_PayloadFill = 0;
                    m_PayloadTarget = shapeLen;
                    m_RxStage = RxStage::ReadCursorPayload;
                } else {
                    sds::lossless::frame_header_t hdr {};
                    if (!sds::lossless::parse_frame_header(m_HeaderBuf.data(), sds::lossless::HEADER_SIZE, hdr)) {
                        abortAndReconnect(QStringLiteral("Corrupt SDLL frame header"));
                        return;
                    }

                    const std::uint64_t maxPayload = std::min<std::uint64_t>(
                        maxPlausiblePayloadBytes(hdr.width, hdr.height),
                        sds::lossless::MAX_PAYLOAD_BYTES);
                    if (hdr.payload_len > maxPayload) {
                        abortAndReconnect(QStringLiteral("Implausible SDLL payload length"));
                        return;
                    }

                    const std::size_t totalPacketSize = sds::lossless::HEADER_SIZE + static_cast<std::size_t>(hdr.payload_len);
                    m_CurHdr = hdr;
                    m_PayloadBuf = QByteArray(static_cast<int>(totalPacketSize), Qt::Uninitialized);
                    std::memcpy(m_PayloadBuf.data(), m_HeaderBuf.data(), sds::lossless::HEADER_SIZE);
                    m_PayloadFill = sds::lossless::HEADER_SIZE;
                    m_PayloadTarget = totalPacketSize;
                    m_HeaderFill = 0;
                    m_HeaderTarget = 4u;
                    m_RxStage = RxStage::ReadPayload;
                }
            }

            if (m_RxStage == RxStage::ReadCursorPayload) {
                while (m_PayloadFill < m_PayloadTarget) {
                    const qint64 got = readNextBytes(
                        reinterpret_cast<char*>(m_CursorBuf.data() + m_PayloadFill),
                        m_PayloadTarget - m_PayloadFill);
                    if (got <= 0) {
                        break;
                    }
                    m_PayloadFill += static_cast<std::size_t>(got);
                }
                if (m_PayloadFill < m_PayloadTarget) {
                    break;
                }
                m_CurCursor.bgra = std::move(m_CursorBuf);
                m_CursorBuf.clear();
                m_PayloadFill = 0;
                m_PayloadTarget = 0;
                m_RxStage = RxStage::ReadHeader;
                m_Owner->pushCursorUpdate(std::move(m_CurCursor));
                m_CurCursor = {};
                continue;
            }

            if (m_RxStage == RxStage::ReadPayload) {
                while (m_PayloadFill < m_PayloadTarget) {
                    const qint64 got = readNextBytes(
                        m_PayloadBuf.data() + m_PayloadFill,
                        m_PayloadTarget - m_PayloadFill);
                    if (got <= 0) {
                        break;
                    }
                    m_PayloadFill += static_cast<std::size_t>(got);
                }
                if (m_PayloadFill < m_PayloadTarget) {
                    break;
                }

                SdsLosslessClient::FramePacket pkt;
                pkt.header = m_CurHdr;
                pkt.bytes = std::move(m_PayloadBuf);
                pkt.receivedUs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch()) * 1000ull;

                m_PayloadBuf.clear();
                m_PayloadFill = 0;
                m_PayloadTarget = 0;
                m_RxStage = RxStage::ReadHeader;

                if (!m_Owner->tryPushFrame(std::move(pkt))) {
                    // Queue is full: hold this completed packet and pause reading for TCP backpressure.
                    m_PendingPacket = std::move(pkt);
                    m_HasPendingPacket = true;
                    m_ReadPaused = true;
                    return;
                }
            }
        }
    }

private:
    enum class RxStage {
        ReadHeader,
        ReadPayload,
        ReadCursorPayload,
    };

    enum class PacketKind {
        Frame,
        Cursor,
    };

    void resetRxStateMachine()
    {
        m_RxStage = RxStage::ReadHeader;
        m_HeaderKind = PacketKind::Frame;
        m_HeaderFill = 0;
        m_HeaderTarget = 4u;
        m_PayloadBuf.clear();
        m_CursorBuf.clear();
        m_PayloadFill = 0;
        m_PayloadTarget = 0;
        m_HasPendingPacket = false;
        m_PendingPacket = {};
        m_CurHdr = {};
        m_CurCursor = {};
    }

    qint64 readNextBytes(char* dst, std::size_t maxBytes)
    {
        if (maxBytes == 0) {
            return 0;
        }
        if (m_RxConsumed < static_cast<std::size_t>(m_RxBuffer.size())) {
            const std::size_t avail = static_cast<std::size_t>(m_RxBuffer.size()) - m_RxConsumed;
            const std::size_t take = std::min(avail, maxBytes);
            std::memcpy(dst, m_RxBuffer.constData() + m_RxConsumed, take);
            m_RxConsumed += take;
            if (m_RxConsumed >= static_cast<std::size_t>(m_RxBuffer.size())) {
                m_RxBuffer.clear();
                m_RxConsumed = 0;
            }
            return static_cast<qint64>(take);
        }
        if (!m_Socket || m_Socket->bytesAvailable() <= 0) {
            return 0;
        }
        return m_Socket->read(dst, static_cast<qint64>(maxBytes));
    }

    void cleanupSocket()
    {
        if (m_HandshakeTimer) {
            m_HandshakeTimer->stop();
        }
        if (m_Socket) {
            m_Socket->disconnect(this);
            m_Socket->abort();
            m_Socket->deleteLater();
            m_Socket = nullptr;
        }
        m_Upgraded = false;
        m_ReadPaused = false;
        m_RxBuffer.clear();
        m_RxConsumed = 0;
        resetRxStateMachine();
    }

    void abortAndReconnect(const QString& reason)
    {
        {
            QMutexLocker lk(&m_Owner->m_StateMutex);
            m_Owner->m_LastError = reason;
        }
        m_Owner->setConnectedState(false);
        cleanupSocket();
        scheduleReconnect();
    }

    void scheduleReconnect()
    {
        if (m_Stopped.load(std::memory_order_acquire) || m_Owner->hadPinFailure()) {
            return;
        }
        if (m_RetryTimer && !m_RetryTimer->isActive()) {
            m_RetryTimer->start(m_RetryDelayMs);
            m_RetryDelayMs = std::min(m_Cfg.retryMaxMs, std::max(50, m_RetryDelayMs * 2));
        }
    }

    SdsLosslessClient* m_Owner = nullptr;
    SdsLosslessClient::Config m_Cfg;
    QSslSocket* m_Socket = nullptr;
    QTimer* m_RetryTimer = nullptr;
    QTimer* m_HandshakeTimer = nullptr;
    QByteArray m_RxBuffer;
    std::size_t m_RxConsumed = 0;
    RxStage m_RxStage = RxStage::ReadHeader;
    PacketKind m_HeaderKind = PacketKind::Frame;
    std::array<std::uint8_t, sds::lossless::HEADER_SIZE> m_HeaderBuf {};
    std::size_t m_HeaderFill = 0;
    std::size_t m_HeaderTarget = 4u;
    sds::lossless::frame_header_t m_CurHdr {};
    sds::lossless::cursor_packet_t m_CurCursor {};
    std::vector<std::uint8_t> m_CursorBuf;
    QByteArray m_PayloadBuf;
    std::size_t m_PayloadFill = 0;
    std::size_t m_PayloadTarget = 0;
    bool m_HasPendingPacket = false;
    SdsLosslessClient::FramePacket m_PendingPacket;
    std::atomic_bool m_Stopped {false};
    bool m_Upgraded = false;
    bool m_ReadPaused = false;
    int m_RetryDelayMs = 50;
};

SdsLosslessClient::SdsLosslessClient(const Config& config,
                                     std::function<void()> onFrameReady,
                                     std::function<void()> onCursorReady)
    : m_OnFrameReady(std::move(onFrameReady))
    , m_OnCursorReady(std::move(onCursorReady))
{
    m_Worker = new SdsLosslessWorker(this, config);
    m_Worker->moveToThread(&m_Thread);
    QObject::connect(&m_Thread, &QThread::finished, m_Worker, &QObject::deleteLater);
}

SdsLosslessClient::~SdsLosslessClient()
{
    stop();
}

void SdsLosslessClient::start()
{
    {
        QMutexLocker lk(&m_StateMutex);
        if (m_Started || m_Stopped) {
            return;
        }
        m_Started = true;
    }
    m_Thread.start();
    QMetaObject::invokeMethod(m_Worker, "startWorker", Qt::QueuedConnection);
}

void SdsLosslessClient::wakeWaiters()
{
    QMutexLocker lk(&m_StateMutex);
    m_FrameCond.wakeAll();
}

void SdsLosslessClient::stop()
{
    {
        QMutexLocker lk(&m_StateMutex);
        if (m_Stopped) {
            return;
        }
        m_Stopped = true;
        m_Queue.clear();
        m_FrameCond.wakeAll();
    }
    if (m_Worker) {
        m_Worker->signalStop();
    }
    if (m_Thread.isRunning()) {
        if (m_Worker) {
            QMetaObject::invokeMethod(m_Worker, "stopWorker", Qt::BlockingQueuedConnection);
        }
        m_Thread.quit();
        m_Thread.wait();
    } else if (m_Worker) {
        delete m_Worker;
    }
    m_Worker = nullptr;
}

void SdsLosslessClient::requestKeyframe()
{
    sendControl(sds::lossless::control_msg_e::request_keyframe, 0);
}

void SdsLosslessClient::setHashAlgo(sds::lossless::hash_algo_e algo)
{
    sendControl(sds::lossless::control_msg_e::set_hash_algo, static_cast<std::uint32_t>(algo));
}

void SdsLosslessClient::ackFrame(std::uint32_t frameId)
{
    sendControl(sds::lossless::control_msg_e::ack_frame, frameId);
}

void SdsLosslessClient::sendControl(sds::lossless::control_msg_e msg, std::uint32_t arg)
{
    if (!m_Thread.isRunning() || !m_Worker) {
        return;
    }
    QMetaObject::invokeMethod(
        m_Worker,
        "sendControlSlot",
        Qt::QueuedConnection,
        Q_ARG(quint8, static_cast<quint8>(msg)),
        Q_ARG(quint32, arg)
    );
}

bool SdsLosslessClient::tryPushFrame(FramePacket&& packet)
{
    {
        QMutexLocker lk(&m_StateMutex);
        if (m_Stopped || m_Queue.size() >= kMaxQueuedFrames) {
            return false;
        }
        m_Queue.push_back(std::move(packet));
        m_FrameCond.wakeOne();
    }
    if (m_OnFrameReady) {
        m_OnFrameReady();
    }
    return true;
}

bool SdsLosslessClient::popFrame(FramePacket& out, int timeoutMs)
{
    bool shouldResume = false;
    {
        QMutexLocker lk(&m_StateMutex);
        if (m_Queue.empty() && timeoutMs > 0 && !m_Stopped) {
            m_FrameCond.wait(&m_StateMutex, timeoutMs);
        }
        if (m_Queue.empty()) {
            return false;
        }
        shouldResume = (m_Queue.size() >= kMaxQueuedFrames);
        out = std::move(m_Queue.front());
        m_Queue.pop_front();
    }
    if (shouldResume && m_Thread.isRunning() && m_Worker) {
        QMetaObject::invokeMethod(m_Worker, "resumeReading", Qt::QueuedConnection);
    }
    return true;
}

void SdsLosslessClient::pushCursorUpdate(sds::lossless::cursor_packet_t&& cursor)
{
    {
        QMutexLocker lk(&m_StateMutex);
        if (m_Stopped) {
            return;
        }
        m_PendingCursor = std::move(cursor);
        m_HasPendingCursor = true;
        m_CursorConnected = true;
    }
    if (m_OnCursorReady) {
        m_OnCursorReady();
    }
}

bool SdsLosslessClient::popLatestCursor(sds::lossless::cursor_packet_t& outCursor, bool& outConnected)
{
    QMutexLocker lk(&m_StateMutex);
    if (!m_HasPendingCursor) {
        return false;
    }
    outCursor = std::move(m_PendingCursor);
    m_PendingCursor = {};
    outConnected = m_CursorConnected;
    m_HasPendingCursor = false;
    return true;
}

std::size_t SdsLosslessClient::queuedFrameCount() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_Queue.size();
}

bool SdsLosslessClient::isConnected() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_Connected;
}

bool SdsLosslessClient::hadPinFailure() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_PinFailure;
}

QString SdsLosslessClient::lastError() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_LastError;
}

void SdsLosslessClient::setConnectedState(bool connected)
{
    bool notifyDisconnect = false;
    {
        QMutexLocker lk(&m_StateMutex);
        m_Connected = connected;
        if (!connected && m_CursorConnected) {
            m_CursorConnected = false;
            m_PendingCursor = {};
            m_HasPendingCursor = true;
            notifyDisconnect = true;
        }
    }
    if (notifyDisconnect && m_OnCursorReady) {
        m_OnCursorReady();
    }
}

void SdsLosslessClient::setPinFailure(const QString& reason)
{
    QMutexLocker lk(&m_StateMutex);
    m_PinFailure = true;
    m_LastError = reason;
    m_Connected = false;
}

#include "lossless_client.moc"
