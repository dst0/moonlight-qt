#pragma once

#include <cstdint>

namespace sds::packed444::d3d11_hlsl {

struct alignas(16) Packed444Params
{
    std::uint32_t logicalSize[2];
    std::uint32_t codedSize[2];
    std::uint32_t tileW;
    std::uint32_t tileH;
    std::uint32_t splitX;
    std::uint32_t isScaled;
    float lumaUnormScale;
    float pad[3];
};
static_assert(sizeof(Packed444Params) == 48, "Packed444Params must be 48 bytes");

inline constexpr const char* kHlslPacked444Source = R"HLSL(
#ifdef USE_TEX2D_ARRAY
Texture2DArray<float> luminancePlane : register(t0);
#else
Texture2D<float> luminancePlane : register(t0);
#endif

struct ShaderInput
{
    float4 pos : SV_POSITION;
    float2 tex : TEXCOORD0;
};

cbuffer Packed444Params : register(b0)
{
    uint2 logicalSize;
    uint2 codedSize;
    uint tileW;
    uint tileH;
    uint splitX;
    uint isScaled;
    float lumaUnormScale;
    float3 _pad;
};

float loadLuma(uint2 coord)
{
#ifdef USE_TEX2D_ARRAY
    return luminancePlane.Load(int4(int(coord.x), int(coord.y), 0, 0));
#else
    return luminancePlane.Load(int3(int(coord.x), int(coord.y), 0));
#endif
}

int floorDiv2(int v)
{
    return (v >= 0) ? (v >> 1) : -((-v + 1) >> 1);
}

float3 decodeYCoCgRA1(uint2 p)
{
    float yVal = loadLuma(uint2(p.x, p.y));
    float coVal = loadLuma(uint2(p.x, tileH + p.y));
    uint2 cgCoord = (p.x < splitX)
        ? uint2(tileW + p.x, p.y)
        : uint2(tileW + (p.x - splitX), tileH + p.y);
    float cgVal = loadLuma(cgCoord);

    int y10 = int(round(yVal * lumaUnormScale));
    int co10 = int(round(coVal * lumaUnormScale));
    int cg10 = int(round(cgVal * lumaUnormScale));

    int y = clamp(int(round(float(y10) * 0.25f)), 0, 255);
    int co = clamp(int(round(float(co10 - 512) * 0.5f)), -255, 255);
    int cg = clamp(int(round(float(cg10 - 512) * 0.5f)), -255, 255);

    int t = y - floorDiv2(cg);
    int g = clamp(cg + t, 0, 255);
    int b = clamp(t - floorDiv2(co), 0, 255);
    int r = clamp(b + co, 0, 255);
    return float3(float(r), float(g), float(b)) / 255.0f;
}

float4 ps_draw_ycocgr_a1(ShaderInput input) : SV_TARGET
{
    float2 pos = input.tex * float2(logicalSize) - 0.5f;
    int2 maxCoord = int2(logicalSize) - 1;

    if (isScaled == 0u) {
        int2 p = clamp(int2(round(pos)), int2(0, 0), maxCoord);
        return float4(decodeYCoCgRA1(uint2(p)), 1.0f);
    }

    float2 f0 = floor(pos);
    float2 frac = pos - f0;
    int2 p0 = clamp(int2(f0), int2(0, 0), maxCoord);
    int2 p1 = clamp(int2(f0) + 1, int2(0, 0), maxCoord);

    float3 c00 = decodeYCoCgRA1(uint2(p0.x, p0.y));
    float3 c10 = decodeYCoCgRA1(uint2(p1.x, p0.y));
    float3 c01 = decodeYCoCgRA1(uint2(p0.x, p1.y));
    float3 c11 = decodeYCoCgRA1(uint2(p1.x, p1.y));

    float3 top = lerp(c00, c10, frac.x);
    float3 bot = lerp(c01, c11, frac.x);
    return float4(lerp(top, bot, frac.y), 1.0f);
}
)HLSL";

} // namespace sds::packed444::d3d11_hlsl
