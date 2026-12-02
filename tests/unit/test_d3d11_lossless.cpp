// Q_OS_WIN32 is not defined until a Qt header is included, so this prologue must
// test the compiler macro; otherwise <windows.h> (pulled in through QtTest)
// defines min()/max() macros that break std::max(...) below.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include <QtTest>

#include "streaming/video/lossless_codec.h"
#include "streaming/video/lossless_d3d11_hlsl.h"
#include "streaming/video/lossless_hash.h"
#include "test_d3d11_lossless.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#ifdef Q_OS_WIN32
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;
#endif

namespace {

#ifdef Q_OS_WIN32

using sds::lossless::d3d11_hlsl::D3DDecodeParams;
using sds::lossless::d3d11_hlsl::D3DDirtyTileDesc;
using sds::lossless::d3d11_hlsl::kHlslDecodeSource;

class HeadlessD3D11Decoder
{
public:
    enum class InitResult {
        Ok,
        CompileFailed,
        NoDevice,
    };

    InitResult init(QString* outReason = nullptr, bool* outUsingWarp = nullptr)
    {
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL achieved {};
        bool usingWarp = false;

        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            levels, 1, D3D11_SDK_VERSION,
            &m_Device, &achieved, &m_Ctx);
        if (FAILED(hr)) {
            usingWarp = true;
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                levels, 1, D3D11_SDK_VERSION,
                &m_Device, &achieved, &m_Ctx);
        }
        if (FAILED(hr) || !m_Device || !m_Ctx) {
            if (outReason) *outReason = QStringLiteral("No D3D11 hardware or WARP device available");
            return InitResult::NoDevice;
        }
        if (outUsingWarp) *outUsingWarp = usingWarp;

