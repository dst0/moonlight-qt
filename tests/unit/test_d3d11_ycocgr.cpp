#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include <QtTest>

#include "streaming/video/packed444_layout.h"
#include "streaming/video/packed444_d3d11_hlsl.h"
#include "test_d3d11_ycocgr.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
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

inline int floorDiv2(int v)
{
    return (v >= 0) ? (v >> 1) : -((-v + 1) >> 1);
}

struct Packed10Sample
{
    uint16_t y10;
    uint16_t co10;
    uint16_t cg10;
};

Packed10Sample encodeYCoCgR10(uint8_t r, uint8_t g, uint8_t b)
{
    const int co = static_cast<int>(r) - static_cast<int>(b);
    const int t = static_cast<int>(b) + floorDiv2(co);
    const int cg = static_cast<int>(g) - t;
    const int y = t + floorDiv2(cg);

    return Packed10Sample{
        static_cast<uint16_t>(y * 4),
        static_cast<uint16_t>(512 + co * 2),
        static_cast<uint16_t>(512 + cg * 2),
    };
}

std::vector<uint8_t> buildTestChartRGBA(int width, int height)
{
    std::vector<uint8_t> img(static_cast<size_t>(width) * height * 4);
    auto setPixel = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
        if (x < 0 || x >= width || y < 0 || y >= height) {
            return;
        }
        const size_t idx = (static_cast<size_t>(y) * width + x) * 4;
        img[idx + 0] = r;
        img[idx + 1] = g;
        img[idx + 2] = b;
        img[idx + 3] = 255;
    };

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const uint8_t r = static_cast<uint8_t>((x * 255) / std::max(1, width - 1));
            const uint8_t g = static_cast<uint8_t>((y * 255) / std::max(1, height - 1));
            const uint8_t b = static_cast<uint8_t>(((x * 3 + y * 5) & 0xFF));
            setPixel(x, y, r, g, b);
        }
    }

    // 1px lines across CTU-64 and splitX boundaries
    const int splitX = (width + 1) / 2;
    for (int x = 0; x < width; ++x) {
        setPixel(x, 0, 0xFF, 0x20, 0x20);
        setPixel(x, 63, 0x20, 0xFF, 0x20);
        setPixel(x, 64, 0x30, 0x90, 0xFF);
        setPixel(x, height - 1, 0xFF, 0x00, 0xFF);
    }
    for (int y = 0; y < height; ++y) {
        setPixel(0, y, 0x00, 0xFF, 0xFF);
        setPixel(63, y, 0xFF, 0x80, 0x00);
        setPixel(64, y, 0x80, 0x00, 0xFF);
        setPixel(splitX - 1, y, 0xFF, 0x20, 0x20);
        setPixel(splitX, y, 0x20, 0xFF, 0x20);
        setPixel(width - 1, y, 0xFF, 0xFF, 0x00);
    }

    // Exact corner markers
    setPixel(0, 0, 0, 0, 0);
    setPixel(width - 1, 0, 255, 255, 255);
    setPixel(0, height - 1, 255, 0, 0);
    setPixel(width - 1, height - 1, 0, 0, 255);
    return img;
}

std::vector<uint16_t> packLayoutA1P010Buffer(const std::vector<uint8_t>& rgba,
                                             const PackedYCoCgRLayout& layout)
{
    // P010 subresource buffer: encH luma rows followed by encH/2 chroma rows (each encW uint16_t)
    const size_t totalRows = static_cast<size_t>(layout.encH) + static_cast<size_t>(layout.encH / 2);
    std::vector<uint16_t> buf(totalRows * static_cast<size_t>(layout.encW), 0x8000u);

    for (int y = 0; y < layout.logicalH; ++y) {
        for (int x = 0; x < layout.logicalW; ++x) {
            const size_t srcIdx = (static_cast<size_t>(y) * layout.logicalW + x) * 4;
            const Packed10Sample s = encodeYCoCgR10(rgba[srcIdx + 0], rgba[srcIdx + 1], rgba[srcIdx + 2]);

            buf[static_cast<size_t>(y) * layout.encW + x] = static_cast<uint16_t>(s.y10 << 6);
            buf[static_cast<size_t>(layout.tileH + y) * layout.encW + x] = static_cast<uint16_t>(s.co10 << 6);
            if (x < layout.splitX) {
                buf[static_cast<size_t>(y) * layout.encW + (layout.tileW + x)] = static_cast<uint16_t>(s.cg10 << 6);
            }
            else {
                buf[static_cast<size_t>(layout.tileH + y) * layout.encW + (layout.tileW + (x - layout.splitX))] =
                    static_cast<uint16_t>(s.cg10 << 6);
            }
        }
    }

    return buf;
}

