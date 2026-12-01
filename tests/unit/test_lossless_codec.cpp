#include <QtTest>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <vector>

#include "streaming/video/lossless_client.h"
#include "streaming/video/lossless_codec.h"
#include "streaming/video/lossless_hash.h"
#include "testcerts.h"
#include "tests.h"

#include <QHostAddress>
#include <QSslConfiguration>
#include <QSslServer>
#include <QSslSocket>
#include <QTcpSocket>

namespace {

std::vector<uint8_t> makeSolidBgra(int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha = 0xAA)
{
    std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    for (size_t i = 0; i < buf.size(); i += 4) {
        buf[i + 0] = b;
        buf[i + 1] = g;
        buf[i + 2] = r;
        buf[i + 3] = static_cast<uint8_t>(alpha ^ (i & 0xFFu));
    }
    return buf;
}

void fillRectBgra(std::vector<uint8_t>& buf, int w, int rx, int ry, int rw, int rh,
                  uint8_t r, uint8_t g, uint8_t b)
{
    for (int y = ry; y < ry + rh; ++y) {
        uint8_t* row = buf.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
        for (int x = rx; x < rx + rw; ++x) {
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
}

void assertRgb24Equal(const uint8_t* a, int aStride, const uint8_t* b, int bStride, int w, int h)
{
    for (int y = 0; y < h; ++y) {
        const uint8_t* ra = a + static_cast<size_t>(y) * aStride;
        const uint8_t* rb = b + static_cast<size_t>(y) * bStride;
        for (int x = 0; x < w; ++x) {
            QCOMPARE(ra[x * 4 + 0], rb[x * 4 + 0]);
            QCOMPARE(ra[x * 4 + 1], rb[x * 4 + 1]);
            QCOMPARE(ra[x * 4 + 2], rb[x * 4 + 2]);
        }
    }
}


// Makes every operator new of at least `bytes` throw std::bad_alloc while alive.
std::atomic<std::size_t> g_FailAllocationsAtOrAbove {0};

struct FailLargeAllocations
{
    explicit FailLargeAllocations(std::size_t bytes) { g_FailAllocationsAtOrAbove.store(bytes); }
    ~FailLargeAllocations() { g_FailAllocationsAtOrAbove.store(0); }
};

// Minimal pinned-TLS SDLL host: answers the upgrade and then calls onUpgrade.
struct LoopbackLosslessHost
{
    LoopbackLosslessHost(const char* hostName, const char* clientName)
        : hostCert(TestCerts::makeSelfSigned(hostName))
        , clientCert(TestCerts::makeSelfSigned(clientName))
    {
    }

    bool listen()
    {
        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setCaCertificates({clientCert.cert()});
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyPeer);
        server.setSslConfiguration(srvCfg);
        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &server, [this]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                auto rx = std::make_shared<QByteArray>();
                auto upgraded = std::make_shared<bool>(false);
                QObject::connect(sock, &QTcpSocket::readyRead, &server, [this, sock, rx, upgraded]() {
                    rx->append(sock->readAll());
                    if (*upgraded) {
                        rx->clear();
                        return;
                    }
                    const int end = rx->indexOf("\r\n\r\n");
                    if (end < 0) {
                        return;
                    }
                    *upgraded = true;
                    rx->clear();
                    ++upgrades;
                    sock->write("HTTP/1.1 101 Switching Protocols\r\n"
                                "Upgrade: sds-lossless-v1\r\n"
                                "Connection: Upgrade\r\n\r\n");
                    // Only the first connection gets frames; reconnects stay idle.
                    if (upgrades == 1 && onUpgrade) {
                        onUpgrade(sock);
                    }
                    sock->flush();
                });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }

    SdsLosslessClient::Config clientConfig(int expectedWidth, int expectedHeight) const
    {
        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = hostCert.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;
        cfg.expectedWidth = expectedWidth;
        cfg.expectedHeight = expectedHeight;
        return cfg;
    }

    TestCert hostCert;
    TestCert clientCert;
    QSslServer server;
    int upgrades = 0;
    std::function<void(QTcpSocket*)> onUpgrade;
};

} // namespace

// Replaceable global allocation functions, so a test can make large allocations fail.
void* operator new(std::size_t size)
{
    const std::size_t limit = g_FailAllocationsAtOrAbove.load(std::memory_order_relaxed);
    if (limit != 0 && size >= limit) {
        throw std::bad_alloc();
    }
    if (void* p = std::malloc(size != 0 ? size : 1)) {
        return p;
    }
    throw std::bad_alloc();
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

class LosslessCodecTest : public QObject
{
    Q_OBJECT

private slots:
    void ycocgrExhaustiveRoundtrip()
    {
        for (int r = 0; r < 256; ++r) {
            for (int g = 0; g < 256; ++g) {
                for (int b = 0; b < 256; ++b) {
                    int32_t y = 0, co = 0, cg = 0;
                    sds::lossless::rgb8_to_ycocgr(
                        static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b),
                        y, co, cg);
                    uint8_t rr = 0, gg = 0, bb = 0;
                    sds::lossless::ycocgr_to_rgb8(y, co, cg, rr, gg, bb);
                    if (rr != r || gg != g || bb != b) {
                        QFAIL(qPrintable(QString("Mismatch at (%1,%2,%3)").arg(r).arg(g).arg(b)));
                    }
                }
            }
        }
    }

    void crc32cVectorsAndCombine()
    {
        const char* checkStr = "123456789";
        const uint32_t crc = sds::lossless::crc32c_update(
            0, reinterpret_cast<const uint8_t*>(checkStr), 9);
        QCOMPARE(crc, 0xE3069283u);

        // Verify crc32c_combine across odd 1920x1080 and 1366x768 RGB24 frames
        const int w = 1366, h = 768;
        std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
        uint32_t state = 0x12345678u;
        for (size_t i = 0; i < bgra.size(); ++i) {
            state = state * 1664525u + 1013904223u;
            bgra[i] = static_cast<uint8_t>(state >> 24);
        }

        const uint32_t full = sds::lossless::crc32c_rgb24_from_bgra(bgra.data(), w * 4, w, h);
        std::vector<uint32_t> rowCrcs(static_cast<size_t>(h));
        uint32_t combined = sds::lossless::crc32c_rgb24_from_bgra_row(bgra.data(), w);
        rowCrcs[0] = combined;
        for (int y = 1; y < h; ++y) {
            const uint32_t rowCrc = sds::lossless::crc32c_rgb24_from_bgra_row(
                bgra.data() + static_cast<size_t>(y) * w * 4u, w);
            rowCrcs[static_cast<size_t>(y)] = rowCrc;
            combined = sds::lossless::crc32c_combine(combined, rowCrc, static_cast<uint64_t>(w) * 3ULL);
        }
        QCOMPARE(combined, full);
        QCOMPARE(sds::lossless::crc32c_combine_rows(rowCrcs.data(), rowCrcs.size(), static_cast<uint64_t>(w) * 3ULL), full);

        const int widths[] = {1, 17, 255, 256, 257, 1366, 1920, 2560};
        for (int tw : widths) {
            const int th = 7;
            std::vector<uint8_t> img(static_cast<size_t>(tw) * th * 4u);
            for (size_t i = 0; i < img.size(); ++i) {
                state = state * 1664525u + 1013904223u;
                img[i] = static_cast<uint8_t>(state >> 24);
            }
            const uint32_t expected = sds::lossless::crc32c_rgb24_from_bgra(img.data(), tw * 4, tw, th);
            std::vector<uint32_t> rCrcs(static_cast<size_t>(th));
            const int segsX = (tw + 255) / 256;
            std::vector<uint32_t> segCrcs(static_cast<size_t>(th) * static_cast<size_t>(segsX));
            for (int y = 0; y < th; ++y) {
                const uint8_t* rowPtr = img.data() + static_cast<size_t>(y) * tw * 4u;
                rCrcs[static_cast<size_t>(y)] = sds::lossless::crc32c_rgb24_from_bgra_row(rowPtr, tw);
                for (int s = 0; s < segsX; ++s) {
                    const int sx = s * 256;
                    const int sw = std::min(256, tw - sx);
                    segCrcs[static_cast<size_t>(y) * segsX + s] =
                        sds::lossless::crc32c_rgb24_from_bgra_row(rowPtr + static_cast<size_t>(sx) * 4u, sw);
                }
            }
            QCOMPARE(sds::lossless::crc32c_combine_rows(rCrcs.data(), rCrcs.size(), static_cast<uint64_t>(tw) * 3ULL), expected);
            QCOMPARE(sds::lossless::crc32c_combine_row_segments(segCrcs.data(), tw, th, 256), expected);
        }
    }

    void blake3KnownVectors()
    {
        // Official BLAKE3 test vectors: empty and 3-byte "abc"
        const auto empty = sds::lossless::blake3_hash(nullptr, 0);
        const QByteArray emptyHex = QByteArray(reinterpret_cast<const char*>(empty.data()), 32).toHex();
        QCOMPARE(emptyHex, QByteArray("af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262"));

        const uint8_t abc[3] = {'a', 'b', 'c'};
        const auto abcHash = sds::lossless::blake3_hash(abc, 3);
        const QByteArray abcHex = QByteArray(reinterpret_cast<const char*>(abcHash.data()), 32).toHex();
        QCOMPARE(abcHex, QByteArray("6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85"));

        // Multi-chunk (> 2 KiB) streaming consistency check
        std::vector<uint8_t> seq(4099);
        for (size_t i = 0; i < seq.size(); ++i) {
            seq[i] = static_cast<uint8_t>(i % 251);
        }
        const auto h1 = sds::lossless::blake3_hash(seq.data(), seq.size());
        const auto h2 = sds::lossless::blake3_hash(seq.data(), seq.size());
        QCOMPARE(h1, h2);
        QVERIFY(h1 != empty);
    }

    void oddResolutionsAndAllTileModesRoundtrip()
    {
        const std::vector<std::pair<int, int>> dims = {
            {1, 1}, {31, 24}, {65, 33}, {1366, 768}, {1920, 1080}
        };

        for (auto [w, h] : dims) {
            std::vector<uint8_t> f1 = makeSolidBgra(w, h, 24, 32, 48, 0x11);
            // Inject diverse content: 2-color text-like, gradient, high-entropy noise
            if (w >= 64 && h >= 32) {
                for (int y = 0; y < 32; ++y) {
                    for (int x = 0; x < 32; ++x) {
                        const bool on = ((x + y * 3) % 5) == 0;
                        fillRectBgra(f1, w, x, y, 1, 1, on ? 250 : 10, on ? 240 : 15, on ? 230 : 20);
                    }
                }
            }
            if (w >= 96 && h >= 32) {
                uint32_t rng = 0xCAFEBABEu;
                for (int y = 0; y < 32; ++y) {
                    for (int x = 64; x < 96; ++x) {
                        rng = rng * 1664525u + 1013904223u;
                        fillRectBgra(f1, w, x, y, 1, 1,
                                     static_cast<uint8_t>(rng >> 24),
                                     static_cast<uint8_t>(rng >> 16),
                                     static_cast<uint8_t>(rng >> 8));
                    }
                }
            }

            sds::lossless::cpu_encoder_t enc(2);
            sds::lossless::cpu_decoder_t dec(2);
            std::vector<uint8_t> pkt;
            sds::lossless::encode_stats_t estats;
            sds::lossless::decode_stats_t dstats;
            sds::lossless::frame_header_t hdr;

            QVERIFY(enc.encode_frame(f1.data(), w * 4, w, h, 1, 1000,
                                     sds::lossless::hash_algo_e::crc32c, true, pkt, &estats));
            QVERIFY(dec.decode_frame(pkt.data(), pkt.size(), true, &hdr, &dstats));
            QVERIFY(dstats.hash_verified);
            QVERIFY(dstats.hash_matched);
            assertRgb24Equal(dec.current_bgra(), dec.stride(), f1.data(), w * 4, w, h);

            // Second frame: identical RGB with different alpha garbage -> 0 dirty tiles!
            std::vector<uint8_t> f2 = f1;
            for (size_t i = 3; i < f2.size(); i += 4) {
                f2[i] ^= 0x7Fu;
            }
            QVERIFY(enc.encode_frame(f2.data(), w * 4, w, h, 2, 2000,
                                     sds::lossless::hash_algo_e::blake3, false, pkt, &estats));
            QCOMPARE(estats.dirty_tiles, 0u);
            QVERIFY(dec.decode_frame(pkt.data(), pkt.size(), true, &hdr, &dstats));
            QVERIFY(dstats.hash_verified);
            QVERIFY(dstats.hash_matched);
            assertRgb24Equal(dec.current_bgra(), dec.stride(), f2.data(), w * 4, w, h);
        }
    }

    void scrollCopyRectUpAndDownRoundtrip()
    {
        const int w = 640, h = 480;
        std::vector<uint8_t> f1(static_cast<size_t>(w) * h * 4u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                f1[idx + 0] = static_cast<uint8_t>((x * 3 + y * 7) & 0xFF);
                f1[idx + 1] = static_cast<uint8_t>((y * 5 + (x >> 2)) & 0xFF);
                f1[idx + 2] = static_cast<uint8_t>((x ^ (y * 11)) & 0xFF);
                f1[idx + 3] = 255;
            }
        }

        // Scroll up by 48 pixels (content moves from y+48 to y)
        std::vector<uint8_t> f2 = f1;
        for (int y = 0; y < h - 48; ++y) {
            std::memcpy(f2.data() + static_cast<size_t>(y) * w * 4u,
                        f1.data() + static_cast<size_t>(y + 48) * w * 4u,
                        static_cast<size_t>(w) * 4u);
        }
        fillRectBgra(f2, w, 0, h - 48, w, 48, 12, 34, 56);

        sds::lossless::cpu_encoder_t enc(2);
        sds::lossless::cpu_decoder_t dec(2);
        std::vector<uint8_t> pkt;
        sds::lossless::encode_stats_t estats;
        sds::lossless::decode_stats_t dstats;

        QVERIFY(enc.encode_frame(f1.data(), w * 4, w, h, 1, 100,
                                 sds::lossless::hash_algo_e::crc32c, true, pkt, &estats));
        QVERIFY(dec.decode_frame(pkt.data(), pkt.size(), true, nullptr, &dstats));
        QVERIFY(dstats.hash_matched);

        QVERIFY(enc.encode_frame(f2.data(), w * 4, w, h, 2, 200,
                                 sds::lossless::hash_algo_e::crc32c, false, pkt, &estats));
        QVERIFY(estats.copy_rects >= 1u);
        QVERIFY(estats.dirty_tiles < estats.total_tiles / 2u);
        QVERIFY(dec.decode_frame(pkt.data(), pkt.size(), true, nullptr, &dstats));
        QVERIFY(dstats.hash_matched);
        assertRgb24Equal(dec.current_bgra(), dec.stride(), f2.data(), w * 4, w, h);

        // Scroll down by 64 pixels
        std::vector<uint8_t> f3 = f2;
        for (int y = h - 1; y >= 64; --y) {
            std::memcpy(f3.data() + static_cast<size_t>(y) * w * 4u,
                        f2.data() + static_cast<size_t>(y - 64) * w * 4u,
                        static_cast<size_t>(w) * 4u);
        }
        fillRectBgra(f3, w, 0, 0, w, 64, 99, 88, 77);

        QVERIFY(enc.encode_frame(f3.data(), w * 4, w, h, 3, 300,
                                 sds::lossless::hash_algo_e::blake3, false, pkt, &estats));
        QVERIFY(estats.copy_rects >= 1u);
        QVERIFY(dec.decode_frame(pkt.data(), pkt.size(), true, nullptr, &dstats));
        QVERIFY(dstats.hash_matched);
        assertRgb24Equal(dec.current_bgra(), dec.stride(), f3.data(), w * 4, w, h);
    }