        auto compileCS = [&](const char* entry, ComPtr<ID3D11ComputeShader>& out) -> bool {
            ComPtr<ID3DBlob> blob, err;
            const HRESULT chr = D3DCompile(
                kHlslDecodeSource, std::strlen(kHlslDecodeSource),
                "sds_lossless_decode.hlsl", nullptr, nullptr,
                entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                &blob, &err);
            if (FAILED(chr) || !blob) {
                if (outReason) {
                    *outReason = QStringLiteral("D3DCompile(%1) failed: %2")
                        .arg(QString::fromLatin1(entry))
                        .arg(err ? QString::fromLatin1(static_cast<const char*>(err->GetBufferPointer()))
                                 : QStringLiteral("unknown"));
                }
                return false;
            }
            if (FAILED(m_Device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out))) {
                if (outReason) {
                    *outReason = QStringLiteral("CreateComputeShader(%1) failed").arg(QString::fromLatin1(entry));
                }
                return false;
            }
            return true;
        };

        if (!compileCS("cs_copy_rects", m_CsCopyRects) ||
            !compileCS("cs_decode_tiles", m_CsDecodeTiles) ||
            !compileCS("cs_crc32c_rows", m_CsCrc32c)) {
            return InitResult::CompileFailed;
        }

        D3D11_BUFFER_DESC cbd {};
        cbd.ByteWidth = sizeof(D3DDecodeParams);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_Device->CreateBuffer(&cbd, nullptr, &m_CbParams))) {
            if (outReason) *outReason = QStringLiteral("CreateBuffer(cbParams) failed");
            return InitResult::NoDevice;
        }

        std::array<std::uint32_t, 256> tbl {};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
            tbl[i] = c;
        }
        D3D11_BUFFER_DESC tbd {};
        tbd.ByteWidth = sizeof(tbl);
        tbd.Usage = D3D11_USAGE_IMMUTABLE;
        tbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        tbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        tbd.StructureByteStride = sizeof(std::uint32_t);
        D3D11_SUBRESOURCE_DATA tid {};
        tid.pSysMem = tbl.data();
        if (FAILED(m_Device->CreateBuffer(&tbd, &tid, &m_CrcTableBuf))) {
            if (outReason) *outReason = QStringLiteral("CreateBuffer(crcTable) failed");
            return InitResult::NoDevice;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC tsrvd {};
        tsrvd.Format = DXGI_FORMAT_UNKNOWN;
        tsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        tsrvd.Buffer.NumElements = 256;
        if (FAILED(m_Device->CreateShaderResourceView(m_CrcTableBuf.Get(), &tsrvd, &m_CrcTableSrv))) {
            if (outReason) *outReason = QStringLiteral("CreateShaderResourceView(crcTable) failed");
            return InitResult::NoDevice;
        }

        return InitResult::Ok;
    }

    bool decode(const std::vector<std::uint8_t>& packet,
                std::vector<std::uint8_t>& outBgra,
                sds::lossless::frame_header_t& outHdr,
                bool& outHashOk)
    {
        sds::lossless::parsed_frame_t parsed;
        if (!sds::lossless::parse_frame_packet(packet.data(), packet.size(), parsed)) return false;
        outHdr = parsed.header;

        const bool isKey = (outHdr.flags & sds::lossless::FLAG_KEYFRAME) != 0;
        const int w = outHdr.width;
        const int h = outHdr.height;
        if (!isKey && (!m_HasPrev || w != m_W || h != m_H)) return false;

        const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const std::size_t totalTiles = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
        if (isKey && (parsed.header.copy_rect_count != 0 || parsed.header.dirty_tile_count != totalTiles)) return false;

        std::vector<sds::lossless::gpu_tile_desc_t> descs;
        if (!sds::lossless::build_dirty_tile_descs(parsed, packet.data(), descs)) return false;
        if (isKey) {
            for (const auto& d : descs) {
                if (d.mode == static_cast<std::uint32_t>(sds::lossless::tile_mode_e::ycocgr_temporal_rice)) return false;
            }
        }

        const std::size_t frameBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        if (frameBytes > m_CapFrameBytes) {
            m_CapFrameBytes = 0;
            m_HasPrev = false;
            m_PrevBuf.Reset();
            m_PrevSrv.Reset();
            m_CurrBuf.Reset();
            m_CurrUav.Reset();
            m_ReadbackStaging.Reset();

            D3D11_BUFFER_DESC bd {};
            bd.ByteWidth = static_cast<UINT>(frameBytes);
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = 4;
            if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_PrevBuf)) ||
                FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_CurrBuf)) ||
                FAILED(m_Device->CreateShaderResourceView(m_PrevBuf.Get(), nullptr, &m_PrevSrv)) ||
                FAILED(m_Device->CreateUnorderedAccessView(m_CurrBuf.Get(), nullptr, &m_CurrUav))) {
                return false;
            }
            bd.Usage = D3D11_USAGE_STAGING;
            bd.BindFlags = 0;
            bd.MiscFlags = 0;
            bd.StructureByteStride = 0;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_ReadbackStaging))) {
                return false;
            }
            m_CapFrameBytes = frameBytes;
        }

        const std::size_t alignedPkt = (packet.size() + 15u) & ~std::size_t(15u);
        if (alignedPkt > m_CapPacketBytes) {
            m_CapPacketBytes = 0;
            m_PacketBuf.Reset();
            m_PacketSrv.Reset();

            D3D11_BUFFER_DESC bd {};
            bd.ByteWidth = static_cast<UINT>(alignedPkt);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
            if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_PacketBuf))) {
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
            sd.Format = DXGI_FORMAT_R32_TYPELESS;
            sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
            sd.BufferEx.NumElements = static_cast<UINT>(alignedPkt / 4u);
            sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
            if (FAILED(m_Device->CreateShaderResourceView(m_PacketBuf.Get(), &sd, &m_PacketSrv))) {
                return false;
            }
            m_CapPacketBytes = alignedPkt;
        }

        const std::size_t descBytes = std::max<std::size_t>(descs.size(), 1) * sizeof(D3DDirtyTileDesc);
        if (descBytes > m_CapDescBytes) {
            m_CapDescBytes = 0;
            m_TileDescBuf.Reset();
            m_TileDescSrv.Reset();

            D3D11_BUFFER_DESC bd {};
            bd.ByteWidth = static_cast<UINT>(descBytes);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = sizeof(D3DDirtyTileDesc);
            if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_TileDescBuf)) ||
                FAILED(m_Device->CreateShaderResourceView(m_TileDescBuf.Get(), nullptr, &m_TileDescSrv))) {
                return false;
            }
            m_CapDescBytes = descBytes;
        }

        const std::size_t rowBytes = static_cast<std::size_t>(h) * sizeof(std::uint32_t);
        if (rowBytes > m_CapRowBytes) {
            m_CapRowBytes = 0;
            m_RowCrcBuf.Reset();
            m_RowCrcUav.Reset();
            m_RowCrcStaging.Reset();

            D3D11_BUFFER_DESC bd {};
            bd.ByteWidth = static_cast<UINT>(rowBytes);
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = sizeof(std::uint32_t);
            if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_RowCrcBuf)) ||
                FAILED(m_Device->CreateUnorderedAccessView(m_RowCrcBuf.Get(), nullptr, &m_RowCrcUav))) {
                return false;
            }
            bd.Usage = D3D11_USAGE_STAGING;
            bd.BindFlags = 0;
            bd.MiscFlags = 0;
            bd.StructureByteStride = 0;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_RowCrcStaging))) {
                return false;
            }
            m_CapRowBytes = rowBytes;
        }

        D3D11_MAPPED_SUBRESOURCE ms {};
        if (FAILED(m_Ctx->Map(m_PacketBuf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            return false;
        }
        std::memcpy(ms.pData, packet.data(), packet.size());
        m_Ctx->Unmap(m_PacketBuf.Get(), 0);

        if (!descs.empty()) {
            if (FAILED(m_Ctx->Map(m_TileDescBuf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
                return false;
            }
            std::memcpy(ms.pData, descs.data(), descs.size() * sizeof(sds::lossless::gpu_tile_desc_t));
            m_Ctx->Unmap(m_TileDescBuf.Get(), 0);
        }

        if (FAILED(m_Ctx->Map(m_CbParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            return false;
        }
        auto* cp = static_cast<D3DDecodeParams*>(ms.pData);
        std::memset(cp, 0, sizeof(*cp));
        cp->width = outHdr.width;
        cp->height = outHdr.height;
        cp->copy_rect_count = static_cast<std::uint32_t>(std::min<std::size_t>(parsed.copy_rects.size(), sds::lossless::MAX_COPY_RECTS));
        cp->dirty_tile_count = static_cast<std::uint32_t>(descs.size());
        for (std::uint32_t i = 0; i < cp->copy_rect_count; ++i) {
            cp->copy_rects[i] = { parsed.copy_rects[i].src_x, parsed.copy_rects[i].src_y,
                                  parsed.copy_rects[i].dst_x, parsed.copy_rects[i].dst_y,
                                  parsed.copy_rects[i].w, parsed.copy_rects[i].h, 0, 0 };
        }
        m_Ctx->Unmap(m_CbParams.Get(), 0);

        ID3D11ShaderResourceView* srvs[4] = { m_PacketSrv.Get(), m_TileDescSrv.Get(), m_PrevSrv.Get(), m_CrcTableSrv.Get() };
        ID3D11UnorderedAccessView* uavs[3] = { m_CurrUav.Get(), m_RowCrcUav.Get(), nullptr };
        m_Ctx->CSSetConstantBuffers(0, 1, m_CbParams.GetAddressOf());
        m_Ctx->CSSetShaderResources(0, 4, srvs);
        m_Ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);

        if (!isKey) {
            m_Ctx->CSSetShader(m_CsCopyRects.Get(), nullptr, 0);
            m_Ctx->Dispatch((static_cast<UINT>(w) + 15u) / 16u, (static_cast<UINT>(h) + 15u) / 16u, 1u);
        }
        if (!descs.empty()) {
            const UINT gx = static_cast<UINT>(std::min<std::size_t>(descs.size(), 256u));
            const UINT gy = static_cast<UINT>((descs.size() + 255u) / 256u);
            m_Ctx->CSSetShader(m_CsDecodeTiles.Get(), nullptr, 0);
            m_Ctx->Dispatch(gx, gy, 1u);
        }
        if (outHdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            m_Ctx->CSSetShader(m_CsCrc32c.Get(), nullptr, 0);
            m_Ctx->Dispatch((static_cast<UINT>(h) + 63u) / 64u, 1u, 1u);
        }

        ID3D11UnorderedAccessView* nullU[3] = { nullptr, nullptr, nullptr };
        ID3D11ShaderResourceView* nullS[4] = { nullptr, nullptr, nullptr, nullptr };
        m_Ctx->CSSetUnorderedAccessViews(0, 3, nullU, nullptr);
        m_Ctx->CSSetShaderResources(0, 4, nullS);

        m_Ctx->CopyResource(m_ReadbackStaging.Get(), m_CurrBuf.Get());
        D3D11_MAPPED_SUBRESOURCE bms {};
        if (FAILED(m_Ctx->Map(m_ReadbackStaging.Get(), 0, D3D11_MAP_READ, 0, &bms))) {
            return false;
        }
        outBgra.resize(frameBytes);
        std::memcpy(outBgra.data(), bms.pData, frameBytes);
        m_Ctx->Unmap(m_ReadbackStaging.Get(), 0);

        outHashOk = true;
        if (outHdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            m_Ctx->CopyResource(m_RowCrcStaging.Get(), m_RowCrcBuf.Get());
            D3D11_MAPPED_SUBRESOURCE rms {};
            if (FAILED(m_Ctx->Map(m_RowCrcStaging.Get(), 0, D3D11_MAP_READ, 0, &rms))) {
                return false;
            }
            const auto* rowCrcs = static_cast<const std::uint32_t*>(rms.pData);
            std::uint32_t combined = rowCrcs[0];
            for (int y = 1; y < h; ++y) {
                combined = sds::lossless::crc32c_combine(combined, rowCrcs[y], static_cast<std::uint64_t>(w) * 3ULL);
            }
            m_Ctx->Unmap(m_RowCrcStaging.Get(), 0);
            const std::uint32_t expected =
                static_cast<std::uint32_t>(outHdr.frame_hash[0]) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[1]) << 8) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[2]) << 16) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[3]) << 24);
            outHashOk = (combined == expected);
        } else if (outHdr.hash_algo == sds::lossless::hash_algo_e::blake3) {
            const auto b3 = sds::lossless::blake3_rgb24_from_bgra(outBgra.data(), w * 4, w, h);
            outHashOk = (b3 == outHdr.frame_hash);
        }

        m_Ctx->CopyResource(m_PrevBuf.Get(), m_CurrBuf.Get());
        m_W = w;
        m_H = h;
        m_HasPrev = true;
        return true;
    }

