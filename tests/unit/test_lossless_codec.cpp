#include <QtTest>

#include <algorithm>
#include <array>
#include <cstring>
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

std::array<std::uint8_t, 32> refBlake3Incremental(const std::uint8_t* data, std::size_t len, std::size_t sliceLen)
{
    constexpr std::array<std::uint32_t, 8> iv {
        0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
        0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
    };
    constexpr std::array<std::uint8_t, 16> perm {2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8};
    constexpr std::uint32_t kChunkStart = 1u << 0;
    constexpr std::uint32_t kChunkEnd = 1u << 1;
    constexpr std::uint32_t kParent = 1u << 2;
    constexpr std::uint32_t kRoot = 1u << 3;

    auto rotr = [](std::uint32_t x, int n) -> std::uint32_t {
        return (x >> n) | (x << (32 - n));
    };
    auto compress = [&](
        const std::array<std::uint32_t, 8>& cv,
        const std::uint8_t blk[64],
        std::uint8_t blkLen,
        std::uint64_t counter,
        std::uint32_t flags) {
        std::array<std::uint32_t, 16> m {};
        for (std::size_t i = 0; i < 16; ++i) {
            m[i] = static_cast<std::uint32_t>(blk[i * 4 + 0]) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 1]) << 8) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 2]) << 16) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 3]) << 24);
        }
        std::array<std::uint32_t, 16> s {
            cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
            iv[0], iv[1], iv[2], iv[3],
            static_cast<std::uint32_t>(counter),
            static_cast<std::uint32_t>(counter >> 32),
            static_cast<std::uint32_t>(blkLen),
            flags,
        };
        auto gFn = [&](std::size_t a, std::size_t b, std::size_t c, std::size_t d, std::uint32_t mx, std::uint32_t my) {
            s[a] = s[a] + s[b] + mx;
            s[d] = rotr(s[d] ^ s[a], 16);
            s[c] = s[c] + s[d];
            s[b] = rotr(s[b] ^ s[c], 12);
            s[a] = s[a] + s[b] + my;
            s[d] = rotr(s[d] ^ s[a], 8);
            s[c] = s[c] + s[d];
            s[b] = rotr(s[b] ^ s[c], 7);
        };
        for (int r = 0; r < 7; ++r) {
            gFn(0, 4, 8, 12, m[0], m[1]);
            gFn(1, 5, 9, 13, m[2], m[3]);
            gFn(2, 6, 10, 14, m[4], m[5]);
            gFn(3, 7, 11, 15, m[6], m[7]);
            gFn(0, 5, 10, 15, m[8], m[9]);
            gFn(1, 6, 11, 12, m[10], m[11]);
            gFn(2, 7, 8, 13, m[12], m[13]);
            gFn(3, 4, 9, 14, m[14], m[15]);
            if (r < 6) {
                std::array<std::uint32_t, 16> p {};
                for (std::size_t i = 0; i < 16; ++i) {
                    p[i] = m[perm[i]];
                }
                m = p;
            }
        }
        for (std::size_t i = 0; i < 8; ++i) {
            s[i] ^= s[i + 8];
        }
        return s;
    };

    struct OutNode {
        std::array<std::uint32_t, 8> cv {};
        std::array<std::uint8_t, 64> blk {};
        std::uint8_t blkLen = 0;
        std::uint64_t counter = 0;
        std::uint32_t flags = 0;
    };

    auto nodeCv = [&](const OutNode& n) {
        const auto s = compress(n.cv, n.blk.data(), n.blkLen, n.counter, n.flags);
        std::array<std::uint32_t, 8> res {};
        std::copy_n(s.begin(), 8, res.begin());
        return res;
    };

    auto makeParent = [&](const std::array<std::uint32_t, 8>& l, const std::array<std::uint32_t, 8>& r) {
        OutNode n;
        n.cv = iv;
        for (std::size_t i = 0; i < 8; ++i) {
            for (int b = 0; b < 4; ++b) {
                n.blk[i * 4 + b] = static_cast<std::uint8_t>((l[i] >> (b * 8)) & 0xFFu);
                n.blk[32 + i * 4 + b] = static_cast<std::uint8_t>((r[i] >> (b * 8)) & 0xFFu);
            }
        }
        n.blkLen = 64;
        n.counter = 0;
        n.flags = kParent;
        return n;
    };

    std::array<std::uint32_t, 8> chunkCv = iv;
    std::uint64_t chunkCounter = 0;
    std::array<std::uint8_t, 64> blk {};
    std::uint8_t blkLen = 0;
    std::uint8_t blocksCompressed = 0;
    std::array<std::array<std::uint32_t, 8>, 54> cvStack {};
    std::size_t stackLen = 0;

    auto pushCv = [&](std::array<std::uint32_t, 8> cv, std::uint64_t totalChunks) {
        while ((totalChunks & 1u) == 0) {
            --stackLen;
            cv = nodeCv(makeParent(cvStack[stackLen], cv));
            totalChunks >>= 1;
        }
        cvStack[stackLen++] = cv;
    };

    std::size_t pos = 0;
    const std::size_t step = std::max<std::size_t>(1, sliceLen);
    while (pos < len) {
        const std::size_t takeSlice = std::min(step, len - pos);
        std::size_t rem = takeSlice;
        const std::uint8_t* p = data + pos;
        while (rem > 0) {
            if (static_cast<std::size_t>(blocksCompressed) * 64u + blkLen == 1024u) {
                OutNode leaf {chunkCv, blk, blkLen, chunkCounter, (blocksCompressed == 0 ? kChunkStart : 0u) | kChunkEnd};
                const std::uint64_t totalChunks = chunkCounter + 1;
                pushCv(nodeCv(leaf), totalChunks);
                chunkCv = iv;
                chunkCounter = totalChunks;
                blk.fill(0);
                blkLen = 0;
                blocksCompressed = 0;
            }
            const std::size_t chunkRem = 1024u - (static_cast<std::size_t>(blocksCompressed) * 64u + blkLen);
            std::size_t takeChunk = std::min(chunkRem, rem);
            while (takeChunk > 0) {
                if (blkLen == 64u) {
                    const auto s = compress(chunkCv, blk.data(), 64u, chunkCounter, blocksCompressed == 0 ? kChunkStart : 0u);
                    std::copy_n(s.begin(), 8, chunkCv.begin());
                    ++blocksCompressed;
                    blk.fill(0);
                    blkLen = 0;
                }
                const std::size_t takeBlk = std::min<std::size_t>(64u - blkLen, takeChunk);
                std::memcpy(blk.data() + blkLen, p, takeBlk);
                blkLen = static_cast<std::uint8_t>(blkLen + takeBlk);
                p += takeBlk;
                rem -= takeBlk;
                takeChunk -= takeBlk;
            }
        }
        pos += takeSlice;
    }

    OutNode out {chunkCv, blk, blkLen, chunkCounter, (blocksCompressed == 0 ? kChunkStart : 0u) | kChunkEnd};
    while (stackLen > 0) {
        --stackLen;
        out = makeParent(cvStack[stackLen], nodeCv(out));
    }
    const auto finalS = compress(out.cv, out.blk.data(), out.blkLen, out.counter, out.flags | kRoot);
    std::array<std::uint8_t, 32> digest {};
    for (std::size_t i = 0; i < 8; ++i) {
        digest[i * 4 + 0] = static_cast<std::uint8_t>(finalS[i] & 0xFFu);
        digest[i * 4 + 1] = static_cast<std::uint8_t>((finalS[i] >> 8) & 0xFFu);
        digest[i * 4 + 2] = static_cast<std::uint8_t>((finalS[i] >> 16) & 0xFFu);
        digest[i * 4 + 3] = static_cast<std::uint8_t>((finalS[i] >> 24) & 0xFFu);
    }
    return digest;
}

} // namespace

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

    void blake3SimdMultiChunkParity()
    {
        const std::array<std::size_t, 13> sizes {
            0u, 1024u, 4096u, 4097u, 8192u, 8193u, 16384u, 16385u, 24576u, 32768u, 32769u, 131072u, 1048577u
        };
        std::vector<std::uint8_t> data(sizes.back());
        std::uint32_t rng = 0x13579BDFu;
        for (std::size_t i = 0; i < data.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            data[i] = static_cast<std::uint8_t>((rng >> 24) ^ (i & 0xFFu));
        }

        for (const std::size_t sz : sizes) {
            const std::uint8_t* ptr = (sz == 0) ? nullptr : data.data();
            const std::size_t sliceLen = (sz <= 32768u) ? 1u : 137u;
            const auto expected = refBlake3Incremental(ptr, sz, sliceLen);
            const auto actual = sds::lossless::blake3_hash(ptr, sz);
            QCOMPARE(actual, expected);
        }

        constexpr std::size_t kBenchBytes = 4u * 1024u * 1024u;
        std::vector<std::uint8_t> benchBuf(kBenchBytes, 0x5Au);
        for (std::size_t i = 0; i < benchBuf.size(); i += 64) {
            benchBuf[i] = static_cast<std::uint8_t>(i >> 6);
        }
        (void)sds::lossless::blake3_hash(benchBuf.data(), benchBuf.size());

        QElapsedTimer timer;
        timer.start();
        std::array<std::uint8_t, 32> digest {};
        constexpr int kIters = 16;
        for (int i = 0; i < kIters; ++i) {
            benchBuf[0] = static_cast<std::uint8_t>(i);
            digest = sds::lossless::blake3_hash(benchBuf.data(), benchBuf.size());
        }
        const double totalMs = static_cast<double>(timer.nsecsElapsed()) / 1e6;
        const double per4MibMs = totalMs / static_cast<double>(kIters);
        const double gbPerSec = (static_cast<double>(kBenchBytes) * kIters) / (totalMs * 1e6);
        QVERIFY(digest[0] != digest[1] || digest[2] != digest[3]);
        qInfo("[Blake3Bench] 4MiB=%.3f ms | throughput=%.2f GB/s", per4MibMs, gbPerSec);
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

    void midStreamResolutionChangeRoundtrip()
    {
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
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;

        SdsLosslessClient client(cfg);
        client.start();

        std::vector<SdsLosslessClient::FramePacket> received;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000 && received.size() < 4) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            SdsLosslessClient::FramePacket pkt;
            if (client.popFrame(pkt, 10)) {
                received.push_back(std::move(pkt));
            }
        }
        client.stop();

        QVERIFY(sawUpgrade);
        QCOMPARE(negotiatedProto, QSsl::TlsV1_3);
        QCOMPARE(received.size(), static_cast<size_t>(4));

        const std::vector<const std::vector<uint8_t>*> expectedFrames = { &f1, &f2, &f3, &f4 };
        const std::vector<std::pair<int, int>> expectedDims = {
            {w1, h1}, {w1, h1}, {w2, h2}, {w2, h2}
        };

        sds::lossless::cpu_decoder_t dec(2);
        for (size_t i = 0; i < 4; ++i) {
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

    void cursorPacketRoundtripAndSdcuLoopback()
    {
        // 1) Pure wire serialize / parse roundtrip + malformed guards
        sds::lossless::cursor_packet_t pkt;
        pkt.flags = sds::lossless::CURSOR_FLAG_VISIBLE | sds::lossless::CURSOR_FLAG_SHAPE;
        pkt.serial = 0xCAFEBABEu;
        pkt.x = -5;
        pkt.y = 300;
        pkt.hot_x = 4;
        pkt.hot_y = 6;
        pkt.width = 16;
        pkt.height = 16;
        pkt.bgra.resize(16u * 16u * 4u, 0xA5u);

        std::vector<uint8_t> sdcuWire;
        QVERIFY(sds::lossless::serialize_cursor_packet(pkt, sdcuWire));
        sds::lossless::cursor_packet_t parsed {};
        QVERIFY(sds::lossless::parse_cursor_packet(sdcuWire.data(), sdcuWire.size(), parsed));
        QCOMPARE(parsed.flags, pkt.flags);
        QCOMPARE(parsed.serial, pkt.serial);
        QCOMPARE(parsed.width, pkt.width);
        QCOMPARE(parsed.height, pkt.height);
        QCOMPARE(parsed.hot_x, pkt.hot_x);
        QCOMPARE(parsed.hot_y, pkt.hot_y);
        QCOMPARE(parsed.bgra, pkt.bgra);

        auto badWire = sdcuWire;
        badWire[20] = 1;
        badWire[21] = 1; // width = 257 > MAX_CURSOR_DIM
        QVERIFY(!sds::lossless::parse_cursor_packet(badWire.data(), badWire.size(), parsed));

        // 2) Loopback: client with clientCursor=true sends set_cursor_mode(1) & receives SDCU + SDLL
        const TestCert hostCert = TestCerts::makeSelfSigned("SDS Cursor Host");
        const TestCert clientCert = TestCerts::makeSelfSigned("SDS Cursor Client");

        QSslConfiguration srvCfg = QSslConfiguration::defaultConfiguration();
        srvCfg.setLocalCertificate(hostCert.cert());
        srvCfg.setPrivateKey(hostCert.key());
        srvCfg.setPeerVerifyMode(QSslSocket::VerifyNone);

        QSslServer server;
        server.setSslConfiguration(srvCfg);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));

        bool sawUpgrade = false;
        bool sawCursorMode1 = false;
        bool sentSdcuAndFrame = false;
        QByteArray rxBuf;

        std::vector<uint8_t> sdllWire;
        {
            const int w = 32;
            const int h = 32;
            std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u, 0x33u);
            sds::lossless::cpu_encoder_t enc(1);
            QVERIFY(enc.encode_frame(bgra.data(), w * 4, w, h, 1, 1000,
                                     sds::lossless::hash_algo_e::crc32c, true, sdllWire));
        }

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
                            if (msg.type == sds::lossless::control_msg_e::set_cursor_mode && msg.arg == 1u) {
                                sawCursorMode1 = true;
                                if (!sentSdcuAndFrame) {
                                    sentSdcuAndFrame = true;
                                    sock->write(reinterpret_cast<const char*>(sdcuWire.data()),
                                                static_cast<qint64>(sdcuWire.size()));
                                    sock->write(reinterpret_cast<const char*>(sdllWire.data()),
                                                static_cast<qint64>(sdllWire.size()));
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
        cfg.hashAlgo = sds::lossless::hash_algo_e::crc32c;
        cfg.clientCursor = true;

        std::atomic_int cursorCallbacks {0};
        SdsLosslessClient client(cfg, {}, [&]() { cursorCallbacks.fetch_add(1); });
        client.start();

        sds::lossless::cursor_packet_t gotCursor {};
        bool gotCursorConn = false;
        bool hasCursor = false;
        SdsLosslessClient::FramePacket gotFrame;
        bool hasFrame = false;

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000 && (!hasCursor || !hasFrame)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (!hasCursor && client.popLatestCursor(gotCursor, gotCursorConn)) {
                hasCursor = true;
            }
            if (!hasFrame && client.popFrame(gotFrame, 10)) {
                hasFrame = true;
            }
        }
        client.stop();

        QVERIFY(sawCursorMode1);
        QVERIFY(cursorCallbacks.load() >= 1);
        QVERIFY(hasCursor);
        QVERIFY(gotCursorConn);
        QCOMPARE(gotCursor.serial, pkt.serial);
        QCOMPARE(gotCursor.bgra, pkt.bgra);
        QVERIFY(hasFrame);
        QCOMPARE(gotFrame.header.frame_id, static_cast<std::uint64_t>(1u));
    }

    void cpuEncoderBench()
    {
        auto makePatternBgra = [](int w, int h, int seed) {
            std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            uint32_t rng = static_cast<uint32_t>(seed * 2654435761u + 17u);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                    if ((x / 32 + y / 32) % 3 == 0) {
                        buf[idx + 0] = 40;
                        buf[idx + 1] = 80;
                        buf[idx + 2] = 120;
                    } else if ((x / 32) % 2 == 0) {
                        const bool fg = ((x + y) % 4) == 0;
                        buf[idx + 0] = fg ? 240 : 12;
                        buf[idx + 1] = fg ? 240 : 14;
                        buf[idx + 2] = fg ? 240 : 18;
                    } else {
                        rng = rng * 1664525u + 1013904223u;
                        buf[idx + 0] = static_cast<uint8_t>(rng >> 24);
                        buf[idx + 1] = static_cast<uint8_t>(rng >> 16);
                        buf[idx + 2] = static_cast<uint8_t>(rng >> 8);
                    }
                    buf[idx + 3] = static_cast<uint8_t>((x ^ y ^ seed) & 0xFF);
                }
            }
            return buf;
        };

        auto stampBlock = [](std::vector<uint8_t>& buf, int w, int bx, int by, int bw, int bh, uint8_t v) {
            const int stride = w * 4;
            for (int y = by; y < by + bh; ++y) {
                uint8_t* row = buf.data() + static_cast<size_t>(y) * stride;
                for (int x = bx; x < bx + bw; ++x) {
                    row[x * 4 + 0] = static_cast<uint8_t>(v + (x & 31));
                    row[x * 4 + 1] = static_cast<uint8_t>(v ^ (y & 31));
                    row[x * 4 + 2] = static_cast<uint8_t>((v + x + y) & 0xFF);
                    row[x * 4 + 3] = 255;
                }
            }
        };

        auto medianMs = [](std::vector<double>& s) -> double {
            std::sort(s.begin(), s.end());
            return s[s.size() / 2];
        };

        struct BenchRes {
            const char* label;
            int w;
            int h;
            int timed;
        };
        const std::array<BenchRes, 2> resolutions {{
            {"1080p", 1920, 1080, 7},
            {"4K", 3840, 2160, 5},
        }};

        for (const auto& res : resolutions) {
            const int w = res.w;
            const int h = res.h;
            const int stride = w * 4;
            const int kWarmup = 2;
            const int kTotal = kWarmup + res.timed;

            const auto base = makePatternBgra(w, h, 11);
            const auto alt = makePatternBgra(w, h, 37);

            auto scrolled = base;
            for (int y = 0; y < h - 40; ++y) {
                std::memcpy(
                    scrolled.data() + static_cast<size_t>(y) * stride,
                    base.data() + static_cast<size_t>(y + 40) * stride,
                    static_cast<size_t>(stride)
                );
            }
            stampBlock(scrolled, w, 0, h - 40, w, 40, 77);

            sds::lossless::cpu_encoder_t enc(0);
            sds::lossless::cpu_decoder_t dec(0);
            uint64_t fid = 1;

            auto verifyAllPackets = [&](const std::vector<std::vector<uint8_t>>& pkts,
                                        const std::vector<uint8_t>& expectedFinal) {
                for (const auto& p : pkts) {
                    sds::lossless::decode_stats_t dstats {};
                    QVERIFY(dec.decode_frame(p.data(), p.size(), true, nullptr, &dstats));
                    QVERIFY(dstats.hash_verified);
                    QVERIFY(dstats.hash_matched);
                }
                const uint8_t* out = dec.current_bgra();
                QVERIFY(out != nullptr);
                for (int y = 0; y < h; y += 29) {
                    const uint8_t* ro = out + static_cast<size_t>(y) * dec.stride();
                    const uint8_t* re = expectedFinal.data() + static_cast<size_t>(y) * stride;
                    for (int x = 0; x < w; x += 23) {
                        QCOMPARE(ro[x * 4 + 0], re[x * 4 + 0]);
                        QCOMPARE(ro[x * 4 + 1], re[x * 4 + 1]);
                        QCOMPARE(ro[x * 4 + 2], re[x * 4 + 2]);
                    }
                }
            };

            // 1) Keyframe
            std::vector<double> kfTimes;
            std::vector<std::vector<uint8_t>> pkts(kTotal);
            for (int i = 0; i < kTotal; ++i) {
                const uint64_t id = fid++;
                QElapsedTimer t;
                t.start();
                QVERIFY(enc.encode_frame(base.data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, true, pkts[i], nullptr));
                const double ms = static_cast<double>(t.nsecsElapsed()) / 1e6;
                if (i >= kWarmup) kfTimes.push_back(ms);
            }
            verifyAllPackets(pkts, base);

            // 2) Static frame
            std::vector<double> staticTimes;
            for (int i = 0; i < kTotal; ++i) {
                const uint64_t id = fid++;
                QElapsedTimer t;
                t.start();
                QVERIFY(enc.encode_frame(base.data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, false, pkts[i], nullptr));
                const double ms = static_cast<double>(t.nsecsElapsed()) / 1e6;
                if (i >= kWarmup) staticTimes.push_back(ms);
            }
            verifyAllPackets(pkts, base);

            // 3) Cursor-only (24x24 moving each iteration)
            std::vector<double> cursorTimes;
            std::vector<uint8_t> work = base;
            for (int i = 0; i < kTotal; ++i) {
                work = base;
                const int cx = 128 + ((i * 64) % 512);
                const int cy = 120 + ((i * 64) % 512);
                stampBlock(work, w, cx, cy, 24, 24, static_cast<uint8_t>(50 + i));
                const uint64_t id = fid++;
                QElapsedTimer t;
                t.start();
                QVERIFY(enc.encode_frame(work.data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, false, pkts[i], nullptr));
                const double ms = static_cast<double>(t.nsecsElapsed()) / 1e6;
                if (i >= kWarmup) cursorTimes.push_back(ms);
            }
            verifyAllPackets(pkts, work);

            // Re-sync to base before 64-tile block
            {
                std::vector<uint8_t> syncPkt;
                const uint64_t id = fid++;
                QVERIFY(enc.encode_frame(base.data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, true, syncPkt, nullptr));
                QVERIFY(dec.decode_frame(syncPkt.data(), syncPkt.size(), true, nullptr, nullptr));
            }

            // 4) 64-tile block (256x256 at 256,256)
            std::vector<double> block64Times;
            for (int i = 0; i < kTotal; ++i) {
                work = base;
                stampBlock(work, w, 256, 256, 256, 256, static_cast<uint8_t>(100 + i));
                const uint64_t id = fid++;
                QElapsedTimer t;
                t.start();
                QVERIFY(enc.encode_frame(work.data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, false, pkts[i], nullptr));
                const double ms = static_cast<double>(t.nsecsElapsed()) / 1e6;
                if (i >= kWarmup) block64Times.push_back(ms);
            }
            verifyAllPackets(pkts, work);

            // 5) Full-screen change (alternating alt <-> base)
            std::vector<double> fullTimes;
            const std::vector<uint8_t>* lastFull = &base;
            for (int i = 0; i < kTotal; ++i) {
                lastFull = (i % 2 == 0) ? &alt : &base;
                const uint64_t id = fid++;
                QElapsedTimer t;
                t.start();
                QVERIFY(enc.encode_frame(lastFull->data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, false, pkts[i], nullptr));
                const double ms = static_cast<double>(t.nsecsElapsed()) / 1e6;
                if (i >= kWarmup) fullTimes.push_back(ms);
            }
            verifyAllPackets(pkts, *lastFull);

            // Re-sync to base before scroll
            {
                std::vector<uint8_t> syncPkt;
                const uint64_t id = fid++;
                QVERIFY(enc.encode_frame(base.data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, true, syncPkt, nullptr));
                QVERIFY(dec.decode_frame(syncPkt.data(), syncPkt.size(), true, nullptr, nullptr));
            }

            // 6) 40-row scroll alternating with base
            std::vector<double> scrollTimes;
            const std::vector<uint8_t>* lastScroll = &base;
            for (int i = 0; i < kTotal; ++i) {
                lastScroll = (i % 2 == 0) ? &scrolled : &base;
                const uint64_t id = fid++;
                QElapsedTimer t;
                t.start();
                QVERIFY(enc.encode_frame(lastScroll->data(), stride, w, h, id, id * 16666,
                                         sds::lossless::hash_algo_e::crc32c, false, pkts[i], nullptr));
                const double ms = static_cast<double>(t.nsecsElapsed()) / 1e6;
                if (i >= kWarmup) scrollTimes.push_back(ms);
            }
            verifyAllPackets(pkts, *lastScroll);

            qInfo("[CpuEncodeBench] %s: keyframe=%.2f ms | static=%.2f ms | cursor2t=%.2f ms | block64t=%.2f ms | full=%.2f ms | scroll40=%.2f ms",
                  res.label,
                  medianMs(kfTimes),
                  medianMs(staticTimes),
                  medianMs(cursorTimes),
                  medianMs(block64Times),
                  medianMs(fullTimes),
                  medianMs(scrollTimes));
        }
    }
};

int runLosslessCodecTests(int argc, char** argv)
{
    LosslessCodecTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_lossless_codec.moc"