    void malformedPacketsFailCleanly()
    {
        sds::lossless::cpu_encoder_t enc(1);
        sds::lossless::cpu_decoder_t dec(1);
        std::vector<uint8_t> f = makeSolidBgra(64, 64, 1, 2, 3);
        std::vector<uint8_t> pkt;
        QVERIFY(enc.encode_frame(f.data(), 64 * 4, 64, 64, 1, 0,
                                 sds::lossless::hash_algo_e::crc32c, true, pkt));

        // Truncated packet
        QVERIFY(!dec.decode_frame(pkt.data(), pkt.size() - 1, true));
        QVERIFY(!dec.decode_frame(pkt.data(), 10, true));

        // Bad magic
        std::vector<uint8_t> bad = pkt;
        bad[0] = 'X';
        QVERIFY(!dec.decode_frame(bad.data(), bad.size(), true));

        // Delta frame before keyframe must fail
        std::vector<uint8_t> deltaPkt;
        f[0] ^= 1;
        QVERIFY(enc.encode_frame(f.data(), 64 * 4, 64, 64, 2, 0,
                                 sds::lossless::hash_algo_e::crc32c, false, deltaPkt));
        sds::lossless::cpu_decoder_t freshDec(1);
        QVERIFY(!freshDec.decode_frame(deltaPkt.data(), deltaPkt.size(), true));

        // Corrupt payload hash triggers hash_matched == false
        std::vector<uint8_t> corruptedHash = pkt;
        corruptedHash[40] ^= 0x01;
        sds::lossless::decode_stats_t dstats;
        QVERIFY(freshDec.decode_frame(corruptedHash.data(), corruptedHash.size(), true, nullptr, &dstats));
        QVERIFY(dstats.hash_verified);
        QVERIFY(!dstats.hash_matched);
    }

