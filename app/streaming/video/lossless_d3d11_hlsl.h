#pragma once

#include "lossless_codec.h"

#include <cstdint>

namespace sds::lossless::d3d11_hlsl {

struct D3DCopyRectParam {
    std::uint32_t src_x, src_y, dst_x, dst_y, w, h, pad0, pad1;
};

struct alignas(16) D3DDecodeParams {
    std::uint32_t width, height, copy_rect_count, dirty_tile_count;
    D3DCopyRectParam copy_rects[sds::lossless::MAX_COPY_RECTS];
};

struct D3DDirtyTileDesc {
    std::uint32_t tile_x, tile_y, tile_w, tile_h;
    std::uint32_t mode, payload_offset, payload_len, pad0;
};

inline constexpr const char* kHlslDecodeSource = R"HLSL(
struct CopyRectParam {
    uint src_x, src_y, dst_x, dst_y, w, h, pad0, pad1;
};

struct DirtyTileDesc {
    uint tile_x, tile_y, tile_w, tile_h;
    uint mode, payload_offset, payload_len, pad0;
};

cbuffer DecodeParams : register(b0) {
    uint width, height, copy_rect_count, dirty_tile_count;
    CopyRectParam copy_rects[4];
};

ByteAddressBuffer packet_bytes : register(t0);
StructuredBuffer<DirtyTileDesc> tile_descs : register(t1);
StructuredBuffer<uint> prev_bgra : register(t2);
StructuredBuffer<uint> crc_table : register(t3);

RWStructuredBuffer<uint> curr_bgra : register(u0);
RWStructuredBuffer<uint> row_crcs : register(u1);
RWTexture2D<unorm float4> out_tex : register(u2);

static const int RICE_ESCAPE_Q = 16;

int floor_div2_i(int v) { return (v >= 0) ? (v >> 1) : -((-v + 1) >> 1); }

void rgb8_to_ycocgr_i(uint r, uint g, uint b, out int out_y, out int out_co, out int out_cg) {
    int ri = (int)r, gi = (int)g, bi = (int)b;
    out_co = ri - bi;
    int t = bi + floor_div2_i(out_co);
    out_cg = gi - t;
    out_y = t + floor_div2_i(out_cg);
}

void ycocgr_to_rgb8_i(int y, int co, int cg, out uint out_r, out uint out_g, out uint out_b) {
    int t = y - floor_div2_i(cg);
    int g = cg + t;
    int b = t - floor_div2_i(co);
    int r = b + co;
    out_r = (uint)(r & 0xFF);
    out_g = (uint)(g & 0xFF);
    out_b = (uint)(b & 0xFF);
}

int med_predict_i(int a, int b, int c) {
    int mn = min(a, b), mx = max(a, b);
    if (c >= mx) return mn;
    if (c <= mn) return mx;
    return a + b - c;
}

int zigzag_decode_i(uint u) {
    return ((u & 1u) != 0u) ? -(int)((u >> 1) + 1u) : (int)(u >> 1);
}

uint pkt_byte(uint addr) {
    uint w = packet_bytes.Load(addr & ~3u);
    return (w >> ((addr & 3u) * 8u)) & 0xFFu;
}

groupshared uint gs_sy[1024];
groupshared uint gs_sco[1024];
groupshared uint gs_scg[1024];
groupshared int gs_y[1024];
groupshared int gs_co[1024];
groupshared int gs_cg[1024];
groupshared uint gs_ok;

bool read_bit_pkt(uint base, uint len, inout uint bit_pos, out uint out_bit) {
    if (bit_pos >= len * 8u) { out_bit = 0u; return false; }
    uint b = pkt_byte(base + (bit_pos >> 3));
    out_bit = (b >> (7u - (bit_pos & 7u))) & 1u;
    ++bit_pos;
    return true;
}

bool read_bits_pkt(uint base, uint len, inout uint bit_pos, int count, out uint out_val) {
    out_val = 0u;
    if (count == 0) return true;
    if (bit_pos + (uint)count > len * 8u) return false;
    uint v = 0u;
    for (int i = 0; i < count; ++i) {
        uint b = pkt_byte(base + (bit_pos >> 3));
        v = (v << 1) | ((b >> (7u - (bit_pos & 7u))) & 1u);
        ++bit_pos;
    }
    out_val = v;
    return true;
}

bool decode_rice_chan(uint base, uint len, uint tw, uint th, int raw_bits, uint ch) {
    uint bit_pos = 0u;
    for (uint y = 0u; y < th; ++y) {
        uint ro = y * tw;
        uint nz = 0u;
        if (!read_bit_pkt(base, len, bit_pos, nz)) return false;
        if (nz == 0u) {
            for (uint x = 0u; x < tw; ++x) {
                if (ch == 0u) gs_sy[ro + x] = 0u;
                else if (ch == 1u) gs_sco[ro + x] = 0u;
                else gs_scg[ro + x] = 0u;
            }
            continue;
        }
        uint k = 0u;
        if (!read_bits_pkt(base, len, bit_pos, 3, k)) return false;
        for (uint x = 0u; x < tw; ++x) {
            int q = 0;
            while (q < RICE_ESCAPE_Q) {
                uint b = 0u;
                if (!read_bit_pkt(base, len, bit_pos, b)) return false;
                if (b != 0u) break;
                ++q;
            }
            uint val = 0u;
            if (q < RICE_ESCAPE_Q) {
                uint rem = 0u;
                if (!read_bits_pkt(base, len, bit_pos, (int)k, rem)) return false;
                val = ((uint)q << k) | rem;
            } else {
                if (!read_bits_pkt(base, len, bit_pos, raw_bits, val)) return false;
            }
            if (ch == 0u) gs_sy[ro + x] = val;
            else if (ch == 1u) gs_sco[ro + x] = val;
            else gs_scg[ro + x] = val;
        }
    }
    return true;
}

[numthreads(16, 16, 1)]
void cs_copy_rects(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= width || gid.y >= height) return;
    uint sx = gid.x, sy = gid.y;
    for (uint i = 0u; i < copy_rect_count && i < 4u; ++i) {
        CopyRectParam r = copy_rects[i];
        if (gid.x >= r.dst_x && gid.x < r.dst_x + r.w && gid.y >= r.dst_y && gid.y < r.dst_y + r.h) {
            sx = r.src_x + (gid.x - r.dst_x);
            sy = r.src_y + (gid.y - r.dst_y);
        }
    }
    curr_bgra[gid.y * width + gid.x] = prev_bgra[sy * width + sx] | 0xFF000000u;
}

