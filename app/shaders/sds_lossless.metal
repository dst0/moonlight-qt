#include <metal_stdlib>
using namespace metal;

constant int RICE_ESCAPE_Q = 16;

struct CopyRectParam {
    uint src_x;
    uint src_y;
    uint dst_x;
    uint dst_y;
    uint w;
    uint h;
    uint pad0;
    uint pad1;
};

struct DecodeParams {
    uint width;
    uint height;
    uint stride;
    uint copy_rect_count;
    uint dirty_tile_count;
    uint pad0;
    uint pad1;
    uint pad2;
    CopyRectParam copy_rects[4];
};

struct DirtyTileDesc {
    uint tile_x;
    uint tile_y;
    uint tile_w;
    uint tile_h;
    uint mode;
    uint payload_offset;
    uint payload_len;
    uint pad0;
};

struct VideoVertex {
    float4 position [[position]];
    float2 texCoord;
};

inline int floor_div2_i(int v) {
    return (v >= 0) ? (v >> 1) : -((-v + 1) >> 1);
}

inline void rgb8_to_ycocgr_i(uint r, uint g, uint b, thread int& out_y, thread int& out_co, thread int& out_cg) {
    int ri = int(r);
    int gi = int(g);
    int bi = int(b);
    out_co = ri - bi;
    int t = bi + floor_div2_i(out_co);
    out_cg = gi - t;
    out_y = t + floor_div2_i(out_cg);
}

inline void ycocgr_to_rgb8_i(int y, int co, int cg, thread uchar& out_r, thread uchar& out_g, thread uchar& out_b) {
    int t = y - floor_div2_i(cg);
    int g = cg + t;
    int b = t - floor_div2_i(co);
    int r = b + co;
    out_r = uchar(r & 0xFF);
    out_g = uchar(g & 0xFF);
    out_b = uchar(b & 0xFF);
}

inline int med_predict_i(int a, int b, int c) {
    int mn = min(a, b);
    int mx = max(a, b);
    if (c >= mx) return mn;
    if (c <= mn) return mx;
    return a + b - c;
}

inline int zigzag_decode_i(uint u) {
    return ((u & 1u) != 0u) ? -int((u >> 1) + 1u) : int(u >> 1);
}

struct WordBitReader {
    device const uchar* data;
    uint len;
    uint byte_pos;
    ulong acc;
    int bits;

    void init(device const uchar* d, uint l) {
        data = d;
        len = l;
        byte_pos = 0u;
        acc = 0ul;
        bits = 0;
    }

    void refill() {
        while (bits <= 56 && byte_pos < len) {
            acc = (acc << 8) | ulong(data[byte_pos]);
            ++byte_pos;
            bits += 8;
        }
    }

    bool read_bits(int count, thread uint& out_val) {
        if (count == 0) {
            out_val = 0u;
            return true;
        }
        refill();
        if (bits < count) {
            return false;
        }
        bits -= count;
        out_val = uint((acc >> bits) & ((1ul << count) - 1ul));
        acc &= (bits > 0) ? ((1ul << bits) - 1ul) : 0ul;
        return true;
    }

    bool read_unary_q(thread int& out_q) {
        refill();
        if (bits == 0) {
            return false;
        }
        ulong aligned = acc << (64 - bits);
        int z = (aligned == 0ul) ? 64 : int(clz(aligned));
        int avail = min(bits, RICE_ESCAPE_Q);
        if (z < avail) {
            out_q = z;
            bits -= (z + 1);
            acc &= (bits > 0) ? ((1ul << bits) - 1ul) : 0ul;
            return true;
        }
        if (bits >= RICE_ESCAPE_Q) {
            out_q = RICE_ESCAPE_Q;
            bits -= RICE_ESCAPE_Q;
            acc &= (bits > 0) ? ((1ul << bits) - 1ul) : 0ul;
            return true;
        }
        return false;
    }
};