struct Vertex
{
    float x, y, u, v;
};

constexpr const char* kVertexShaderSource = R"HLSL(
struct ShaderInput
{
    float2 pos : POSITION;
    float2 tex : TEXCOORD0;
};

struct ShaderOutput
{
    float4 pos : SV_POSITION;
    float2 tex : TEXCOORD0;
};

ShaderOutput vs_main(ShaderInput input)
{
    ShaderOutput output;
    output.pos = float4(input.pos, 0.0f, 1.0f);
    output.tex = input.tex;
    return output;
}
)HLSL";

class HeadlessD3D11YCoCgRRunner
{
public:
    bool init(QString* outReason)
    {
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL achieved {};
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_Device, &achieved, &m_Ctx);
        if (FAILED(hr) || !m_Device || !m_Ctx) {
            m_Device.Reset();
            m_Ctx.Reset();
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                &m_Device, &achieved, &m_Ctx);
        }
        if (FAILED(hr) || !m_Device || !m_Ctx) {
            if (outReason) {
                *outReason = QStringLiteral("WARP D3D11 device unavailable: 0x%1").arg(hr, 8, 16, QLatin1Char('0'));
            }
            return false;
        }

        ComPtr<ID3DBlob> vsBlob, errBlob;
        hr = D3DCompile(kVertexShaderSource, std::strlen(kVertexShaderSource),
                        "vs_ycocgr.hlsl", nullptr, nullptr,
                        "vs_main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                        &vsBlob, &errBlob);
        if (FAILED(hr) || !vsBlob) {
            if (outReason) *outReason = QStringLiteral("Failed to compile vertex shader");
            return false;
        }
        if (FAILED(m_Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_Vs))) {
            if (outReason) *outReason = QStringLiteral("CreateVertexShader failed");
            return false;
        }

        const D3D11_INPUT_ELEMENT_DESC inputDesc[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        if (FAILED(m_Device->CreateInputLayout(inputDesc, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_InputLayout))) {
            if (outReason) *outReason = QStringLiteral("CreateInputLayout failed");
            return false;
        }

        auto compilePs = [&](bool useArray, ComPtr<ID3D11PixelShader>& outPs) -> bool {
            const D3D_SHADER_MACRO arrayMacros[] = {
                { "USE_TEX2D_ARRAY", "1" },
                { nullptr, nullptr }
            };
            ComPtr<ID3DBlob> psBlob, psErr;
            const HRESULT chr = D3DCompile(
                sds::packed444::d3d11_hlsl::kHlslPacked444Source,
                std::strlen(sds::packed444::d3d11_hlsl::kHlslPacked444Source),
                "packed444_d3d11.hlsl",
                useArray ? arrayMacros : nullptr,
                nullptr,
                "ps_draw_ycocgr_a1",
                "ps_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3,
                0,
                &psBlob,
                &psErr);
            if (FAILED(chr) || !psBlob) {
                if (outReason) {
                    *outReason = QStringLiteral("D3DCompile(ps_draw_ycocgr_a1, array=%1) failed: %2")
                        .arg(useArray ? 1 : 0)
                        .arg(psErr ? QString::fromLatin1(static_cast<const char*>(psErr->GetBufferPointer()))
                                   : QStringLiteral("unknown"));
                }
                return false;
            }
            if (FAILED(m_Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &outPs))) {
                if (outReason) *outReason = QStringLiteral("CreatePixelShader failed");
                return false;
            }
            return true;
        };

        if (!compilePs(false, m_PsTex2D) || !compilePs(true, m_PsTex2DArray)) {
            return false;
        }

        const Vertex verts[] = {
            { -1.0f, -1.0f, 0.0f, 1.0f },
            { -1.0f,  1.0f, 0.0f, 0.0f },
            {  1.0f, -1.0f, 1.0f, 1.0f },
            {  1.0f,  1.0f, 1.0f, 0.0f },
        };
        D3D11_BUFFER_DESC vbd {};
        vbd.ByteWidth = sizeof(verts);
        vbd.Usage = D3D11_USAGE_IMMUTABLE;
        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vsd {};
        vsd.pSysMem = verts;
        if (FAILED(m_Device->CreateBuffer(&vbd, &vsd, &m_Vb))) {
            if (outReason) *outReason = QStringLiteral("CreateBuffer(VB) failed");
            return false;
        }

        const int indices[] = { 0, 1, 2, 3, 2, 1 };
        D3D11_BUFFER_DESC ibd {};
        ibd.ByteWidth = sizeof(indices);
        ibd.Usage = D3D11_USAGE_IMMUTABLE;
        ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd {};
        isd.pSysMem = indices;
        if (FAILED(m_Device->CreateBuffer(&ibd, &isd, &m_Ib))) {
            if (outReason) *outReason = QStringLiteral("CreateBuffer(IB) failed");
            return false;
        }

        return true;
    }

    bool renderAndReadback(const PackedYCoCgRLayout& layout,
                           const std::vector<uint16_t>& p010Slice,
                           bool useArraySrv,
                           int targetW,
                           int targetH,
                           uint32_t isScaled,
                           std::vector<uint8_t>& outRgba,
                           QString* outError)
    {
        const UINT arraySize = useArraySrv ? 3u : 1u;
        const UINT targetSlice = useArraySrv ? 2u : 0u;

        D3D11_TEXTURE2D_DESC srcDesc {};
        srcDesc.Width = static_cast<UINT>(layout.encW);
        srcDesc.Height = static_cast<UINT>(layout.encH);
        srcDesc.MipLevels = 1;
        srcDesc.ArraySize = arraySize;
        srcDesc.Format = DXGI_FORMAT_P010;
        srcDesc.SampleDesc.Count = 1;
        srcDesc.Usage = D3D11_USAGE_DEFAULT;
        srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc {};
        srvDesc.Format = DXGI_FORMAT_R16_UNORM;
        if (useArraySrv) {
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            srvDesc.Texture2DArray.MostDetailedMip = 0;
            srvDesc.Texture2DArray.MipLevels = 1;
            srvDesc.Texture2DArray.FirstArraySlice = targetSlice;
            srvDesc.Texture2DArray.ArraySize = 1;
        }
        else {
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MostDetailedMip = 0;
            srvDesc.Texture2D.MipLevels = 1;
        }

        ComPtr<ID3D11Texture2D> srcTex;
        ComPtr<ID3D11ShaderResourceView> srv;
        HRESULT hr = m_Device->CreateTexture2D(&srcDesc, nullptr, &srcTex);
        if (SUCCEEDED(hr) && srcTex) {
            const UINT subresource = D3D11CalcSubresource(0, targetSlice, 1);
            const UINT rowPitch = static_cast<UINT>(layout.encW * sizeof(uint16_t));
            m_Ctx->UpdateSubresource(srcTex.Get(), subresource, nullptr, p010Slice.data(), rowPitch, 0);
            hr = m_Device->CreateShaderResourceView(srcTex.Get(), &srvDesc, &srv);
        }

        if (FAILED(hr) || !srv) {
            // WARP on headless runners may reject DXGI_FORMAT_P010 texture or R16_UNORM SRV creation;
            // fall back to DXGI_FORMAT_R16_UNORM directly for the luma-plane unpack verification.
            srcTex.Reset();
            srv.Reset();
            srcDesc.Format = DXGI_FORMAT_R16_UNORM;
            const size_t lumaCount = static_cast<size_t>(layout.encW) * static_cast<size_t>(layout.encH);
            std::vector<uint16_t> emptyLuma(lumaCount, 0u);
            std::vector<D3D11_SUBRESOURCE_DATA> initData(arraySize);
            for (UINT s = 0; s < arraySize; ++s) {
                initData[s].pSysMem = (s == targetSlice) ? p010Slice.data() : emptyLuma.data();
                initData[s].SysMemPitch = static_cast<UINT>(layout.encW * sizeof(uint16_t));
                initData[s].SysMemSlicePitch = static_cast<UINT>(lumaCount * sizeof(uint16_t));
            }
            hr = m_Device->CreateTexture2D(&srcDesc, initData.data(), &srcTex);
            if (FAILED(hr) || !srcTex) {
                if (outError) {
                    *outError = QStringLiteral("CreateTexture2D(R16_UNORM fallback, array=%1) failed: 0x%2")
                        .arg(arraySize).arg(hr, 8, 16, QLatin1Char('0'));
                }
                return false;
            }
            hr = m_Device->CreateShaderResourceView(srcTex.Get(), &srvDesc, &srv);
            if (FAILED(hr) || !srv) {
                if (outError) {
                    *outError = QStringLiteral("CreateShaderResourceView(R16_UNORM) failed: 0x%1").arg(hr, 8, 16, QLatin1Char('0'));
                }
                return false;
            }
        }

        D3D11_TEXTURE2D_DESC rtDesc {};
        rtDesc.Width = static_cast<UINT>(targetW);
        rtDesc.Height = static_cast<UINT>(targetH);
        rtDesc.MipLevels = 1;
        rtDesc.ArraySize = 1;
        rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtDesc.SampleDesc.Count = 1;
        rtDesc.Usage = D3D11_USAGE_DEFAULT;
        rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

        ComPtr<ID3D11Texture2D> rtTex;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(m_Device->CreateTexture2D(&rtDesc, nullptr, &rtTex)) ||
            FAILED(m_Device->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv))) {
            if (outError) *outError = QStringLiteral("Failed to create render target");
            return false;
        }

        rtDesc.Usage = D3D11_USAGE_STAGING;
        rtDesc.BindFlags = 0;
        rtDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stagingTex;
        if (FAILED(m_Device->CreateTexture2D(&rtDesc, nullptr, &stagingTex))) {
            if (outError) *outError = QStringLiteral("Failed to create staging texture");
            return false;
        }

        sds::packed444::d3d11_hlsl::Packed444Params cbData {};
        cbData.logicalSize[0] = static_cast<uint32_t>(layout.logicalW);
        cbData.logicalSize[1] = static_cast<uint32_t>(layout.logicalH);
        cbData.codedSize[0] = static_cast<uint32_t>(layout.encW);
        cbData.codedSize[1] = static_cast<uint32_t>(layout.encH);
        cbData.tileW = static_cast<uint32_t>(layout.tileW);
        cbData.tileH = static_cast<uint32_t>(layout.tileH);
        cbData.splitX = static_cast<uint32_t>(layout.splitX);
        cbData.isScaled = isScaled;
        cbData.lumaUnormScale = 65535.0f / 64.0f;

        D3D11_BUFFER_DESC cbd {};
        cbd.ByteWidth = sizeof(cbData);
        cbd.Usage = D3D11_USAGE_IMMUTABLE;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA csd {};
        csd.pSysMem = &cbData;
        ComPtr<ID3D11Buffer> cb;
        if (FAILED(m_Device->CreateBuffer(&cbd, &csd, &cb))) {
            if (outError) *outError = QStringLiteral("CreateBuffer(cb) failed");
            return false;
        }

        const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        m_Ctx->ClearRenderTargetView(rtv.Get(), clearColor);
        m_Ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);

        D3D11_VIEWPORT vp {};
        vp.Width = static_cast<float>(targetW);
        vp.Height = static_cast<float>(targetH);
        vp.MaxDepth = 1.0f;
        m_Ctx->RSSetViewports(1, &vp);

        const UINT stride = sizeof(Vertex);
        const UINT offset = 0;
        m_Ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_Ctx->IASetInputLayout(m_InputLayout.Get());
        m_Ctx->IASetVertexBuffers(0, 1, m_Vb.GetAddressOf(), &stride, &offset);
        m_Ctx->IASetIndexBuffer(m_Ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        m_Ctx->VSSetShader(m_Vs.Get(), nullptr, 0);
        m_Ctx->PSSetShader(useArraySrv ? m_PsTex2DArray.Get() : m_PsTex2D.Get(), nullptr, 0);
        m_Ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        m_Ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
        m_Ctx->DrawIndexed(6, 0, 0);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        m_Ctx->PSSetShaderResources(0, 1, &nullSrv);
        m_Ctx->CopyResource(stagingTex.Get(), rtTex.Get());

        D3D11_MAPPED_SUBRESOURCE mapped {};
        if (FAILED(m_Ctx->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            if (outError) *outError = QStringLiteral("Map(staging) failed");
            return false;
        }

        outRgba.resize(static_cast<size_t>(targetW) * targetH * 4);
        for (int y = 0; y < targetH; ++y) {
            std::memcpy(outRgba.data() + static_cast<size_t>(y) * targetW * 4,
                        static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                        static_cast<size_t>(targetW) * 4);
        }
        m_Ctx->Unmap(stagingTex.Get(), 0);
        return true;
    }

private:
    ComPtr<ID3D11Device> m_Device;
    ComPtr<ID3D11DeviceContext> m_Ctx;
    ComPtr<ID3D11VertexShader> m_Vs;
    ComPtr<ID3D11InputLayout> m_InputLayout;
    ComPtr<ID3D11PixelShader> m_PsTex2D;
    ComPtr<ID3D11PixelShader> m_PsTex2DArray;
    ComPtr<ID3D11Buffer> m_Vb;
    ComPtr<ID3D11Buffer> m_Ib;
};