[numthreads(32, 1, 1)]
void cs_decode_tiles(uint3 tgid : SV_GroupID, uint lid : SV_GroupIndex) {
    uint tidx = tgid.y * 256u + tgid.x;
    if (tidx >= dirty_tile_count) return;
    DirtyTileDesc d = tile_descs[tidx];
    uint pixels = d.tile_w * d.tile_h;
    uint base = d.payload_offset;

    if (d.mode == 1u) {
        if (d.payload_len != 3u) return;
        uint px = (pkt_byte(base + 2u)) | (pkt_byte(base + 1u) << 8) | (pkt_byte(base) << 16) | 0xFF000000u;
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w, y = i / d.tile_w;
            curr_bgra[(d.tile_y + y) * width + (d.tile_x + x)] = px;
        }
        return;
    }
    if (d.mode == 5u) {
        if (d.payload_len != pixels * 3u) return;
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w, y = i / d.tile_w;
            uint r = pkt_byte(base + i * 3u), g = pkt_byte(base + i * 3u + 1u), b = pkt_byte(base + i * 3u + 2u);
            curr_bgra[(d.tile_y + y) * width + (d.tile_x + x)] = b | (g << 8) | (r << 16) | 0xFF000000u;
        }
        return;
    }
    if (d.mode == 2u) {
        if (d.payload_len < 1u) return;
        uint count = pkt_byte(base);
        if (count < 2u || count > 16u) return;
        int bpp = (count <= 2u) ? 1 : (count <= 4u ? 2 : 4);
        uint pal_end = 1u + count * 3u;
        if (d.payload_len < pal_end) return;
        for (uint i = lid; i < pixels; i += 32u) {
            uint bi = i * (uint)bpp;
            uint by = pal_end + (bi >> 3);
            if (by >= d.payload_len) break;
            uint sh = 8u - (uint)bpp - (bi & 7u);
            uint idx = (pkt_byte(base + by) >> sh) & ((1u << (uint)bpp) - 1u);
            if (idx >= count) idx = 0u;
            uint x = i % d.tile_w, y = i / d.tile_w;
            uint r = pkt_byte(base + 1u + idx * 3u), g = pkt_byte(base + 2u + idx * 3u), b = pkt_byte(base + 3u + idx * 3u);
            curr_bgra[(d.tile_y + y) * width + (d.tile_x + x)] = b | (g << 8) | (r << 16) | 0xFF000000u;
        }
        return;
    }
    if (d.mode != 3u && d.mode != 4u) return;

    if (lid == 0u) {
        gs_ok = 0u;
        if (d.payload_len >= 6u) {
            uint sy = pkt_byte(base) | (pkt_byte(base + 1u) << 8);
            uint sco = pkt_byte(base + 2u) | (pkt_byte(base + 3u) << 8);
            uint scg = pkt_byte(base + 4u) | (pkt_byte(base + 5u) << 8);
            if (6u + sy + sco + scg <= d.payload_len &&
                decode_rice_chan(base + 6u, sy, d.tile_w, d.tile_h, 8, 0u) &&
                decode_rice_chan(base + 6u + sy, sco, d.tile_w, d.tile_h, 10, 1u) &&
                decode_rice_chan(base + 6u + sy + sco, scg, d.tile_w, d.tile_h, 10, 2u)) {
                gs_ok = 1u;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gs_ok == 0u) return;

    if (d.mode == 3u) {
        if (lid == 0u) {
            for (uint y = 0u; y < d.tile_h; ++y) {
                for (uint x = 0u; x < d.tile_w; ++x) {
                    uint i = y * d.tile_w + x;
                    int py = med_predict_i((x > 0u) ? gs_y[i - 1u] : 0, (y > 0u) ? gs_y[i - d.tile_w] : 0,
                                           (x > 0u && y > 0u) ? gs_y[i - d.tile_w - 1u] : 0);
                    gs_y[i] = (py + zigzag_decode_i(gs_sy[i])) & 0xFF;
                    int pco = med_predict_i((x > 0u) ? gs_co[i - 1u] : 0, (y > 0u) ? gs_co[i - d.tile_w] : 0,
                                            (x > 0u && y > 0u) ? gs_co[i - d.tile_w - 1u] : 0);
                    gs_co[i] = pco + zigzag_decode_i(gs_sco[i]);
                    int pcg = med_predict_i((x > 0u) ? gs_cg[i - 1u] : 0, (y > 0u) ? gs_cg[i - d.tile_w] : 0,
                                            (x > 0u && y > 0u) ? gs_cg[i - d.tile_w - 1u] : 0);
                    gs_cg[i] = pcg + zigzag_decode_i(gs_scg[i]);
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w, y = i / d.tile_w;
            uint r, g, b;
            ycocgr_to_rgb8_i(gs_y[i], gs_co[i], gs_cg[i], r, g, b);
            curr_bgra[(d.tile_y + y) * width + (d.tile_x + x)] = b | (g << 8) | (r << 16) | 0xFF000000u;
        }
    } else {
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w, y = i / d.tile_w;
            uint addr = (d.tile_y + y) * width + (d.tile_x + x);
            uint px = curr_bgra[addr];
            int py, pco, pcg;
            rgb8_to_ycocgr_i((px >> 16) & 0xFFu, (px >> 8) & 0xFFu, px & 0xFFu, py, pco, pcg);
            int yv = (py + zigzag_decode_i(gs_sy[i])) & 0xFF;
            int cov = pco + zigzag_decode_i(gs_sco[i]);
            int cgv = pcg + zigzag_decode_i(gs_scg[i]);
            uint r, g, b;
            ycocgr_to_rgb8_i(yv, cov, cgv, r, g, b);
            curr_bgra[addr] = b | (g << 8) | (r << 16) | 0xFF000000u;
        }
    }
}

[numthreads(64, 1, 1)]
void cs_crc32c_rows(uint3 gid : SV_DispatchThreadID) {
    uint y = gid.x;
    if (y >= height) return;
    uint crc = 0xFFFFFFFFu;
    uint base = y * width;
    for (uint x = 0u; x < width; ++x) {
        uint px = curr_bgra[base + x];
        uint b = px & 0xFFu, g = (px >> 8) & 0xFFu, r = (px >> 16) & 0xFFu;
        crc = (crc >> 8) ^ crc_table[(crc ^ r) & 0xFFu];
        crc = (crc >> 8) ^ crc_table[(crc ^ g) & 0xFFu];
        crc = (crc >> 8) ^ crc_table[(crc ^ b) & 0xFFu];
    }
    row_crcs[y] = crc ^ 0xFFFFFFFFu;
}

[numthreads(16, 16, 1)]
void cs_buffer_to_tex(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= width || gid.y >= height) return;
    uint px = curr_bgra[gid.y * width + gid.x];
    float b = (float)(px & 0xFFu) / 255.0;
    float g = (float)((px >> 8) & 0xFFu) / 255.0;
    float r = (float)((px >> 16) & 0xFFu) / 255.0;
    out_tex[gid.xy] = float4(r, g, b, 1.0);
}
)HLSL";

} // namespace sds::lossless::d3d11_hlsl