private:
    ComPtr<ID3D11Device> m_Device;
    ComPtr<ID3D11DeviceContext> m_Ctx;
    ComPtr<ID3D11ComputeShader> m_CsCopyRects;
    ComPtr<ID3D11ComputeShader> m_CsDecodeTiles;
    ComPtr<ID3D11ComputeShader> m_CsCrc32c;

    ComPtr<ID3D11Buffer> m_CbParams;
    ComPtr<ID3D11Buffer> m_CrcTableBuf;
    ComPtr<ID3D11ShaderResourceView> m_CrcTableSrv;

    ComPtr<ID3D11Buffer> m_PrevBuf;
    ComPtr<ID3D11ShaderResourceView> m_PrevSrv;
    ComPtr<ID3D11Buffer> m_CurrBuf;
    ComPtr<ID3D11UnorderedAccessView> m_CurrUav;
    ComPtr<ID3D11Buffer> m_ReadbackStaging;

    ComPtr<ID3D11Buffer> m_PacketBuf;
    ComPtr<ID3D11ShaderResourceView> m_PacketSrv;
    ComPtr<ID3D11Buffer> m_TileDescBuf;
    ComPtr<ID3D11ShaderResourceView> m_TileDescSrv;

    ComPtr<ID3D11Buffer> m_RowCrcBuf;
    ComPtr<ID3D11UnorderedAccessView> m_RowCrcUav;
    ComPtr<ID3D11Buffer> m_RowCrcStaging;

    std::size_t m_CapFrameBytes = 0;
    std::size_t m_CapPacketBytes = 0;
    std::size_t m_CapDescBytes = 0;
    std::size_t m_CapRowBytes = 0;
    int m_W = 0;
    int m_H = 0;
    bool m_HasPrev = false;
};