#endif // Q_OS_WIN32

} // namespace

class D3D11YCoCgRTest : public QObject
{
    Q_OBJECT

private slots:
    void warpUnpacksBothTexture2DAndTexture2DArrayParity()
    {
#ifndef Q_OS_WIN32
        QSKIP("D3D11 YCoCg-R WARP test requires Windows");
#else
        HeadlessD3D11YCoCgRRunner runner;
        QString reason;
        QVERIFY2(runner.init(&reason), qPrintable(reason));

        const PackedYCoCgRLayout layout = computePackedYCoCgRA1Layout(131, 67);
        QVERIFY(layout.valid);

        const std::vector<uint8_t> expected = buildTestChartRGBA(layout.logicalW, layout.logicalH);
        const std::vector<uint16_t> p010Slice = packLayoutA1P010Buffer(expected, layout);

        // 1. 1:1 unscaled Texture2D SRV on P010 / R16_UNORM
        {
            std::vector<uint8_t> actual;
            QString err;
            QVERIFY2(runner.renderAndReadback(layout, p010Slice, false, layout.logicalW, layout.logicalH, 0u, actual, &err),
                     qPrintable(err));
            QCOMPARE(actual.size(), expected.size());
            for (int y = 0; y < layout.logicalH; ++y) {
                for (int x = 0; x < layout.logicalW; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * layout.logicalW + x) * 4;
                    QVERIFY2(actual[idx + 0] == expected[idx + 0] &&
                             actual[idx + 1] == expected[idx + 1] &&
                             actual[idx + 2] == expected[idx + 2] &&
                             actual[idx + 3] == 255,
                             qPrintable(QStringLiteral("Texture2D mismatch at (%1,%2): got (%3,%4,%5,%6) expected (%7,%8,%9,255)")
                                        .arg(x).arg(y)
                                        .arg(actual[idx + 0]).arg(actual[idx + 1]).arg(actual[idx + 2]).arg(actual[idx + 3])
                                        .arg(expected[idx + 0]).arg(expected[idx + 1]).arg(expected[idx + 2])));
                }
            }
        }

