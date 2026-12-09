#pragma once

#include "lossless_codec.h"

#include <QByteArray>
#include <QMutex>
#include <QSslCertificate>
#include <QSslKey>
#include <QString>
#include <QThread>
#include <QWaitCondition>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>

class SdsLosslessWorker;

class SdsLosslessClient
{
public:
    struct Config
    {
        QString host;
        quint16 httpsPort = 0;
        QSslCertificate serverCert;
        QSslCertificate clientCert;
        QSslKey clientKey;
        sds::lossless::hash_algo_e hashAlgo = sds::lossless::hash_algo_e::crc32c;
        bool clientCursor = false;
        int retryBaseMs = 50;
        int retryMaxMs = 2000;
        // Negotiated stream size. When allowBoundedDesktopResize is false (the default), every
        // SDLL frame must have exactly these dimensions; when true, keyframes within bounded
        // desktop limits [kMinDesktopDim .. max(expected, kMaxDesktop*)] dynamically update the
        // active stream size while out-of-bounds frames are still rejected before buffering.
        int expectedWidth = 0;
        int expectedHeight = 0;
        bool allowBoundedDesktopResize = false;

        static constexpr int kMinDesktopDim = 64;
        static constexpr int kMaxDesktopWidth = 7680;
        static constexpr int kMaxDesktopHeight = 4320;
    };

    struct FramePacket
    {
        sds::lossless::frame_header_t header {};
        QByteArray bytes;
        std::uint64_t receivedUs = 0;
    };

    SdsLosslessClient(const Config& config,
                      std::function<void()> onFrameReady = {},
                      std::function<void()> onCursorReady = {});
    ~SdsLosslessClient();

    SdsLosslessClient(const SdsLosslessClient&) = delete;
    SdsLosslessClient& operator=(const SdsLosslessClient&) = delete;

    void start();
    void wakeWaiters();
    void stop();

    void requestKeyframe();
    void setHashAlgo(sds::lossless::hash_algo_e algo);
    void ackFrame(std::uint32_t frameId);
    void sendControl(sds::lossless::control_msg_e msg, std::uint32_t arg = 0);

    bool popFrame(FramePacket& out, int timeoutMs = 0);
    bool popLatestCursor(sds::lossless::cursor_packet_t& outCursor, bool& outConnected);
    std::size_t queuedFrameCount() const;
    std::size_t queuedBytes() const;
    bool isConnected() const;
    bool hadPinFailure() const;
    QString lastError() const;

    // Frames rejected because their size differed from the negotiated stream size.
    std::uint64_t sizeMismatchCount() const;
    // True when frames of the wrong size kept arriving for at least graceMs without any
    // accepted frame in between; reports the last rejected size.
    bool persistentSizeMismatch(int graceMs, int* width, int* height) const;

    // Frames (and cursor images) skipped because their receive buffer could not be allocated;
    // each dropped frame also asks the host for a keyframe.
    std::uint64_t allocationDropCount() const;

    // Upper bound for one queued/buffered SDLL packet (header + payload) at this size.
    static std::uint64_t maxPacketBytes(int width, int height);

    static constexpr std::size_t kMaxQueuedFrames = 4;
    // Byte budget for queued frames. A single frame is always accepted into an empty queue,
    // so the queue holds at most max(kMaxQueuedBytes, one maxPacketBytes()) bytes.
    // The receive path holds at most one more completed packet (while reading is paused for
    // backpressure) and no partial one, so the client buffers at most
    // max(kMaxQueuedBytes, maxPacketBytes()) + maxPacketBytes() bytes of frames.
    static constexpr std::size_t kMaxQueuedBytes = 64u * 1024u * 1024u;

#ifdef SDS_LOSSLESS_TEST_HOOKS
    // Unit tests only: receive buffers of at least this many bytes fail to allocate (0 = off),
    // and every receive-buffer allocation attempt is counted.
    static std::atomic<std::size_t> s_FailRxAllocationsAtOrAbove;
    static std::atomic<std::uint64_t> s_RxAllocationAttempts;
#endif

private:
    friend class SdsLosslessWorker;

    bool tryPushFrame(FramePacket&& packet);
    void pushCursorUpdate(sds::lossless::cursor_packet_t&& cursor);
    void noteSizeMismatch(int width, int height);
    void noteAllocationDrop();
#ifdef SDS_LOSSLESS_TEST_HOOKS
    static void checkRxAllocationForTest(std::size_t bytes);
#else
    static void checkRxAllocationForTest(std::size_t) {}
#endif
    void setConnectedState(bool connected);
    void setPinFailure(const QString& reason);

    QThread m_Thread;
    SdsLosslessWorker* m_Worker = nullptr;
    std::function<void()> m_OnFrameReady;
    std::function<void()> m_OnCursorReady;

    mutable QMutex m_StateMutex;
    QWaitCondition m_FrameCond;
    std::deque<FramePacket> m_Queue;
    bool m_HasPendingCursor = false;
    bool m_CursorConnected = false;
    sds::lossless::cursor_packet_t m_PendingCursor {};
    std::size_t m_QueuedBytes = 0;
    bool m_PushRefused = false;
    bool m_Started = false;
    bool m_Stopped = false;
    bool m_Connected = false;
    bool m_PinFailure = false;
    QString m_LastError;
    std::uint64_t m_SizeMismatches = 0;
    std::uint64_t m_AllocationDrops = 0;
    qint64 m_FirstMismatchMs = 0;
    int m_MismatchWidth = 0;
    int m_MismatchHeight = 0;
};