std::vector<std::uint8_t> makeRichDesktopBgra(int w, int h, int seed)
{
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
            std::uint8_t r = 0, g = 0, b = 0;
            if (y < h / 4) {
                r = 24; g = 42; b = 70;
            } else if (y < h / 2) {
                const int col = ((x / 7) ^ (y / 5) ^ seed) & 7;
                r = static_cast<std::uint8_t>((col & 1) ? 230 : 30);
                g = static_cast<std::uint8_t>((col & 2) ? 220 : 40);
                b = static_cast<std::uint8_t>((col & 4) ? 245 : 35);
            } else if (y < (h * 3) / 4) {
                r = static_cast<std::uint8_t>((x * 255) / std::max(w - 1, 1));
                g = static_cast<std::uint8_t>((y * 255) / std::max(h - 1, 1));
                b = static_cast<std::uint8_t>(((x + y + seed * 13) * 3) & 0xFF);
            } else {
                std::uint32_t v = static_cast<std::uint32_t>(x * 73856093u) ^
                                  static_cast<std::uint32_t>(y * 19349663u) ^
                                  static_cast<std::uint32_t>(seed * 83492791u);
                v ^= (v >> 13); v *= 0x5bd1e995u;
                r = static_cast<std::uint8_t>(v & 0xFFu);
                g = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
                b = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            }
            buf[idx + 0] = b;
            buf[idx + 1] = g;
            buf[idx + 2] = r;
            buf[idx + 3] = static_cast<std::uint8_t>((x + y + seed) & 0xFF);
        }
    }
    return buf;
}