        // 2. 1:1 unscaled Texture2DArray SRV (non-zero slice 2) on P010 / R16_UNORM
        {
            std::vector<uint8_t> actual;
            QString err;
            QVERIFY2(runner.renderAndReadback(layout, p010Slice, true, layout.logicalW, layout.logicalH, 0u, actual, &err),
                     qPrintable(err));
            QCOMPARE(actual, expected);
        }

        // 3. Scaled 4-tap RGB bilinear (isScaled = 1) produces clean opaque output matching corner markers
        {
            const int dstW = layout.logicalW * 2;
            const int dstH = layout.logicalH * 2;
            std::vector<uint8_t> scaled;
            QString err;
            QVERIFY2(runner.renderAndReadback(layout, p010Slice, true, dstW, dstH, 1u, scaled, &err),
                     qPrintable(err));
            QCOMPARE(scaled.size(), static_cast<size_t>(dstW) * dstH * 4);
            // Top-left corner (0,0) -> black (0,0,0), top-right (dstW-1,0) -> white (255,255,255)
            QCOMPARE(scaled[0], uint8_t(0));
            QCOMPARE(scaled[1], uint8_t(0));
            QCOMPARE(scaled[2], uint8_t(0));
            QCOMPARE(scaled[3], uint8_t(255));
            const size_t tr = static_cast<size_t>(dstW - 1) * 4;
            QCOMPARE(scaled[tr + 0], uint8_t(255));
            QCOMPARE(scaled[tr + 1], uint8_t(255));
            QCOMPARE(scaled[tr + 2], uint8_t(255));
            QCOMPARE(scaled[tr + 3], uint8_t(255));
        }
#endif
    }
};

int runD3d11YCoCgRTests(int argc, char** argv)
{
    D3D11YCoCgRTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_d3d11_ycocgr.moc"