inline bool decode_rice_chan(
    device const uchar* data,
    uint len,
    uint tile_w,
    uint tile_h,
    int raw_bits,
    threadgroup ushort* out_syms)
{
    WordBitReader br;
    br.init(data, len);

    for (uint y = 0u; y < tile_h; ++y) {
        uint row_off = y * tile_w;
        uint non_zero = 0u;
        if (!br.read_bits(1, non_zero)) return false;
        if (non_zero == 0u) {
            for (uint x = 0u; x < tile_w; ++x) out_syms[row_off + x] = 0u;
            continue;
        }
        uint k = 0u;
        if (!br.read_bits(3, k)) return false;
        for (uint x = 0u; x < tile_w; ++x) {
            int q = 0;
            if (!br.read_unary_q(q)) return false;
            if (q < RICE_ESCAPE_Q) {
                uint rem = 0u;
                if (!br.read_bits(int(k), rem)) return false;
                out_syms[row_off + x] = ushort((uint(q) << k) | rem);
            } else {
                uint raw = 0u;
                if (!br.read_bits(raw_bits, raw)) return false;
                out_syms[row_off + x] = ushort(raw);
            }
        }
    }
    return true;
}

kernel void cs_copy_rects(
    device const uint* prev_bgra [[buffer(0)]],
    device uint* curr_bgra [[buffer(1)]],
    constant DecodeParams& params [[buffer(2)]],
    constant uint& rect_idx [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (rect_idx >= params.copy_rect_count || rect_idx >= 4u) return;
    CopyRectParam r = params.copy_rects[rect_idx];
    if (gid.x >= r.w || gid.y >= r.h) return;
    uint stride_u32 = params.stride >> 2;
    uint sx = r.src_x + gid.x;
    uint sy = r.src_y + gid.y;
    uint dx = r.dst_x + gid.x;
    uint dy = r.dst_y + gid.y;
    curr_bgra[ulong(dy) * ulong(stride_u32) + ulong(dx)] =
        prev_bgra[ulong(sy) * ulong(stride_u32) + ulong(sx)] | 0xFF000000u;
}

kernel void cs_decode_tiles(
    device const uchar* packet_bytes [[buffer(0)]],
    device const DirtyTileDesc* tiles [[buffer(1)]],
    device uchar* curr_bgra [[buffer(2)]],
    constant DecodeParams& params [[buffer(3)]],
    device atomic_uint* err_flag [[buffer(4)]],
    uint2 tgid2 [[threadgroup_position_in_grid]],
    uint lid [[thread_index_in_threadgroup]])
{
    uint tgid = tgid2.y * 256u + tgid2.x;
    if (tgid >= params.dirty_tile_count) return;
    DirtyTileDesc d = tiles[tgid];
    uint pixels = d.tile_w * d.tile_h;
    device const uchar* payload = packet_bytes + d.payload_offset;
    device uint* curr_u32 = reinterpret_cast<device uint*>(curr_bgra);
    uint stride_u32 = params.stride >> 2;

    if (d.mode == 1u) {
        // SOLID
        if (d.payload_len != 3u) {
            if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
            return;
        }
        uint packed = uint(payload[2]) | (uint(payload[1]) << 8) | (uint(payload[0]) << 16) | 0xFF000000u;
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w;
            uint y = i / d.tile_w;
            curr_u32[ulong(d.tile_y + y) * ulong(stride_u32) + ulong(d.tile_x + x)] = packed;
        }
        return;
    }

    if (d.mode == 5u) {
        // RAW_RGB24
        if (d.payload_len != pixels * 3u) {
            if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
            return;
        }
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w;
            uint y = i / d.tile_w;
            uint packed = uint(payload[i * 3u + 2u]) |
                          (uint(payload[i * 3u + 1u]) << 8) |
                          (uint(payload[i * 3u + 0u]) << 16) |
                          0xFF000000u;
            curr_u32[ulong(d.tile_y + y) * ulong(stride_u32) + ulong(d.tile_x + x)] = packed;
        }
        return;
    }

    if (d.mode == 2u) {
        // PALETTE
        if (d.payload_len < 1u) {
            if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
            return;
        }
        uint count = uint(payload[0]);
        if (count < 2u || count > 16u) {
            if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
            return;
        }
        int bpp = (count <= 2u) ? 1 : (count <= 4u ? 2 : 4);
        uint pal_end = 1u + count * 3u;
        if (d.payload_len < pal_end) {
            if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
            return;
        }
        for (uint i = lid; i < pixels; i += 32u) {
            uint bit_idx = i * uint(bpp);
            uint byte_idx = pal_end + (bit_idx >> 3);
            if (byte_idx >= d.payload_len) break;
            uint shift = 8u - uint(bpp) - (bit_idx & 7u);
            uint idx = (uint(payload[byte_idx]) >> shift) & ((1u << uint(bpp)) - 1u);
            if (idx >= count) idx = 0u;
            uint x = i % d.tile_w;
            uint y = i / d.tile_w;
            uint pbase = 1u + idx * 3u;
            uint packed = uint(payload[pbase + 2u]) |
                          (uint(payload[pbase + 1u]) << 8) |
                          (uint(payload[pbase + 0u]) << 16) |
                          0xFF000000u;
            curr_u32[ulong(d.tile_y + y) * ulong(stride_u32) + ulong(d.tile_x + x)] = packed;
        }
        return;
    }

    if (d.mode != 3u && d.mode != 4u) {
        if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
        return;
    }

    threadgroup ushort tg_sy[1024];
    threadgroup ushort tg_sco[1024];
    threadgroup ushort tg_scg[1024];
    threadgroup uchar tg_y[1024];
    threadgroup short tg_co[1024];
    threadgroup short tg_cg[1024];
    threadgroup bool tg_hdr_ok;
    threadgroup bool tg_chan_ok[3];

    if (lid == 0u) {
        bool ok = false;
        if (d.payload_len >= 6u) {
            uint sy_len = uint(payload[0]) | (uint(payload[1]) << 8);
            uint sco_len = uint(payload[2]) | (uint(payload[3]) << 8);
            uint scg_len = uint(payload[4]) | (uint(payload[5]) << 8);
            ok = (6u + sy_len + sco_len + scg_len <= d.payload_len);
        }
        tg_hdr_ok = ok;
        if (!ok) {
            atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!tg_hdr_ok) return;

    uint sy_len = uint(payload[0]) | (uint(payload[1]) << 8);
    uint sco_len = uint(payload[2]) | (uint(payload[3]) << 8);
    uint scg_len = uint(payload[4]) | (uint(payload[5]) << 8);

    if (lid == 0u) {
        tg_chan_ok[0] = decode_rice_chan(payload + 6u, sy_len, d.tile_w, d.tile_h, 8, tg_sy);
    } else if (lid == 1u) {
        tg_chan_ok[1] = decode_rice_chan(payload + 6u + sy_len, sco_len, d.tile_w, d.tile_h, 10, tg_sco);
    } else if (lid == 2u) {
        tg_chan_ok[2] = decode_rice_chan(payload + 6u + sy_len + sco_len, scg_len, d.tile_w, d.tile_h, 10, tg_scg);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!tg_chan_ok[0] || !tg_chan_ok[1] || !tg_chan_ok[2]) {
        if (lid == 0u) atomic_store_explicit(err_flag, 1u, memory_order_relaxed);
        return;
    }

    if (d.mode == 3u) {
        // MED scanline reconstruction: 3 channels reconstructed in parallel across lanes 0, 1, 2
        if (lid == 0u) {
            for (uint y = 0u; y < d.tile_h; ++y) {
                for (uint x = 0u; x < d.tile_w; ++x) {
                    uint i = y * d.tile_w + x;
                    int py = med_predict_i((x > 0u) ? int(tg_y[i - 1u]) : 0,
                                           (y > 0u) ? int(tg_y[i - d.tile_w]) : 0,
                                           (x > 0u && y > 0u) ? int(tg_y[i - d.tile_w - 1u]) : 0);
                    tg_y[i] = uchar((py + zigzag_decode_i(tg_sy[i])) & 0xFF);
                }
            }
        } else if (lid == 1u) {
            for (uint y = 0u; y < d.tile_h; ++y) {
                for (uint x = 0u; x < d.tile_w; ++x) {
                    uint i = y * d.tile_w + x;
                    int pco = med_predict_i((x > 0u) ? int(tg_co[i - 1u]) : 0,
                                            (y > 0u) ? int(tg_co[i - d.tile_w]) : 0,
                                            (x > 0u && y > 0u) ? int(tg_co[i - d.tile_w - 1u]) : 0);
                    tg_co[i] = short(pco + zigzag_decode_i(tg_sco[i]));
                }
            }
        } else if (lid == 2u) {
            for (uint y = 0u; y < d.tile_h; ++y) {
                for (uint x = 0u; x < d.tile_w; ++x) {
                    uint i = y * d.tile_w + x;
                    int pcg = med_predict_i((x > 0u) ? int(tg_cg[i - 1u]) : 0,
                                            (y > 0u) ? int(tg_cg[i - d.tile_w]) : 0,
                                            (x > 0u && y > 0u) ? int(tg_cg[i - d.tile_w - 1u]) : 0);
                    tg_cg[i] = short(pcg + zigzag_decode_i(tg_scg[i]));
                }
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);

        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w;
            uint y = i / d.tile_w;
            uchar r = 0, g = 0, b = 0;
            ycocgr_to_rgb8_i(int(tg_y[i]), int(tg_co[i]), int(tg_cg[i]), r, g, b);
            curr_u32[ulong(d.tile_y + y) * ulong(stride_u32) + ulong(d.tile_x + x)] =
                uint(b) | (uint(g) << 8) | (uint(r) << 16) | 0xFF000000u;
        }
    } else {
        // Mode 4: TEMPORAL_RICE (100% parallel across all 32 threads!)
        for (uint i = lid; i < pixels; i += 32u) {
            uint x = i % d.tile_w;
            uint y = i / d.tile_w;
            ulong px_idx = ulong(d.tile_y + y) * ulong(stride_u32) + ulong(d.tile_x + x);
            uint prev_px = curr_u32[px_idx];
            int py = 0, pco = 0, pcg = 0;
            rgb8_to_ycocgr_i((prev_px >> 16) & 0xFFu, (prev_px >> 8) & 0xFFu, prev_px & 0xFFu, py, pco, pcg);
            int yv = int(uchar((py + zigzag_decode_i(tg_sy[i])) & 0xFF));
            int cov = pco + zigzag_decode_i(tg_sco[i]);
            int cgv = pcg + zigzag_decode_i(tg_scg[i]);
            uchar r = 0, g = 0, b = 0;
            ycocgr_to_rgb8_i(yv, cov, cgv, r, g, b);
            curr_u32[px_idx] = uint(b) | (uint(g) << 8) | (uint(r) << 16) | 0xFF000000u;
        }
    }
}