void assertRgb24Match(const std::vector<std::uint8_t>& actual, int aStride,
                      const std::vector<std::uint8_t>& expected, int eStride, int w, int h)
{
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* ra = actual.data() + static_cast<std::size_t>(y) * aStride;
        const std::uint8_t* re = expected.data() + static_cast<std::size_t>(y) * eStride;
        for (int x = 0; x < w; ++x) {
            if (ra[x * 4 + 0] != re[x * 4 + 0] ||
                ra[x * 4 + 1] != re[x * 4 + 1] ||
                ra[x * 4 + 2] != re[x * 4 + 2]) {
                QFAIL(qPrintable(QString("RGB24 mismatch at (%1,%2)").arg(x).arg(y)));
            }
        }
    }
}

#endif // Q_OS_WIN32

} // namespace

class D3D11LosslessTest : public QObject
{
    Q_OBJECT

private slots:
    void d3d11GpuComputeDecodeParity()
    {
#ifndef Q_OS_WIN32
        QSKIP("D3D11 compute test requires Windows");
#else
        HeadlessD3D11Decoder gpuDec;
        QString reason;
        bool usingWarp = false;
        const auto initRes = gpuDec.init(&reason, &usingWarp);
        if (initRes == HeadlessD3D11Decoder::InitResult::CompileFailed) {
            QFAIL(qPrintable(reason));
        } else if (initRes != HeadlessD3D11Decoder::InitResult::Ok) {
            QSKIP(qPrintable(reason));
        }
        qInfo("D3D11 compute device initialized (%s)", usingWarp ? "WARP" : "HARDWARE");

        sds::lossless::cpu_encoder_t cpuEnc(2);
        sds::lossless::cpu_decoder_t cpuDec(2);

        const int w = 1366, h = 768;
        const int stride = w * 4;

        std::vector<std::uint8_t> f1 = makeRichDesktopBgra(w, h, 1);

        // f2: identical RGB with scrambled alpha -> 0 dirty tiles
        std::vector<std::uint8_t> f2 = f1;
        for (std::size_t i = 3; i < f2.size(); i += 4) {
            f2[i] ^= 0x5Au;
        }

        // f3: scroll up by 64 rows + new bottom strip
        std::vector<std::uint8_t> f3 = f1;
        for (int y = 0; y < h - 64; ++y) {
            std::memcpy(f3.data() + static_cast<std::size_t>(y) * stride,
                        f1.data() + static_cast<std::size_t>(y + 64) * stride, stride);
        }
        for (int y = h - 64; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                f3[idx + 0] = static_cast<std::uint8_t>(x & 0xFF);
                f3[idx + 1] = static_cast<std::uint8_t>((y * 3) & 0xFF);
                f3[idx + 2] = static_cast<std::uint8_t>(((x ^ y) + 42) & 0xFF);
                f3[idx + 3] = 255;
            }
        }

        // f4: scroll down by 48 rows + BLAKE3 hash
        std::vector<std::uint8_t> f4 = f3;
        for (int y = h - 1; y >= 48; --y) {
            std::memcpy(f4.data() + static_cast<std::size_t>(y) * stride,
                        f3.data() + static_cast<std::size_t>(y - 48) * stride, stride);
        }
        std::vector<std::uint8_t> extra = makeRichDesktopBgra(w, 48, 9);
        std::memcpy(f4.data(), extra.data(), extra.size());

        // f5: non-scrolled subtle +1 delta on a high-entropy noise tile to exercise ycocgr_temporal_rice
        std::vector<std::uint8_t> f5 = f4;
        for (int y = 640; y < 672; ++y) {
            for (int x = 0; x < 32; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                f5[idx + 0] = static_cast<std::uint8_t>((f5[idx + 0] + 1u) & 0xFFu);
            }
        }

        const std::vector<std::vector<std::uint8_t>*> frames = { &f1, &f2, &f3, &f4, &f5 };
        const std::array<sds::lossless::hash_algo_e, 5> algos = {
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::blake3,
            sds::lossless::hash_algo_e::crc32c
        };

