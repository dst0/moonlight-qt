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
#include <chrono>
#include <cstring>
#include <new>
#include <vector>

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

constexpr qint64 kSocketReadBufferBytes = 4 * 1024 * 1024;

qint64 monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool validStreamDimension(int v)
{
    return v > 0 && v <= sds::lossless::MAX_FRAME_DIM;
}

bool isWithinBoundedDesktopResize(int width, int height, int expectedWidth, int expectedHeight)
{
    if (width < SdsLosslessClient::Config::kMinDesktopDim ||
        height < SdsLosslessClient::Config::kMinDesktopDim) {
        return false;
    }
    const int maxW = std::max(expectedWidth, SdsLosslessClient::Config::kMaxDesktopWidth);
    const int maxH = std::max(expectedHeight, SdsLosslessClient::Config::kMaxDesktopHeight);
    if (width > maxW || height > maxH) {
        return false;
    }
    const std::uint64_t maxPixels = std::max<std::uint64_t>(
        static_cast<std::uint64_t>(expectedWidth) * static_cast<std::uint64_t>(expectedHeight),
        static_cast<std::uint64_t>(SdsLosslessClient::Config::kMaxDesktopWidth) *
            static_cast<std::uint64_t>(SdsLosslessClient::Config::kMaxDesktopHeight));
    return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) <= maxPixels;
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
        if (!validStreamDimension(m_Cfg.expectedWidth) || !validStreamDimension(m_Cfg.expectedHeight)) {
            m_Owner->setPinFailure(QStringLiteral("Lossless stream size was not negotiated"));
            return;
        }
        m_ActiveWidth = m_Cfg.expectedWidth;
        m_ActiveHeight = m_Cfg.expectedHeight;
        // Every payload buffer is bounded by one frame of the active stream size.
        m_MaxPacketBytes = SdsLosslessClient::maxPacketBytes(m_ActiveWidth, m_ActiveHeight);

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

        m_ActiveWidth = m_Cfg.expectedWidth;
        m_ActiveHeight = m_Cfg.expectedHeight;
        m_MaxPacketBytes = SdsLosslessClient::maxPacketBytes(m_ActiveWidth, m_ActiveHeight);
        m_Upgraded = false;
        m_ReadPaused = false;
        resetRxStateMachine();

        m_Socket = new QSslSocket(this);
        m_Socket->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        m_Socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        m_Socket->setReadBufferSize(kSocketReadBufferBytes);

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
            const QSslConfiguration negotiatedCfg = m_Socket->sslConfiguration();
            if (!CertPinning::matchesPinned(m_Cfg.serverCert, negotiatedCfg.peerCertificate())) {
                m_Owner->setPinFailure(QStringLiteral("Peer certificate does not match pinned host certificate"));
                m_Socket->abort();
                return;
            }
            if (!CertPinning::meetsCnsa2TransportPolicy(negotiatedCfg)) {
                m_Owner->setPinFailure(QStringLiteral("Lossless TLS session violates CNSA 2.0 protocol/cipher policy"));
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
        // An allocation failure anywhere in the receive path must not escape this slot (Qt
        // would terminate the process); drop the connection instead.
        try {
            drainSocketUnguarded();
        } catch (const std::bad_alloc&) {
            m_PayloadBuf = QByteArray();
            m_CursorBuf = std::vector<std::uint8_t>();
            abortAndReconnect(QStringLiteral("Out of memory in the SDLL receive path"));
        }
    }

    void drainSocketUnguarded()
    {
        if (!m_Socket || m_Stopped.load(std::memory_order_acquire) || m_ReadPaused) {
            return;
        }

        if (!m_Upgraded) {
            // Consume only the HTTP response head. Stream bytes the host sends right after it
            // stay in the socket for the frame state machine below, whose buffers are bounded
            // by the negotiated stream size.
            const QByteArray peeked = m_Socket->peek(kMaxUpgradeHeadBytes + 4);
            const int headerEnd = peeked.indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                if (peeked.size() > kMaxUpgradeHeadBytes) {
                    abortAndReconnect(QStringLiteral("Oversized HTTP upgrade response"));
                }
                return;
            }
            if (m_Socket->read(headerEnd + 4).size() != headerEnd + 4) {
                abortAndReconnect(QStringLiteral("Truncated HTTP upgrade response"));
                return;
            }
            const QByteArray head = peeked.left(headerEnd);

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

        // QSslSocket::flush() in sendControlSlot() can emit readyRead and re-enter this
        // function; if that call tore the connection down or paused reading, stop here.
        while (m_Socket && !m_Stopped.load(std::memory_order_acquire) && !m_ReadPaused) {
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
                    if (!m_Cfg.clientCursor) {
                        // Cursor mode was never requested (relative mouse mode): host cursor
                        // data is skipped unread instead of reaching the OS cursor.
                        if (shapeLen > 0u) {
                            beginDiscard(shapeLen, DiscardReason::UnrequestedCursor);
                        }
                        continue;
                    }
                    if (shapeLen == 0u) {
                        m_Owner->pushCursorUpdate(std::move(curMeta));
                        continue;
                    }
                    // parse_cursor_header() bounds shapeLen to MAX_CURSOR_DIM^2 * 4 (256 KiB)
                    if (!allocateRxBuffer(m_CursorBuf, shapeLen)) {
                        beginDiscard(shapeLen, DiscardReason::OutOfMemoryCursor);
                        continue;
                    }
                    m_CurCursor = std::move(curMeta);
                    m_PayloadFill = 0;
                    m_PayloadTarget = shapeLen;
                    m_RxStage = RxStage::ReadCursorPayload;
                } else {
                    sds::lossless::frame_header_t hdr {};
                    if (!sds::lossless::parse_frame_header(m_HeaderBuf.data(), sds::lossless::HEADER_SIZE, hdr)) {
                        abortAndReconnect(QStringLiteral("Corrupt SDLL frame header"));
                        return;
                    }

                    // By default every frame must match the negotiated stream size; when bounded
                    // desktop resize is enabled, keyframes within bounded desktop dimensions update
                    // the active stream size (committed once the full payload is received) while
                    // transient mid-resize deltas are discarded cleanly.
                    const int frameW = static_cast<int>(hdr.width);
                    const int frameH = static_cast<int>(hdr.height);
                    std::uint64_t candidateMaxPacketBytes = m_MaxPacketBytes;
                    if (frameW != m_ActiveWidth || frameH != m_ActiveHeight) {
                        if (m_Cfg.allowBoundedDesktopResize &&
                            isWithinBoundedDesktopResize(frameW, frameH, m_Cfg.expectedWidth, m_Cfg.expectedHeight)) {
                            if ((hdr.flags & sds::lossless::FLAG_KEYFRAME) != 0) {
                                candidateMaxPacketBytes = SdsLosslessClient::maxPacketBytes(frameW, frameH);
                            } else {
                                const std::uint64_t maxTransitionPayload =
                                    SdsLosslessClient::maxPacketBytes(frameW, frameH) - sds::lossless::HEADER_SIZE;
                                if (hdr.payload_len > maxTransitionPayload) {
                                    abortAndReconnect(QStringLiteral("Implausible SDLL payload length"));
                                    return;
                                }
                                m_HeaderFill = 0;
                                m_HeaderTarget = 4u;
                                m_DiscardFrameId = static_cast<std::uint32_t>(hdr.frame_id);
                                beginDiscard(static_cast<std::size_t>(hdr.payload_len),
                                             DiscardReason::ResolutionTransitionDelta);
                                continue;
                            }
                        } else {
                            const int badWidth = frameW;
                            const int badHeight = frameH;
                            abortAndReconnect(QStringLiteral("SDLL frame size %1x%2 does not match the negotiated stream size %3x%4")
                                                  .arg(badWidth).arg(badHeight)
                                                  .arg(m_ActiveWidth).arg(m_ActiveHeight));
                            // Counted after lastError() describes it
                            m_Owner->noteSizeMismatch(badWidth, badHeight);
                            return;
                        }
                    }

                    // The payload bound follows the active (or validated resize-keyframe) stream size, not an unchecked header.
                    const std::uint64_t maxPayload = candidateMaxPacketBytes - sds::lossless::HEADER_SIZE;
                    if (hdr.payload_len > maxPayload) {
                        abortAndReconnect(QStringLiteral("Implausible SDLL payload length"));
                        return;
                    }

                    const std::size_t totalPacketSize = sds::lossless::HEADER_SIZE + static_cast<std::size_t>(hdr.payload_len);
                    m_CurHdr = hdr;
                    m_HeaderFill = 0;
                    m_HeaderTarget = 4u;
                    if (!allocateRxBuffer(m_PayloadBuf, totalPacketSize)) {
                        // Out of memory: drop this frame (skip its payload so the stream stays in
                        // sync) and ask the host for a keyframe instead of crashing.
                        m_DiscardFrameId = static_cast<std::uint32_t>(hdr.frame_id);
                        beginDiscard(static_cast<std::size_t>(hdr.payload_len), DiscardReason::OutOfMemoryFrame);
                        continue;
                    }
                    std::memcpy(m_PayloadBuf.data(), m_HeaderBuf.data(), sds::lossless::HEADER_SIZE);
                    m_PayloadFill = sds::lossless::HEADER_SIZE;
                    m_PayloadTarget = totalPacketSize;
                    m_RxStage = RxStage::ReadPayload;
                }
            }

            if (m_RxStage == RxStage::DiscardPayload) {
                char scratch[16 * 1024];
                while (m_PayloadFill < m_PayloadTarget) {
                    const qint64 got = readNextBytes(
                        scratch, std::min<std::size_t>(sizeof(scratch), m_PayloadTarget - m_PayloadFill));
                    if (got <= 0) {
                        break;
                    }
                    m_PayloadFill += static_cast<std::size_t>(got);
                }
                if (m_PayloadFill < m_PayloadTarget) {
                    break;
                }
                m_PayloadFill = 0;
                m_PayloadTarget = 0;
                m_RxStage = RxStage::ReadHeader;
                const DiscardReason reason = m_DiscardReason;
                const std::uint32_t discardFrameId = m_DiscardFrameId;
                m_DiscardReason = DiscardReason::None;
                m_DiscardFrameId = 0;
                if (reason == DiscardReason::OutOfMemoryFrame || reason == DiscardReason::OutOfMemoryCursor) {
                    m_Owner->noteAllocationDrop();
                }
                if (reason == DiscardReason::OutOfMemoryFrame ||
                    reason == DiscardReason::ResolutionTransitionDelta) {
                    // Acknowledge discarded frames first so ACK pacing cannot deadlock waiting for
                    // an unacked window slot before the host can encode the requested keyframe.
                    // Queued, so sendControlSlot()'s flush() cannot re-enter this loop.
                    QMetaObject::invokeMethod(this, "sendControlSlot", Qt::QueuedConnection,
                                              Q_ARG(quint8, static_cast<quint8>(sds::lossless::control_msg_e::ack_frame)),
                                              Q_ARG(quint32, static_cast<quint32>(discardFrameId)));
                    QMetaObject::invokeMethod(this, "sendControlSlot", Qt::QueuedConnection,
                                              Q_ARG(quint8, static_cast<quint8>(sds::lossless::control_msg_e::request_keyframe)),
                                              Q_ARG(quint32, 0u));
                }
                continue;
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

                if ((m_CurHdr.flags & sds::lossless::FLAG_KEYFRAME) != 0 &&
                    (static_cast<int>(m_CurHdr.width) != m_ActiveWidth ||
                     static_cast<int>(m_CurHdr.height) != m_ActiveHeight)) {
                    m_ActiveWidth = static_cast<int>(m_CurHdr.width);
                    m_ActiveHeight = static_cast<int>(m_CurHdr.height);
                    m_MaxPacketBytes = SdsLosslessClient::maxPacketBytes(m_ActiveWidth, m_ActiveHeight);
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
                    // Queue full or over its byte budget: hold this one completed packet and pause
                    // reading so TCP backpressure reaches the host. Nothing else is buffered while
                    // paused, so the client holds at most the queue budget plus this packet.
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
        DiscardPayload,
    };

    enum class DiscardReason {
        None,
        OutOfMemoryFrame,
        OutOfMemoryCursor,
        UnrequestedCursor,
        ResolutionTransitionDelta,
    };

    // Longest HTTP upgrade response head accepted before the upgrade.
    static constexpr int kMaxUpgradeHeadBytes = 8192;

    // Allocates a receive buffer of a host-chosen size (already bounded by the negotiated
    // stream size or MAX_CURSOR_DIM). Returns false instead of throwing when memory is short.
    static bool allocateRxBuffer(QByteArray& buf, std::size_t bytes)
    {
        try {
            SdsLosslessClient::checkRxAllocationForTest(bytes);
            buf = QByteArray(static_cast<qsizetype>(bytes), Qt::Uninitialized);
        } catch (const std::bad_alloc&) {
            buf = QByteArray();
            return false;
        }
        return static_cast<std::size_t>(buf.size()) == bytes;
    }

    static bool allocateRxBuffer(std::vector<std::uint8_t>& buf, std::size_t bytes)
    {
        try {
            SdsLosslessClient::checkRxAllocationForTest(bytes);
            buf.resize(bytes);
        } catch (const std::bad_alloc&) {
            std::vector<std::uint8_t>().swap(buf);
            return false;
        }
        return true;
    }

    // Skips the next `bytes` stream bytes without buffering them.
    void beginDiscard(std::size_t bytes, DiscardReason reason)
    {
        m_PayloadBuf = QByteArray();
        std::vector<std::uint8_t>().swap(m_CursorBuf);
        m_CurCursor = {};
        m_PayloadFill = 0;
        m_PayloadTarget = bytes;
        m_DiscardReason = reason;
        m_RxStage = RxStage::DiscardPayload;
    }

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
        m_DiscardReason = DiscardReason::None;
        m_DiscardFrameId = 0;
    }

    qint64 readNextBytes(char* dst, std::size_t maxBytes)
    {
        // Straight from the current socket into the destination buffer: there is no
        // intermediate receive buffer, so nothing from a torn-down connection can be parsed.
        if (maxBytes == 0) {
            return 0;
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
        // Partial packets from a connection that is gone must never be parsed as frames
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
    std::uint64_t m_MaxPacketBytes = 0;
    int m_ActiveWidth = 0;
    int m_ActiveHeight = 0;
    DiscardReason m_DiscardReason = DiscardReason::None;
    std::uint32_t m_DiscardFrameId = 0;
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
        m_QueuedBytes = 0;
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

std::uint64_t SdsLosslessClient::maxPacketBytes(int width, int height)
{
    if (!validStreamDimension(width) || !validStreamDimension(height)) {
        return sds::lossless::HEADER_SIZE;
    }
    return sds::lossless::HEADER_SIZE +
           std::min<std::uint64_t>(maxPlausiblePayloadBytes(static_cast<std::uint32_t>(width),
                                                            static_cast<std::uint32_t>(height)),
                                   sds::lossless::MAX_PAYLOAD_BYTES);
}

bool SdsLosslessClient::tryPushFrame(FramePacket&& packet)
{
    {
        QMutexLocker lk(&m_StateMutex);
        if (m_Stopped) {
            return false;
        }
        const std::size_t bytes = static_cast<std::size_t>(packet.bytes.size());
        if (m_Queue.size() >= kMaxQueuedFrames ||
            (!m_Queue.empty() && m_QueuedBytes + bytes > kMaxQueuedBytes)) {
            m_PushRefused = true;
            return false;
        }
        m_QueuedBytes += bytes;
        m_FirstMismatchMs = 0;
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
        shouldResume = m_PushRefused;
        m_PushRefused = false;
        out = std::move(m_Queue.front());
        m_Queue.pop_front();
        m_QueuedBytes -= std::min<std::size_t>(m_QueuedBytes, static_cast<std::size_t>(out.bytes.size()));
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

std::size_t SdsLosslessClient::queuedBytes() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_QueuedBytes;
}

std::uint64_t SdsLosslessClient::sizeMismatchCount() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_SizeMismatches;
}

bool SdsLosslessClient::persistentSizeMismatch(int graceMs, int* width, int* height) const
{
    QMutexLocker lk(&m_StateMutex);
    if (m_FirstMismatchMs == 0 || monotonicMs() - m_FirstMismatchMs < graceMs) {
        return false;
    }
    if (width) *width = m_MismatchWidth;
    if (height) *height = m_MismatchHeight;
    return true;
}

std::uint64_t SdsLosslessClient::allocationDropCount() const
{
    QMutexLocker lk(&m_StateMutex);
    return m_AllocationDrops;
}

void SdsLosslessClient::noteAllocationDrop()
{
    QMutexLocker lk(&m_StateMutex);
    ++m_AllocationDrops;
}

#ifdef SDS_LOSSLESS_TEST_HOOKS
std::atomic<std::size_t> SdsLosslessClient::s_FailRxAllocationsAtOrAbove {0};
std::atomic<std::uint64_t> SdsLosslessClient::s_RxAllocationAttempts {0};

void SdsLosslessClient::checkRxAllocationForTest(std::size_t bytes)
{
    s_RxAllocationAttempts.fetch_add(1, std::memory_order_relaxed);
    const std::size_t limit = s_FailRxAllocationsAtOrAbove.load(std::memory_order_relaxed);
    if (limit != 0 && bytes >= limit) {
        throw std::bad_alloc();
    }
}
#endif

void SdsLosslessClient::noteSizeMismatch(int width, int height)
{
    QMutexLocker lk(&m_StateMutex);
    ++m_SizeMismatches;
    if (m_FirstMismatchMs == 0) {
        m_FirstMismatchMs = std::max<qint64>(1, monotonicMs());
    }
    m_MismatchWidth = width;
    m_MismatchHeight = height;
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