kernel void cs_crc32c_segments(
    device const uchar* bgra [[buffer(0)]],
    device uint* seg_crcs [[buffer(1)]],
    constant uint* crc_table [[buffer(2)]],
    constant DecodeParams& params [[buffer(3)]],
    device const uchar* dirty_rows [[buffer(4)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint lid [[thread_index_in_threadgroup]])
{
    uint y_base = tgid.y * 32u;
    uint y = y_base + lid;
    bool row_dirty = (y < params.height) && (dirty_rows[y] != 0u);

    threadgroup atomic_uint tg_any_dirty;
    threadgroup uchar tg_row_dirty[32];
    if (lid == 0u) {
        atomic_store_explicit(&tg_any_dirty, 0u, memory_order_relaxed);
    }
    tg_row_dirty[lid] = row_dirty ? uchar(1) : uchar(0);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (row_dirty) {
        atomic_store_explicit(&tg_any_dirty, 1u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (atomic_load_explicit(&tg_any_dirty, memory_order_relaxed) == 0u) {
        return;
    }

    threadgroup uint sh_tbl[256];
    threadgroup uint sh_tile[32u * 33u];

    for (uint i = lid; i < 256u; i += 32u) {
        sh_tbl[i] = crc_table[i];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    uint seg_x = tgid.x * 256u;
    uint seg_end = min(seg_x + 256u, params.width);
    uint crc = 0xFFFFFFFFu;
    device const uint* bgra_u32 = reinterpret_cast<device const uint*>(bgra);
    uint stride_u32 = params.stride >> 2;

    for (uint x0 = seg_x; x0 < seg_end; x0 += 32u) {
        uint gx = x0 + lid;
        bool x_valid = (gx < seg_end);
        for (uint r = 0u; r < 32u; ++r) {
            if (tg_row_dirty[r] != 0u) {
                uint gy = y_base + r;
                sh_tile[r * 33u + lid] = x_valid
                    ? bgra_u32[ulong(gy) * ulong(stride_u32) + ulong(gx)]
                    : 0u;
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);

        if (row_dirty) {
            uint n = min(32u, seg_end - x0);
            uint row_off = lid * 33u;
            for (uint k = 0u; k < n; ++k) {
                uint px = sh_tile[row_off + k];
                uint b = px & 0xFFu;
                uint g = (px >> 8) & 0xFFu;
                uint r = (px >> 16) & 0xFFu;
                crc = (crc >> 8) ^ sh_tbl[(crc ^ r) & 0xFFu];
                crc = (crc >> 8) ^ sh_tbl[(crc ^ g) & 0xFFu];
                crc = (crc >> 8) ^ sh_tbl[(crc ^ b) & 0xFFu];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (row_dirty) {
        uint segs_x = (params.width + 255u) >> 8;
        seg_crcs[ulong(y) * ulong(segs_x) + ulong(tgid.x)] = crc ^ 0xFFFFFFFFu;
    }
}

kernel void cs_crc32c_rows(
    device const uchar* bgra [[buffer(0)]],
    device uint* row_crcs [[buffer(1)]],
    constant uint* crc_table [[buffer(2)]],
    constant DecodeParams& params [[buffer(3)]],
    device const uchar* dirty_rows [[buffer(4)]],
    uint y [[thread_position_in_grid]])
{
    if (y >= params.height || dirty_rows[y] == 0u) return;
    device const uchar* row = bgra + ulong(y) * ulong(params.stride);
    uint crc = 0xFFFFFFFFu;
    for (uint x = 0u; x < params.width; ++x) {
        uint b = row[x * 4u + 0u];
        uint g = row[x * 4u + 1u];
        uint r = row[x * 4u + 2u];
        crc = (crc >> 8) ^ crc_table[(crc ^ r) & 0xFFu];
        crc = (crc >> 8) ^ crc_table[(crc ^ g) & 0xFFu];
        crc = (crc >> 8) ^ crc_table[(crc ^ b) & 0xFFu];
    }
    row_crcs[y] = crc ^ 0xFFFFFFFFu;
}

vertex VideoVertex vs_quad(uint vid [[vertex_id]], constant float4* verts [[buffer(0)]]) {
    float4 v = verts[vid];
    VideoVertex out;
    out.position = float4(v.xy, 0.0, 1.0);
    out.texCoord = v.zw;
    return out;
}

fragment half4 fs_video_nearest(VideoVertex in [[stage_in]], texture2d<half> tex [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    half4 c = tex.sample(s, in.texCoord);
    return half4(c.rgb, 1.0h);
}

fragment half4 fs_video_linear(VideoVertex in [[stage_in]], texture2d<half> tex [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    half4 c = tex.sample(s, in.texCoord);
    return half4(c.rgb, 1.0h);
}

fragment half4 fs_overlay(VideoVertex in [[stage_in]], texture2d<half> tex [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    return tex.sample(s, in.texCoord);
}

struct BufVideoParams {
    uint width;
    uint height;
    uint stride_px;
    uint pad;
};

inline half4 unpack_bgra_u32(uint v) {
    half b = half(v & 0xFFu) * (1.0h / 255.0h);
    half g = half((v >> 8) & 0xFFu) * (1.0h / 255.0h);
    half r = half((v >> 16) & 0xFFu) * (1.0h / 255.0h);
    return half4(r, g, b, 1.0h);
}

fragment half4 fs_video_buf_nearest(
    VideoVertex in [[stage_in]],
    device const uint* px [[buffer(0)]],
    constant BufVideoParams& p [[buffer(1)]])
{
    int x = clamp(int(floor(in.texCoord.x * float(p.width))), 0, int(p.width) - 1);
    int y = clamp(int(floor(in.texCoord.y * float(p.height))), 0, int(p.height) - 1);
    return unpack_bgra_u32(px[ulong(y) * ulong(p.stride_px) + ulong(x)]);
}

fragment half4 fs_video_buf_linear(
    VideoVertex in [[stage_in]],
    device const uint* px [[buffer(0)]],
    constant BufVideoParams& p [[buffer(1)]])
{
    float fx = in.texCoord.x * float(p.width) - 0.5f;
    float fy = in.texCoord.y * float(p.height) - 0.5f;
    int x0 = int(floor(fx));
    int y0 = int(floor(fy));
    half tx = half(fx - float(x0));
    half ty = half(fy - float(y0));
    int max_x = int(p.width) - 1;
    int max_y = int(p.height) - 1;
    int x0c = clamp(x0, 0, max_x);
    int x1c = clamp(x0 + 1, 0, max_x);
    int y0c = clamp(y0, 0, max_y);
    int y1c = clamp(y0 + 1, 0, max_y);
    ulong r0 = ulong(y0c) * ulong(p.stride_px);
    ulong r1 = ulong(y1c) * ulong(p.stride_px);
    half4 c00 = unpack_bgra_u32(px[r0 + ulong(x0c)]);
    half4 c10 = unpack_bgra_u32(px[r0 + ulong(x1c)]);
    half4 c01 = unpack_bgra_u32(px[r1 + ulong(x0c)]);
    half4 c11 = unpack_bgra_u32(px[r1 + ulong(x1c)]);
    half4 top = mix(c00, c10, tx);
    half4 bot = mix(c01, c11, tx);
    return half4(mix(top, bot, ty).rgb, 1.0h);
}