        bool sawSolid = false;
        bool sawPalette = false;
        bool sawMedRice = false;
        bool sawTemporalRice = false;
        bool sawRaw = false;

        for (std::size_t fi = 0; fi < frames.size(); ++fi) {
            const auto& frame = *frames[fi];
            const bool key = (fi == 0);
            std::vector<std::uint8_t> pkt;
            sds::lossless::encode_stats_t eStats {};

            QVERIFY(cpuEnc.encode_frame(frame.data(), stride, w, h, fi + 1, (fi + 1) * 16666,
                                        algos[fi], key, pkt, &eStats));

            if (fi == 1) {
                QCOMPARE(eStats.dirty_tiles, 0u);
            } else if (fi == 2 || fi == 3) {
                QVERIFY(eStats.copy_rects >= 1u);
            }

            sawSolid = sawSolid || eStats.solid_tiles > 0;
            sawPalette = sawPalette || eStats.palette_tiles > 0;
            sawMedRice = sawMedRice || eStats.med_rice_tiles > 0;
            sawTemporalRice = sawTemporalRice || eStats.temporal_rice_tiles > 0;
            sawRaw = sawRaw || eStats.raw_tiles > 0;

            sds::lossless::decode_stats_t cpuStats {};
            QVERIFY(cpuDec.decode_frame(pkt.data(), pkt.size(), true, nullptr, &cpuStats));
            QVERIFY(cpuStats.hash_verified);
            QVERIFY(cpuStats.hash_matched);

            std::vector<std::uint8_t> gpuOut;
            sds::lossless::frame_header_t gpuHdr {};
            bool gpuHashOk = false;
            QVERIFY(gpuDec.decode(pkt, gpuOut, gpuHdr, gpuHashOk));
            QVERIFY(gpuHashOk);

            std::vector<std::uint8_t> cpuOut(
                cpuDec.current_bgra(),
                cpuDec.current_bgra() + static_cast<std::size_t>(cpuDec.stride()) * h);
            assertRgb24Match(gpuOut, stride, cpuOut, cpuDec.stride(), w, h);
            assertRgb24Match(gpuOut, stride, frame, stride, w, h);
        }

        QVERIFY(sawSolid);
        QVERIFY(sawPalette);
        QVERIFY(sawMedRice);
        QVERIFY(sawTemporalRice);
        QVERIFY(sawRaw);
#endif
    }

    void malformedKeyframeRejected()
    {
#ifndef Q_OS_WIN32
        QSKIP("D3D11 compute test requires Windows");
#else
        HeadlessD3D11Decoder gpuDec;
        QString reason;
        const auto initRes = gpuDec.init(&reason);
        if (initRes == HeadlessD3D11Decoder::InitResult::CompileFailed) {
            QFAIL(qPrintable(reason));
        } else if (initRes != HeadlessD3D11Decoder::InitResult::Ok) {
            QSKIP(qPrintable(reason));
        }

        const int w = 128, h = 96;
        const int stride = w * 4;
        std::vector<std::uint8_t> f1(static_cast<std::size_t>(stride) * h, 0x20);
        std::vector<std::uint8_t> f2 = f1;
        f2[0] = 0xEE; f2[1] = 0x11; f2[2] = 0x44;

        sds::lossless::cpu_encoder_t cpuEnc(1);
        std::vector<std::uint8_t> kPkt, dPkt;
        QVERIFY(cpuEnc.encode_frame(f1.data(), stride, w, h, 1, 1000,
                                    sds::lossless::hash_algo_e::crc32c, true, kPkt));
        QVERIFY(cpuEnc.encode_frame(f2.data(), stride, w, h, 2, 2000,
                                    sds::lossless::hash_algo_e::crc32c, false, dPkt));
        QVERIFY(dPkt.size() >= sds::lossless::HEADER_SIZE);
        dPkt[6] |= static_cast<std::uint8_t>(sds::lossless::FLAG_KEYFRAME & 0xFFu);

        std::vector<std::uint8_t> out;
        sds::lossless::frame_header_t hdr {};
        bool hashOk = false;
        QVERIFY(!gpuDec.decode(dPkt, out, hdr, hashOk));
#endif
    }
};

int runD3d11LosslessTests(int argc, char** argv)
{
    D3D11LosslessTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_d3d11_lossless.moc"