    void clientLoopbackUpgradeAndStreamRoundtrip()
    {
        const TestCert hostCert = TestCerts::makeSelfSigned("host-lossless");
        const TestCert clientCert = TestCerts::makeSelfSigned("client-lossless");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setCaCertificates({clientCert.cert()});
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyPeer);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        const int w = 128, h = 96;
        std::vector<uint8_t> f1 = makeSolidBgra(w, h, 30, 140, 220);
        std::vector<uint8_t> f2 = f1;
        fillRectBgra(f2, w, 16, 16, 48, 32, 240, 50, 20);

        sds::lossless::cpu_encoder_t enc(1);
        std::vector<uint8_t> pkt1, pkt2;
        QVERIFY(enc.encode_frame(f1.data(), w * 4, w, h, 1, 1000,
                                 sds::lossless::hash_algo_e::crc32c, true, pkt1));
        QVERIFY(enc.encode_frame(f2.data(), w * 4, w, h, 2, 2000,
                                 sds::lossless::hash_algo_e::crc32c, false, pkt2));

        bool sawUpgrade = false;
        bool sawKeyframeReq = false;
        QByteArray rxBuf;

        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &server, [&]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                QObject::connect(sock, &QTcpSocket::readyRead, &server, [&, sock]() {
                    rxBuf.append(sock->readAll());
                    if (!sawUpgrade) {
                        const int end = rxBuf.indexOf("\r\n\r\n");
                        if (end >= 0) {
                            const QByteArray req = rxBuf.left(end);
                            rxBuf.remove(0, end + 4);
                            QVERIFY(req.contains("GET /sds/v1/lossless-stream HTTP/1.1"));
                            QVERIFY(req.toLower().contains("upgrade: sds-lossless-v1"));
                            sawUpgrade = true;
                            sock->write("HTTP/1.1 101 Switching Protocols\r\n"
                                        "Upgrade: sds-lossless-v1\r\n"
                                        "Connection: Upgrade\r\n\r\n");
                            sock->write(reinterpret_cast<const char*>(pkt1.data()), static_cast<qint64>(pkt1.size()));
                            sock->write(reinterpret_cast<const char*>(pkt2.data()), static_cast<qint64>(pkt2.size()));
                            sock->flush();
                        }
                    }
                    while (sawUpgrade && rxBuf.size() >= static_cast<int>(sds::lossless::CONTROL_MSG_SIZE)) {
                        sds::lossless::control_msg_t msg {};
                        if (sds::lossless::parse_control_msg(
                                reinterpret_cast<const uint8_t*>(rxBuf.constData()),
                                sds::lossless::CONTROL_MSG_SIZE, msg)) {
                            if (msg.type == sds::lossless::control_msg_e::request_keyframe) {
                                sawKeyframeReq = true;
                            }
                        }
                        rxBuf.remove(0, static_cast<int>(sds::lossless::CONTROL_MSG_SIZE));
                    }
                });
            }
        });

        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = hostCert.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.expectedWidth = w;
        cfg.expectedHeight = h;
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;

        SdsLosslessClient client(cfg);
        client.start();

        SdsLosslessClient::FramePacket out1, out2;
        QElapsedTimer timer;
        timer.start();
        bool got1 = false, got2 = false;
        while (timer.elapsed() < 5000 && !(got1 && got2 && sawKeyframeReq)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (!got1 && client.popFrame(out1, 10)) {
                got1 = true;
            }
            if (got1 && !got2 && client.popFrame(out2, 10)) {
                got2 = true;
            }
        }
        client.stop();

        QVERIFY(sawUpgrade);
        QVERIFY(sawKeyframeReq);
        QVERIFY(got1);
        QVERIFY(got2);

        sds::lossless::cpu_decoder_t dec(1);
        sds::lossless::decode_stats_t dstats;
        QVERIFY(dec.decode_frame(reinterpret_cast<const uint8_t*>(out1.bytes.constData()),
                                 static_cast<size_t>(out1.bytes.size()), true, nullptr, &dstats));
        QVERIFY(dstats.hash_matched);
        assertRgb24Equal(dec.current_bgra(), dec.stride(), f1.data(), w * 4, w, h);

        QVERIFY(dec.decode_frame(reinterpret_cast<const uint8_t*>(out2.bytes.constData()),
                                 static_cast<size_t>(out2.bytes.size()), true, nullptr, &dstats));
        QVERIFY(dstats.hash_matched);
        assertRgb24Equal(dec.current_bgra(), dec.stride(), f2.data(), w * 4, w, h);
    }

    void clientRejectsWrongPin()
    {
        const TestCert realHost = TestCerts::makeSelfSigned("real-host");
        const TestCert wrongPin = TestCerts::makeSelfSigned("wrong-host");
        const TestCert clientCert = TestCerts::makeSelfSigned("client-lossless");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(realHost.cert());
        srvCfg.setPrivateKey(realHost.key());
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyNone);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = wrongPin.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.expectedWidth = 128;
        cfg.expectedHeight = 96;

        SdsLosslessClient client(cfg);
        client.start();

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3000 && !client.hadPinFailure()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        client.stop();

        QVERIFY(client.hadPinFailure());
        QVERIFY(!client.isConnected());
    }

    void malformedKeyframeAndHashTiming()
    {
        const int w = 128, h = 96;
        std::vector<uint8_t> f1 = makeSolidBgra(w, h, 20, 40, 60);
        std::vector<uint8_t> f2 = f1;
        fillRectBgra(f2, w, 0, 0, 32, 32, 200, 100, 50);

        sds::lossless::cpu_encoder_t enc(1);
        sds::lossless::cpu_decoder_t dec(1);
        std::vector<uint8_t> pkt1, pkt2;
        sds::lossless::decode_stats_t dstats {};

        QVERIFY(enc.encode_frame(f1.data(), w * 4, w, h, 1, 1000,
                                 sds::lossless::hash_algo_e::crc32c, true, pkt1));
        QVERIFY(dec.decode_frame(pkt1.data(), pkt1.size(), true, nullptr, &dstats));
        QVERIFY(dstats.hash_verified);
        QVERIFY(dstats.hash_matched);
        QVERIFY(dstats.hash_us < 1000000u);

        QVERIFY(enc.encode_frame(f2.data(), w * 4, w, h, 2, 2000,
                                 sds::lossless::hash_algo_e::blake3, false, pkt2));
        // Mutate delta packet flags (byte offset 6) to claim FLAG_KEYFRAME -> decoder must reject incomplete tile coverage
        std::vector<uint8_t> bad = pkt2;
        bad[6] |= static_cast<uint8_t>(sds::lossless::FLAG_KEYFRAME & 0xFFu);
        QVERIFY(!dec.decode_frame(bad.data(), bad.size(), false, nullptr, nullptr));
    }

    void blake3MultiChunkBoundaries()
    {
        for (std::size_t pixels : {std::size_t {341}, std::size_t {342}, std::size_t {683}, std::size_t {1025}, std::size_t {3414}}) {
            const int w = static_cast<int>(pixels);
            std::vector<std::uint8_t> rgb(pixels * 3u);
            std::vector<std::uint8_t> bgra(pixels * 4u);
            for (std::size_t i = 0; i < pixels; ++i) {
                const std::uint8_t r = static_cast<std::uint8_t>((i * 41u + 7u) & 0xFFu);
                const std::uint8_t g = static_cast<std::uint8_t>((i * 73u + 19u) & 0xFFu);
                const std::uint8_t b = static_cast<std::uint8_t>((i * 19u + 93u) & 0xFFu);
                rgb[i * 3u + 0] = r;
                rgb[i * 3u + 1] = g;
                rgb[i * 3u + 2] = b;
                bgra[i * 4u + 0] = b;
                bgra[i * 4u + 1] = g;
                bgra[i * 4u + 2] = r;
                bgra[i * 4u + 3] = static_cast<std::uint8_t>(i & 0xFFu);
            }
            const auto oneShot = sds::lossless::blake3_hash(rgb.data(), rgb.size());
            const auto fromBgra = sds::lossless::blake3_rgb24_from_bgra(bgra.data(), w * 4, w, 1);
            QCOMPARE(fromBgra, oneShot);

            bgra[pixels * 4u - 2u] ^= 0x01u;
            QVERIFY(sds::lossless::blake3_rgb24_from_bgra(bgra.data(), w * 4, w, 1) != oneShot);
        }
    }

    void clientRejects101WithoutConnectionUpgrade()
    {
        const TestCert hostCert = TestCerts::makeSelfSigned("host-no-conn");
        const TestCert clientCert = TestCerts::makeSelfSigned("cli-no-conn");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setCaCertificates({clientCert.cert()});
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyPeer);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        QByteArray rxBuf;
        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &server, [&]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                QObject::connect(sock, &QTcpSocket::readyRead, &server, [&, sock]() {
                    rxBuf.append(sock->readAll());
                    if (rxBuf.contains("\r\n\r\n")) {
                        sock->write("HTTP/1.1 101 Switching Protocols\r\n"
                                    "Upgrade: sds-lossless-v1\r\n\r\n");
                        sock->flush();
                        rxBuf.clear();
                    }
                });
            }
        });

        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = hostCert.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.expectedWidth = 128;
        cfg.expectedHeight = 96;

        SdsLosslessClient client(cfg);
        client.start();

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 2000 && client.lastError().isEmpty()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        client.stop();

        QVERIFY(!client.isConnected());
        QVERIFY(!client.lastError().isEmpty());
    }

    void corruptPacketTriggersKeyframeRecovery()
    {
        const TestCert hostCert = TestCerts::makeSelfSigned("host-recovery");
        const TestCert clientCert = TestCerts::makeSelfSigned("cli-recovery");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setCaCertificates({clientCert.cert()});
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyPeer);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        const int w = 128, h = 96;
        std::vector<uint8_t> f1 = makeSolidBgra(w, h, 30, 90, 180);
        std::vector<uint8_t> f2 = f1;
        fillRectBgra(f2, w, 16, 16, 48, 32, 220, 60, 40);
        std::vector<uint8_t> f3 = makeSolidBgra(w, h, 80, 170, 60);
        fillRectBgra(f3, w, 32, 32, 48, 32, 250, 210, 40);

        sds::lossless::cpu_encoder_t enc(1);
        std::vector<uint8_t> pkt1, pkt2, pkt3;
        QVERIFY(enc.encode_frame(f1.data(), w * 4, w, h, 1, 1000,
                                 sds::lossless::hash_algo_e::crc32c, true, pkt1));
        QVERIFY(enc.encode_frame(f2.data(), w * 4, w, h, 2, 2000,
                                 sds::lossless::hash_algo_e::crc32c, false, pkt2));
        // Separate encoder for recovery keyframe so it does not depend on tampered f2 state
        sds::lossless::cpu_encoder_t recEnc(1);
        QVERIFY(recEnc.encode_frame(f3.data(), w * 4, w, h, 3, 3000,
                                    sds::lossless::hash_algo_e::crc32c, true, pkt3));

        // Tamper with frame_hash byte of delta packet pkt2 to simulate corruption on the wire
        std::vector<uint8_t> tamperedPkt2 = pkt2;
        tamperedPkt2[40] ^= 0x01u;

        bool sawUpgrade = false;
        int keyframeRequests = 0;
        QSsl::SslProtocol negotiatedProto = QSsl::UnknownProtocol;
        QByteArray rxBuf;

        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &server, [&]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                if (auto* sslSock = qobject_cast<QSslSocket*>(sock)) {
                    if (sslSock->isEncrypted()) {
                        negotiatedProto = sslSock->sessionProtocol();
                    } else {
                        QObject::connect(sslSock, &QSslSocket::encrypted, &server, [&, sslSock]() {
                            negotiatedProto = sslSock->sessionProtocol();
                        });
                    }
                }
                QObject::connect(sock, &QTcpSocket::readyRead, &server, [&, sock]() {
                    rxBuf.append(sock->readAll());
                    if (!sawUpgrade) {
                        const int end = rxBuf.indexOf("\r\n\r\n");
                        if (end >= 0) {
                            const QByteArray req = rxBuf.left(end);
                            rxBuf.remove(0, end + 4);
                            QVERIFY(req.contains("GET /sds/v1/lossless-stream HTTP/1.1"));
                            sawUpgrade = true;
                            sock->write("HTTP/1.1 101 Switching Protocols\r\n"
                                        "Upgrade: sds-lossless-v1\r\n"
                                        "Connection: Upgrade\r\n\r\n");
                            sock->flush();
                        }
                    }
                    while (sawUpgrade && rxBuf.size() >= static_cast<int>(sds::lossless::CONTROL_MSG_SIZE)) {
                        sds::lossless::control_msg_t msg {};
                        if (sds::lossless::parse_control_msg(
                                reinterpret_cast<const uint8_t*>(rxBuf.constData()),
                                sds::lossless::CONTROL_MSG_SIZE, msg)) {
                            if (msg.type == sds::lossless::control_msg_e::request_keyframe) {
                                ++keyframeRequests;
                                if (keyframeRequests == 1) {
                                    // Initial post-upgrade keyframe + tampered delta packet
                                    sock->write(reinterpret_cast<const char*>(pkt1.data()), static_cast<qint64>(pkt1.size()));
                                    sock->write(reinterpret_cast<const char*>(tamperedPkt2.data()), static_cast<qint64>(tamperedPkt2.size()));
                                    sock->flush();
                                } else if (keyframeRequests == 2) {
                                    // Recovery clean keyframe requested after hash mismatch
                                    sock->write(reinterpret_cast<const char*>(pkt3.data()), static_cast<qint64>(pkt3.size()));
                                    sock->flush();
                                }
                            }
                        }
                        rxBuf.remove(0, static_cast<int>(sds::lossless::CONTROL_MSG_SIZE));
                    }
                });
            }
        });

        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = hostCert.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.expectedWidth = w;
        cfg.expectedHeight = h;
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;

        SdsLosslessClient client(cfg);
        client.start();

        sds::lossless::cpu_decoder_t dec(1);
        bool gotF1 = false;
        bool sawMismatch = false;
        bool gotRecovery = false;

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000 && !gotRecovery) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            SdsLosslessClient::FramePacket out;
            if (!client.popFrame(out, 10)) {
                continue;
            }
            sds::lossless::frame_header_t hdr {};
            sds::lossless::decode_stats_t dstats {};
            const bool ok = dec.decode_frame(
                reinterpret_cast<const uint8_t*>(out.bytes.constData()),
                static_cast<size_t>(out.bytes.size()),
                true, &hdr, &dstats);
            if (!ok || (dstats.hash_verified && !dstats.hash_matched)) {
                sawMismatch = true;
                client.requestKeyframe();
                continue;
            }
            if (hdr.frame_id == 1) {
                gotF1 = true;
                QVERIFY(dstats.hash_matched);
                assertRgb24Equal(dec.current_bgra(), dec.stride(), f1.data(), w * 4, w, h);
            } else if (hdr.frame_id == 3) {
                QVERIFY(sawMismatch);
                QVERIFY(dstats.hash_verified);
                QVERIFY(dstats.hash_matched);
                assertRgb24Equal(dec.current_bgra(), dec.stride(), f3.data(), w * 4, w, h);
                gotRecovery = true;
            }
        }
        client.stop();

        QVERIFY(sawUpgrade);
        QCOMPARE(negotiatedProto, QSsl::TlsV1_3);
        QVERIFY(gotF1);
        QVERIFY(sawMismatch);
        QCOMPARE(keyframeRequests, 2);
        QVERIFY(gotRecovery);
    }

    void midStreamResolutionChangeIsRejected()
    {
        // Security review finding 2: frames must keep the negotiated stream size. A host that
        // switches to another size mid-stream gets its frames rejected before they are queued.
        const TestCert hostCert = TestCerts::makeSelfSigned("host-reschange");
        const TestCert clientCert = TestCerts::makeSelfSigned("cli-reschange");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setCaCertificates({clientCert.cert()});
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyPeer);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        const int w1 = 640, h1 = 360;
        std::vector<uint8_t> f1 = makeSolidBgra(w1, h1, 20, 110, 200);
        std::vector<uint8_t> f2 = f1;
        fillRectBgra(f2, w1, 64, 48, 128, 96, 240, 180, 30);

        const int w2 = 1366, h2 = 768;
        std::vector<uint8_t> f3 = makeSolidBgra(w2, h2, 45, 55, 75);
        fillRectBgra(f3, w2, 100, 100, 300, 200, 15, 220, 130);
        std::vector<uint8_t> f4 = f3;
        fillRectBgra(f4, w2, 500, 300, 256, 160, 250, 40, 90);

        sds::lossless::cpu_encoder_t enc(2);
        std::vector<uint8_t> pkt1, pkt2, pkt3, pkt4;
        QVERIFY(enc.encode_frame(f1.data(), w1 * 4, w1, h1, 1, 1000,
                                 sds::lossless::hash_algo_e::crc32c, true, pkt1));
        QVERIFY(enc.encode_frame(f2.data(), w1 * 4, w1, h1, 2, 2000,
                                 sds::lossless::hash_algo_e::crc32c, false, pkt2));
        QVERIFY(enc.encode_frame(f3.data(), w2 * 4, w2, h2, 3, 3000,
                                 sds::lossless::hash_algo_e::blake3, true, pkt3));
        QVERIFY(enc.encode_frame(f4.data(), w2 * 4, w2, h2, 4, 4000,
                                 sds::lossless::hash_algo_e::blake3, false, pkt4));

        bool sawUpgrade = false;
        QSsl::SslProtocol negotiatedProto = QSsl::UnknownProtocol;
        QByteArray rxBuf;

        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &server, [&]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                if (auto* sslSock = qobject_cast<QSslSocket*>(sock)) {
                    if (sslSock->isEncrypted()) {
                        negotiatedProto = sslSock->sessionProtocol();
                    } else {
                        QObject::connect(sslSock, &QSslSocket::encrypted, &server, [&, sslSock]() {
                            negotiatedProto = sslSock->sessionProtocol();
                        });
                    }
                }
                QObject::connect(sock, &QTcpSocket::readyRead, &server, [&, sock]() {
                    rxBuf.append(sock->readAll());
                    if (!sawUpgrade) {
                        const int end = rxBuf.indexOf("\r\n\r\n");
                        if (end >= 0) {
                            rxBuf.remove(0, end + 4);
                            sawUpgrade = true;
                            sock->write("HTTP/1.1 101 Switching Protocols\r\n"
                                        "Upgrade: sds-lossless-v1\r\n"
                                        "Connection: Upgrade\r\n\r\n");
                            sock->write(reinterpret_cast<const char*>(pkt1.data()), static_cast<qint64>(pkt1.size()));
                            sock->write(reinterpret_cast<const char*>(pkt2.data()), static_cast<qint64>(pkt2.size()));
                            sock->write(reinterpret_cast<const char*>(pkt3.data()), static_cast<qint64>(pkt3.size()));
                            sock->write(reinterpret_cast<const char*>(pkt4.data()), static_cast<qint64>(pkt4.size()));
                            sock->flush();
                        }
                    }
                });
            }
        });

        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = hostCert.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.expectedWidth = w1;
        cfg.expectedHeight = h1;
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;

        SdsLosslessClient client(cfg);
        client.start();

        std::vector<SdsLosslessClient::FramePacket> received;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000 && (received.size() < 2 || client.sizeMismatchCount() == 0)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            SdsLosslessClient::FramePacket pkt;
            if (client.popFrame(pkt, 10)) {
                received.push_back(std::move(pkt));
            }
        }
        // Give a (wrongly) accepted frame time to show up
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 300) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            SdsLosslessClient::FramePacket pkt;
            if (client.popFrame(pkt, 10)) {
                received.push_back(std::move(pkt));
            }
        }
        int mmW = 0, mmH = 0;
        QVERIFY(client.persistentSizeMismatch(100, &mmW, &mmH));
        QCOMPARE(mmW, w2);
        QCOMPARE(mmH, h2);
        QVERIFY(client.lastError().contains(QStringLiteral("negotiated stream size")));
        QCOMPARE(client.queuedFrameCount(), static_cast<std::size_t>(0));
        client.stop();

        QVERIFY(sawUpgrade);
        QCOMPARE(negotiatedProto, QSsl::TlsV1_3);
        QVERIFY(client.sizeMismatchCount() >= 1);
        QCOMPARE(received.size(), static_cast<size_t>(2));

        const std::vector<const std::vector<uint8_t>*> expectedFrames = { &f1, &f2 };
        const std::vector<std::pair<int, int>> expectedDims = { {w1, h1}, {w1, h1} };

        sds::lossless::cpu_decoder_t dec(2);
        for (size_t i = 0; i < 2; ++i) {
            sds::lossless::frame_header_t hdr {};
            sds::lossless::decode_stats_t dstats {};
            QVERIFY(dec.decode_frame(
                reinterpret_cast<const uint8_t*>(received[i].bytes.constData()),
                static_cast<size_t>(received[i].bytes.size()),
                true, &hdr, &dstats));
            QCOMPARE(static_cast<int>(hdr.width), expectedDims[i].first);
            QCOMPARE(static_cast<int>(hdr.height), expectedDims[i].second);
            QVERIFY(dstats.hash_verified);
            QVERIFY(dstats.hash_matched);
            assertRgb24Equal(dec.current_bgra(), dec.stride(),
                             expectedFrames[i]->data(), expectedDims[i].first * 4,
                             expectedDims[i].first, expectedDims[i].second);
        }
    }


    void cpuDecoderRejectsUnexpectedSizeAndAllocationFailure()
    {
        // Security review finding 2: the CPU decoder refuses any frame size other than the
        // negotiated one before allocating, and a failed allocation drops the frame cleanly.
        const int w = 64, h = 64;
        std::vector<uint8_t> f = makeSolidBgra(w, h, 10, 20, 30);
        sds::lossless::cpu_encoder_t enc(1);
        std::vector<uint8_t> key;
        QVERIFY(enc.encode_frame(f.data(), w * 4, w, h, 1, 0, sds::lossless::hash_algo_e::crc32c, true, key));

        sds::lossless::cpu_decoder_t dec(1);
        dec.set_expected_size(32, 32);
        QVERIFY(!dec.decode_frame(key.data(), key.size(), true));
        QCOMPARE(dec.width(), 0);
        QCOMPARE(dec.height(), 0);
        dec.set_expected_size(w, h);
        sds::lossless::decode_stats_t stats {};
        QVERIFY(dec.decode_frame(key.data(), key.size(), true, nullptr, &stats));
        QVERIFY(stats.hash_matched);
        QCOMPARE(dec.width(), w);

        // Allocation failure while sizing the frame buffers: no crash, no half-sized state.
        sds::lossless::cpu_decoder_t starved(1);
        {
            FailLargeAllocations guard(static_cast<std::size_t>(w) * h * 4);
            QVERIFY(!starved.decode_frame(key.data(), key.size(), true));
        }
        QCOMPARE(starved.width(), 0);
        QCOMPARE(starved.height(), 0);
        std::vector<uint8_t> delta;
        f[0] ^= 1;
        QVERIFY(enc.encode_frame(f.data(), w * 4, w, h, 2, 0, sds::lossless::hash_algo_e::crc32c, false, delta));
        QVERIFY(!starved.decode_frame(delta.data(), delta.size(), true));
        QVERIFY(starved.decode_frame(key.data(), key.size(), true, nullptr, &stats));
        QVERIFY(stats.hash_matched);
        QVERIFY(starved.decode_frame(delta.data(), delta.size(), true, nullptr, &stats));
        QVERIFY(stats.hash_matched);
    }

    void clientRejectsOversizedFrameBeforeBuffering()
    {
        // Security review finding 2: one ~1.6 MB keyframe header claiming 16384x16384 must be
        // rejected on its header alone, without waiting for, buffering or queueing the payload.
        LoopbackLosslessHost host("host-oversize", "cli-oversize");
        QVERIFY(host.listen());

        sds::lossless::frame_header_t hdr {};
        hdr.flags = sds::lossless::FLAG_KEYFRAME;
        hdr.frame_id = 1;
        hdr.width = 16384;
        hdr.height = 16384;
        hdr.dirty_tile_count = 512u * 512u;
        hdr.payload_len = 1600000u;
        std::array<uint8_t, sds::lossless::HEADER_SIZE> raw {};
        sds::lossless::write_frame_header(raw.data(), hdr);
        host.onUpgrade = [&](QTcpSocket* sock) {
            sock->write(reinterpret_cast<const char*>(raw.data()), static_cast<qint64>(raw.size()));
            sock->write(QByteArray(64 * 1024, '\0')); // only the start of the claimed payload
            sock->flush();
        };

        SdsLosslessClient client(host.clientConfig(128, 96));
        client.start();
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000 && client.sizeMismatchCount() == 0) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QVERIFY(host.upgrades >= 1);
        QCOMPARE(client.sizeMismatchCount(), static_cast<std::uint64_t>(1));
        QVERIFY(client.lastError().contains(QStringLiteral("16384x16384")));
        QCOMPARE(client.queuedFrameCount(), static_cast<std::size_t>(0));
        QCOMPARE(client.queuedBytes(), static_cast<std::size_t>(0));
        SdsLosslessClient::FramePacket out;
        QVERIFY(!client.popFrame(out, 10));
        client.stop();

        // The per-packet bound follows the negotiated size, not MAX_FRAME_DIM.
        QVERIFY(SdsLosslessClient::maxPacketBytes(128, 96) < 64u * 1024u);
        QVERIFY(SdsLosslessClient::maxPacketBytes(3840, 2160) < 32u * 1024u * 1024u);
        QCOMPARE(SdsLosslessClient::maxPacketBytes(0, 96), static_cast<std::uint64_t>(sds::lossless::HEADER_SIZE));
    }

    void clientRequiresNegotiatedSize()
    {
        LoopbackLosslessHost host("host-nosize", "cli-nosize");
        QVERIFY(host.listen());
        SdsLosslessClient client(host.clientConfig(0, 0));
        client.start();
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3000 && !client.hadPinFailure()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QVERIFY(client.hadPinFailure());
        QVERIFY(client.lastError().contains(QStringLiteral("not negotiated")));
        QCOMPARE(host.upgrades, 0);
        client.stop();
    }

    void clientQueueIsBoundedByBytes()
    {
        // Security review finding 2: queued frames are bounded by a byte budget, not only by
        // their count (4 frames of the largest plausible size would otherwise be queued).
        const int w = 3840, h = 2160;
        const std::uint32_t payload = 23u * 1024u * 1024u;
        QVERIFY(sds::lossless::HEADER_SIZE + payload <= SdsLosslessClient::maxPacketBytes(w, h));
        QVERIFY(3u * (sds::lossless::HEADER_SIZE + payload) > SdsLosslessClient::kMaxQueuedBytes);

        LoopbackLosslessHost host("host-qbytes", "cli-qbytes");
        QVERIFY(host.listen());
        QByteArray frames;
        for (std::uint64_t id = 1; id <= 3; ++id) {
            sds::lossless::frame_header_t hdr {};
            hdr.flags = sds::lossless::FLAG_KEYFRAME;
            hdr.frame_id = id;
            hdr.width = w;
            hdr.height = h;
            hdr.dirty_tile_count = 120u * 68u;
            hdr.payload_len = payload;
            std::array<uint8_t, sds::lossless::HEADER_SIZE> raw {};
            sds::lossless::write_frame_header(raw.data(), hdr);
            frames.append(reinterpret_cast<const char*>(raw.data()), static_cast<qsizetype>(raw.size()));
            frames.append(QByteArray(static_cast<qsizetype>(payload), static_cast<char>(id)));
        }
        host.onUpgrade = [&](QTcpSocket* sock) {
            sock->write(frames);
            sock->flush();
        };

        SdsLosslessClient client(host.clientConfig(w, h));
        client.start();
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 15000 && client.queuedFrameCount() < 2) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QCOMPARE(client.queuedFrameCount(), static_cast<std::size_t>(2));
        // The third frame is fully available to the client but must stay out of the queue.
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 1000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QCOMPARE(client.queuedFrameCount(), static_cast<std::size_t>(2));
        QVERIFY(client.queuedBytes() <= SdsLosslessClient::kMaxQueuedBytes);
        QCOMPARE(client.sizeMismatchCount(), static_cast<std::uint64_t>(0));

        // Draining one frame resumes reading and admits the third one.
        std::vector<std::uint64_t> ids;
        SdsLosslessClient::FramePacket out;
        QVERIFY(client.popFrame(out, 10));
        ids.push_back(out.header.frame_id);
        while (timer.elapsed() < 20000 && ids.size() < 3) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (client.popFrame(out, 10)) {
                ids.push_back(out.header.frame_id);
            }
        }
        client.stop();
        QCOMPARE(ids, (std::vector<std::uint64_t>{1, 2, 3}));
    }

    void clientSendsAckFrameControlMessages()
    {
        const TestCert hostCert = TestCerts::makeSelfSigned("host-ack");
        const TestCert clientCert = TestCerts::makeSelfSigned("client-ack");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyNone);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        bool sawUpgrade = false;
        std::vector<uint32_t> ackedArgs;
        QByteArray rxBuf;

        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &server, [&]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                QObject::connect(sock, &QTcpSocket::readyRead, &server, [&, sock]() {
                    rxBuf.append(sock->readAll());
                    if (!sawUpgrade) {
                        const int end = rxBuf.indexOf("\r\n\r\n");
                        if (end >= 0) {
                            rxBuf.remove(0, end + 4);
                            sawUpgrade = true;
                            sock->write("HTTP/1.1 101 Switching Protocols\r\n"
                                        "Upgrade: sds-lossless-v1\r\n"
                                        "Connection: Upgrade\r\n\r\n");
                            sock->flush();
                        }
                    }
                    while (sawUpgrade && rxBuf.size() >= static_cast<int>(sds::lossless::CONTROL_MSG_SIZE)) {
                        sds::lossless::control_msg_t msg {};
                        if (sds::lossless::parse_control_msg(
                                reinterpret_cast<const uint8_t*>(rxBuf.constData()),
                                sds::lossless::CONTROL_MSG_SIZE, msg)) {
                            if (msg.type == sds::lossless::control_msg_e::ack_frame) {
                                ackedArgs.push_back(msg.arg);
                            }
                        }
                        rxBuf.remove(0, static_cast<int>(sds::lossless::CONTROL_MSG_SIZE));
                    }
                });
            }
        });

        SdsLosslessClient::Config cfg;
        cfg.host = QStringLiteral("127.0.0.1");
        cfg.httpsPort = server.serverPort();
        cfg.serverCert = hostCert.cert();
        cfg.clientCert = clientCert.cert();
        cfg.clientKey = clientCert.key();
        cfg.expectedWidth = 128;
        cfg.expectedHeight = 96;
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;

        SdsLosslessClient client(cfg);
        client.start();

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000 && (!sawUpgrade || ackedArgs.empty())) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QVERIFY(sawUpgrade);
        QVERIFY(!ackedArgs.empty());
        QCOMPARE(ackedArgs[0], 0u);

        client.ackFrame(42u);
        while (timer.elapsed() < 5000 && ackedArgs.size() < 2) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        client.stop();

        QVERIFY(ackedArgs.size() >= 2);
        QCOMPARE(ackedArgs[1], 42u);
    }
};

int runLosslessCodecTests(int argc, char** argv)
{
    LosslessCodecTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_lossless_codec.moc"
