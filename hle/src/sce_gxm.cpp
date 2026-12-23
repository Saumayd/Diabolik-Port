#include "vitahle/hle_runtime.hpp"
#include "chapter_fade.hpp"
#include "chapter_atlas.hpp"
#include "monologue.hpp"
#include "gxm_gpu.hpp"
#include "vitarecomp/guest_execution.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vitahle {

namespace {
using namespace gxm;

bool mapped_image(const vitarecomp::GuestMemory &mem, const Image &image) {
    if (!image.base || !image.width || !image.height || image.width > image.pitch ||
        image.pitch > 4096 || image.height > 4096) return false;
    if (is_yuv420p3(image.swizzle) && ((image.pitch | image.height) & 1u)) return false;
    if (image.storage == TextureStorage::Indexed8 &&
        (!image.palette || !mem.is_mapped(image.palette, 256u * 4u))) return false;
    return mem.is_mapped(image.base, image_bytes(image));
}

std::uint32_t g_next_usse_offset = 0x10000000u;
std::uint32_t g_next_program_id = 0x100u;
std::uint32_t g_uniform_ring_base = 0u;
std::uint32_t g_uniform_ring_cursor = 0u;
constexpr std::uint32_t kUniformRingBytes = 1024u * 1024u;
std::unordered_map<std::uint32_t, std::uint32_t> g_registered_programs;

std::uint32_t reserve_uniform_scratch(vitarecomp::Runtime &rt, std::uint32_t bytes = 512u) {
    if (g_uniform_ring_base == 0u) {
        const std::int32_t uid = rt.memory().alloc_memblock("GxmUniformScratch", vitarecomp::MemBlockType::UserRw, kUniformRingBytes);
        g_uniform_ring_base = rt.memory().find_memblock(uid)->base;
        g_uniform_ring_cursor = 0u;
    }
    const std::uint32_t aligned = std::max(64u, (bytes + 63u) & ~63u);
    if (g_uniform_ring_cursor + aligned > kUniformRingBytes) {
        g_uniform_ring_cursor = 0u;
    }
    const std::uint32_t addr = g_uniform_ring_base + g_uniform_ring_cursor;
    g_uniform_ring_cursor += aligned;
    rt.memory().zero_bytes(addr, aligned);
    return addr;
}

std::uint32_t alloc_gxm_handle(vitarecomp::Runtime &rt, const char *name, std::uint32_t size = 256u) {
    const std::int32_t uid = rt.memory().alloc_memblock(name, vitarecomp::MemBlockType::UserRw, size);
    return rt.memory().find_memblock(uid)->base;
}

bool decode_texture_format(std::uint32_t fmt, Image &image) {
    const std::uint32_t base_fmt = fmt & 0x9F000000u;
    if (base_fmt == 0x90000000u) {
        image.force_opaque = true;
        switch (fmt & 0x0000F000u) {
        case 0x0000u:
        case 0x2000u: image.swizzle = PixelSwizzle::Yuv420p3; return true;
        case 0x1000u:
        case 0x3000u: image.swizzle = PixelSwizzle::Yvu420p3; return true;
        default: return false;
        }
    }
    const auto channels = fmt & 0xF000u;
    if (base_fmt == 0x85000000u) {
        // UBC1 is addressed in 4x4 blocks. Only the swizzled layout is implemented.
        if (!image.swizzled || (channels != 0 && channels != 0x4000u)) return false;
        image.storage = TextureStorage::Bc1;
        image.force_opaque = channels == 0x4000u;
        return true;
    }
    if (base_fmt == 0x95000000u) {
        image.storage = TextureStorage::Indexed8;
        image.force_opaque = (channels & 0x4000u) != 0;
    } else if (base_fmt == 0x0C000000u || base_fmt == 0x15000000u) {
        image.force_opaque = base_fmt == 0x15000000u;
        if (channels >= 0x4000u) return false;
    } else {
        return false;
    }
    switch (channels & ~0x4000u) {
    case 0x0000u: image.swizzle = PixelSwizzle::Abgr; return true;
    case 0x1000u: image.swizzle = PixelSwizzle::Argb; return true;
    case 0x2000u: image.swizzle = PixelSwizzle::Rgba; return true;
    case 0x3000u: image.swizzle = PixelSwizzle::Bgra; return true;
    default: return false;
    }
}

std::uint32_t morton2d(std::uint32_t x, std::uint32_t y) {
    auto part1by1 = [](std::uint32_t n) -> std::uint32_t {
        n &= 0x0000FFFFu;
        n = (n | (n << 8u)) & 0x00FF00FFu;
        n = (n | (n << 4u)) & 0x0F0F0F0Fu;
        n = (n | (n << 2u)) & 0x33333333u;
        n = (n | (n << 1u)) & 0x55555555u;
        return n;
    };
    // GXM interleaves y into the even bits and x into the odd bits.
    return (part1by1(x) << 1u) | part1by1(y);
}

std::uint32_t swizzled_index(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    // A rectangular texture is a sequence of power-of-two squares.
    const auto side = std::min(w, h);
    const auto mask = side - 1u;
    return ((x | y) & ~mask) * side + morton2d(x & mask, y & mask);
}

struct Bc1Block {
    std::uint32_t address = 0;
    std::uint32_t selectors = 0;
    std::array<std::uint32_t, 4> colors{};

    static std::uint32_t expand565(std::uint32_t color) {
        const auto r = color >> 11u, g = (color >> 5u) & 63u, b = color & 31u;
        return 0xFF000000u | ((b << 3u | b >> 2u) << 16u) |
               ((g << 2u | g >> 4u) << 8u) | (r << 3u | r >> 2u);
    }

    void decode(const vitarecomp::GuestMemory::AotFastView &fast, std::uint32_t addr) {
        address = addr;
        const auto endpoints = fast.load32(addr);
        selectors = fast.load32(addr + 4u);
        const auto first = endpoints & 0xFFFFu, second = endpoints >> 16u;
        colors[0] = expand565(first);
        colors[1] = expand565(second);
        const auto mix = [&](unsigned a, unsigned b) {
            std::uint32_t result = 0xFF000000u;
            for (unsigned shift = 0; shift < 24; shift += 8) {
                const auto c0 = (colors[0] >> shift) & 255u;
                const auto c1 = (colors[1] >> shift) & 255u;
                result |= ((a * c0 + b * c1) / (a + b)) << shift;
            }
            return result;
        };
        colors[2] = first > second ? mix(2, 1) : mix(1, 1);
        colors[3] = first > second ? mix(1, 2) : 0u;
    }

    std::uint32_t sample(const vitarecomp::GuestMemory::AotFastView &fast,
                         const Image &image, std::uint32_t x, std::uint32_t y) {
        const auto index = swizzled_index(x / 4u, y / 4u, (image.pitch + 3u) / 4u,
                                          (std::bit_ceil(image.height) + 3u) / 4u);
        const auto addr = image.base + index * 8u;
        if (addr != address) decode(fast, addr);
        const auto shift = 2u * ((y & 3u) * 4u + (x & 3u));
        return colors[(selectors >> shift) & 3u];
    }
};

struct AttrInfo {
    bool present = false;
    std::uint16_t stream_index = 0;
    std::uint16_t offset = 0;
    std::uint8_t format = 0;
    std::uint8_t component_count = 0;
    std::uint16_t reg_index = 0;
};

struct VertexProgramInfo {
    std::uint32_t header = 0;
    std::uint32_t stride = 0;
    bool textured = false;
    AttrInfo pos{};
    AttrInfo tex{};
    AttrInfo col{};
    std::int32_t mat_2d_camera_off = -1;
    std::int32_t mat_transform_off = -1;
    std::int32_t mvp_off = -1;
    std::int32_t uv_add0_off = -1;
    std::int32_t uv_add1_off = -1;
};

struct DrawState {
    Image target{};
    Image texture{};
    std::uint32_t vertices = 0;
    std::uint32_t stride = 0;
    bool textured = false;
    std::uint32_t vertex_program = 0;
    std::uint32_t fragment_program = 0;
    std::uint32_t vertex_default_uniform_buffer = 0;
    std::uint32_t fragment_default_uniform_buffer = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> vertex_uniform_buffers;
    std::unordered_map<std::uint32_t, std::uint32_t> fragment_uniform_buffers;
    std::unordered_map<std::uint32_t, Image> vertex_textures;
    std::unordered_map<std::uint32_t, Image> fragment_textures;
};

struct PrecomputedVertexState {
    std::uint32_t vertex_program = 0;
    std::uint32_t mem_block = 0;
    std::uint32_t default_uniform_buffer = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> uniform_buffers;
    std::unordered_map<std::uint32_t, Image> textures;
};

struct PrecomputedFragmentState {
    std::uint32_t fragment_program = 0;
    std::uint32_t mem_block = 0;
    std::uint32_t default_uniform_buffer = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> uniform_buffers;
    std::unordered_map<std::uint32_t, Image> textures;
};

struct PrecomputedDraw {
    std::uint32_t vertex_program = 0;
    std::uint32_t mem_block = 0;
    std::uint32_t prim_type = 0;
    std::uint32_t index_type = 0;
    std::uint32_t index_data = 0;
    std::uint32_t index_count = 0;
    std::uint32_t index_wrap = 0;
    std::uint32_t stream_data_array = 0;
    std::array<std::uint32_t, 16> vertex_streams{};
};

float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (static_cast<std::uint32_t>(h) & 0x8000u) << 16u;
    const std::uint32_t exp = (h >> 10u) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t out = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            out = sign;
        } else {
            int e = -14;
            std::uint32_t m = mant;
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            out = sign | (static_cast<std::uint32_t>(e + 127) << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        out = sign | 0x7F800000u | (mant << 13u);
    } else {
        out = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    return std::bit_cast<float>(out);
}

std::uint16_t float_to_half(float f) {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(f);
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16u) & 0x8000u);
    const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
    const std::uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) return sign;
    if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7C00u);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
}

bool is_valid_gxp(const vitarecomp::GuestMemory &mem, std::uint32_t prog) {
    return prog != 0u && mem.is_mapped(prog, 0x40u) && mem.read32(prog) == 0x00505847u;
}

std::uint32_t gxp_param_count(const vitarecomp::GuestMemory &mem, std::uint32_t prog) {
    if (!is_valid_gxp(mem, prog)) return 0u;
    const std::uint32_t count = mem.read32(prog + 0x24u);
    return count <= 512u ? count : 0u;
}

std::uint32_t gxp_params_base(const vitarecomp::GuestMemory &mem, std::uint32_t prog) {
    const auto rel = static_cast<std::int32_t>(mem.read32(prog + 0x28u));
    const auto base = static_cast<std::int64_t>(prog + 0x28u) + rel;
    if (base < 0 || base > UINT32_MAX) return 0u;
    return static_cast<std::uint32_t>(base);
}

std::uint32_t gxp_param_addr(const vitarecomp::GuestMemory &mem, std::uint32_t prog, std::uint32_t index) {
    const std::uint32_t count = gxp_param_count(mem, prog);
    if (index >= count) return 0u;
    const std::uint32_t base = gxp_params_base(mem, prog);
    if (!base) return 0u;
    const std::uint32_t addr = base + index * 16u;
    return mem.is_mapped(addr, 16u) ? addr : 0u;
}

std::string gxp_param_name(const vitarecomp::GuestMemory &mem, std::uint32_t param_addr) {
    if (!param_addr || !mem.is_mapped(param_addr, 16u)) return {};
    const auto rel = static_cast<std::int32_t>(mem.read32(param_addr));
    const auto name_addr_64 = static_cast<std::int64_t>(param_addr) + rel;
    if (name_addr_64 < 0 || name_addr_64 > UINT32_MAX) return {};
    const auto name_addr = static_cast<std::uint32_t>(name_addr_64);
    if (!mem.is_mapped(name_addr, 1u)) return {};
    return mem.read_c_string(name_addr, 256u);
}

std::uint32_t gxp_param_name_addr(const vitarecomp::GuestMemory &mem, std::uint32_t param_addr) {
    if (!param_addr || !mem.is_mapped(param_addr, 16u)) return 0u;
    const auto rel = static_cast<std::int32_t>(mem.read32(param_addr));
    const auto name_addr_64 = static_cast<std::int64_t>(param_addr) + rel;
    if (name_addr_64 < 0 || name_addr_64 > UINT32_MAX) return 0u;
    const auto name_addr = static_cast<std::uint32_t>(name_addr_64);
    return mem.is_mapped(name_addr, 1u) ? name_addr : 0u;
}

std::array<float, 16> read_mat4(const vitarecomp::GuestMemory &mem, std::uint32_t addr) {
    std::array<float, 16> m{};
    for (unsigned i = 0; i < 16u; ++i) {
        m[i] = std::bit_cast<float>(mem.read32(addr + i * 4u));
    }
    return m;
}

std::array<float, 4> mul_mat4_col(const std::array<float, 16> &m, const std::array<float, 4> &v) {
    // Column-major 4x4: columns are m[0..3], m[4..7], m[8..11], m[12..15]
    return {
        m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12] * v[3],
        m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13] * v[3],
        m[2] * v[0] + m[6] * v[1] + m[10] * v[2] + m[14] * v[3],
        m[3] * v[0] + m[7] * v[1] + m[11] * v[2] + m[15] * v[3],
    };
}

std::array<float, 4> mul_mat4_row(const std::array<float, 16> &m, const std::array<float, 4> &v) {
    // Row-major / Cg mul(M, v) where rows are m[0..3], m[4..7], m[8..11], m[12..15]
    return {
        m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3] * v[3],
        m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7] * v[3],
        m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11] * v[3],
        m[12] * v[0] + m[13] * v[1] + m[14] * v[2] + m[15] * v[3],
    };
}

float edge(const Vertex &a, const Vertex &b, float x, float y) {
    return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

std::uint32_t sample_yuv420p3_abgr(const vitarecomp::GuestMemory::AotFastView &fast,
                                   const Image &texture, std::uint32_t tx, std::uint32_t ty) {
    const std::uint32_t y_size = texture.pitch * texture.height;
    const std::uint32_t uv_pitch = texture.pitch / 2u;
    const std::uint32_t uv_size = uv_pitch * (texture.height / 2u);
    const std::uint8_t y_val = fast.load8(texture.base + ty * texture.pitch + tx);
    const std::uint32_t uv_off = (ty >> 1u) * uv_pitch + (tx >> 1u);
    const std::uint32_t plane1 = texture.base + y_size + uv_off;
    const std::uint32_t plane2 = plane1 + uv_size;
    const std::uint8_t u_val = fast.load8(texture.swizzle == PixelSwizzle::Yuv420p3 ? plane1 : plane2);
    const std::uint8_t v_val = fast.load8(texture.swizzle == PixelSwizzle::Yuv420p3 ? plane2 : plane1);
    if (y_val == 0u && u_val == 0u && v_val == 0u) {
        return 0xFF000000u;
    }
    const int c = static_cast<int>(y_val) - 16;
    const int d = static_cast<int>(u_val) - 128;
    const int e = static_cast<int>(v_val) - 128;
    const auto clamp_u8 = [](int v) -> std::uint32_t {
        return static_cast<std::uint32_t>(std::clamp(v, 0, 255));
    };
    const std::uint32_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
    const std::uint32_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
    const std::uint32_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);
    return 0xFF000000u | (b << 16u) | (g << 8u) | r;
}

std::uint32_t swizzle_to_abgr(std::uint32_t pixel, PixelSwizzle swizzle) {
    switch (swizzle) {
    case PixelSwizzle::Abgr:
        return pixel;
    case PixelSwizzle::Argb:
        return (pixel & 0xFF00FF00u) | ((pixel & 0xFFu) << 16u) | ((pixel >> 16u) & 0xFFu);
    case PixelSwizzle::Rgba:
        return ((pixel & 0xFFu) << 24u) | ((pixel & 0xFF00u) << 8u) |
               ((pixel >> 8u) & 0xFF00u) | ((pixel >> 24u) & 0xFFu);
    case PixelSwizzle::Bgra:
        return (pixel >> 8u) | ((pixel & 0xFFu) << 24u);
    case PixelSwizzle::Yuv420p3:
    case PixelSwizzle::Yvu420p3:
        break;
    }
    return pixel;
}

float blend_factor_val(std::uint8_t factor, float sr, float sa, float dr, float da, bool is_alpha) {
    switch (factor) {
    case 0: return 0.0f; // ZERO
    case 1: return 1.0f; // ONE
    case 2: return is_alpha ? sa : sr; // SRC_COLOR
    case 3: return 1.0f - (is_alpha ? sa : sr); // ONE_MINUS_SRC_COLOR
    case 4: return sa; // SRC_ALPHA
    case 5: return 1.0f - sa; // ONE_MINUS_SRC_ALPHA
    case 6: return is_alpha ? da : dr; // DST_COLOR
    case 7: return 1.0f - (is_alpha ? da : dr); // ONE_MINUS_DST_COLOR
    case 8: return da; // DST_ALPHA
    case 9: return 1.0f - da; // ONE_MINUS_DST_ALPHA
    case 10: return std::min(sa, 1.0f - da); // SRC_ALPHA_SATURATE
    case 11: return 1.0f - sa; // ONE_MINUS_SRC_ALPHA (alt)
    default: return 1.0f;
    }
}

std::uint32_t apply_blend(std::uint32_t src_abgr, std::uint32_t dst_abgr, const FragmentProgramInfo *fp) {
    if (!fp || (fp->color_func == 0u && fp->alpha_func == 0u)) {
        return src_abgr;
    }
    const float sr = static_cast<float>(src_abgr & 0xFFu) / 255.0f;
    const float sg = static_cast<float>((src_abgr >> 8u) & 0xFFu) / 255.0f;
    const float sb = static_cast<float>((src_abgr >> 16u) & 0xFFu) / 255.0f;
    const float sa = static_cast<float>((src_abgr >> 24u) & 0xFFu) / 255.0f;

    const float dr = static_cast<float>(dst_abgr & 0xFFu) / 255.0f;
    const float dg = static_cast<float>((dst_abgr >> 8u) & 0xFFu) / 255.0f;
    const float db = static_cast<float>((dst_abgr >> 16u) & 0xFFu) / 255.0f;
    const float da = static_cast<float>((dst_abgr >> 24u) & 0xFFu) / 255.0f;

    auto combine = [](std::uint8_t func, float s, float sf, float d, float df) -> float {
        switch (func) {
        case 0: return s; // NONE
        case 1: return s * sf + d * df; // ADD
        case 2: return s * sf - d * df; // SUBTRACT
        case 3: return d * df - s * sf; // REVERSE_SUBTRACT
        case 4: return std::min(s, d); // MIN
        case 5: return std::max(s, d); // MAX
        default: return s * sf + d * df;
        }
    };

    float or_f = sr, og_f = sg, ob_f = sb, oa_f = sa;
    if (fp->color_func != 0u) {
        const float sfr = blend_factor_val(fp->color_src, sr, sa, dr, da, false);
        const float dfr = blend_factor_val(fp->color_dst, sr, sa, dr, da, false);
        const float sfg = blend_factor_val(fp->color_src, sg, sa, dg, da, false);
        const float dfg = blend_factor_val(fp->color_dst, sg, sa, dg, da, false);
        const float sfb = blend_factor_val(fp->color_src, sb, sa, db, da, false);
        const float dfb = blend_factor_val(fp->color_dst, sb, sa, db, da, false);
        or_f = combine(fp->color_func, sr, sfr, dr, dfr);
        og_f = combine(fp->color_func, sg, sfg, dg, dfg);
        ob_f = combine(fp->color_func, sb, sfb, db, dfb);
    }
    if (fp->alpha_func != 0u) {
        const float sfa = blend_factor_val(fp->alpha_src, sr, sa, dr, da, true);
        const float dfa = blend_factor_val(fp->alpha_dst, sr, sa, dr, da, true);
        oa_f = combine(fp->alpha_func, sa, sfa, da, dfa);
    }

    auto to_u8 = [](float x) -> std::uint32_t {
        return static_cast<std::uint32_t>(std::clamp(x, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return to_u8(or_f) | (to_u8(og_f) << 8u) | (to_u8(ob_f) << 16u) | (to_u8(oa_f) << 24u);
}

struct Pipeline {
    using Clock = std::chrono::steady_clock;
    const bool stats = std::getenv("DIABOLIK_GXM_STATS") != nullptr;
    Clock::duration render_time{};
    Clock::time_point last_frame{};
    std::array<std::uint64_t, 501> gaps_ms{};
    std::uint64_t max_us = 0, slow = 0;
    void submitted() {
        ++frames;
        if (!stats) return;
        const auto now = Clock::now();
        if (frames > 1) {
            const auto us = std::uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                now - last_frame).count());
            max_us = std::max(max_us, us);
            slow += us > 50000;
            ++gaps_ms[std::min<std::uint64_t>((us + 500) / 1000, gaps_ms.size() - 1)];
        }
        last_frame = now;
    }
    unsigned percentile(unsigned percent) const {
        auto rank = ((frames - 1) * percent + 99) / 100;
        for (unsigned i = 0; i < gaps_ms.size(); ++i) {
            if (gaps_ms[i] >= rank) return i;
            rank -= gaps_ms[i];
        }
        return gaps_ms.size() - 1;
    }
    std::uint64_t frames = 0, draws = 0, rejected = 0, gpu_draws = 0, software_draws = 0;
    ~Pipeline() {
        // Display queue submissions include loading and scene transitions.
        if (stats && frames > 1) std::cerr << "[GXM stats] submit_ms_p50=" << percentile(50)
            << " p95=" << percentile(95) << " p99=" << percentile(99)
            << " over_50ms=" << slow << " worst_ms=" << max_us / 1000.0 << '\n';
        if (stats) std::cerr << "[GXM stats] frames=" << frames << " draws=" << draws
                             << " rejected=" << rejected << " gpu=" << gpu_draws
                             << " software=" << software_draws << " render_ms="
                             << std::chrono::duration_cast<std::chrono::milliseconds>(render_time).count() << '\n';
    }

    bool create_device = false;
    std::shared_ptr<gxm::SharedGpu> shared;
    std::shared_ptr<Gpu> gpu;
    std::vector<Vertex> vertices;
    void finish(vitarecomp::GuestMemory &mem) {
        if (!gpu) return;
        const auto start = stats ? Clock::now() : Clock::time_point{};
        gpu->finish(mem);
        if (stats) render_time += Clock::now() - start;
    }
    bool limited_v = false;
    ChapterFade chapter_fade;
    std::unordered_map<std::uint32_t, Image> surfaces, textures;
    std::unordered_map<std::uint32_t, std::pair<std::uint32_t, bool>> layouts;
    std::unordered_map<std::uint32_t, VertexProgramInfo> vertex_programs;
    std::unordered_map<std::uint32_t, FragmentProgramInfo> fragment_programs;
    std::unordered_map<std::uint32_t, DrawState> contexts;
    std::unordered_map<std::uint32_t, PrecomputedVertexState> precomputed_vertex_states;
    std::unordered_map<std::uint32_t, PrecomputedFragmentState> precomputed_fragment_states;
    std::unordered_map<std::uint32_t, PrecomputedDraw> precomputed_draws;
    std::unordered_set<std::string> logged_param_names;
    std::unordered_set<std::uint32_t> unsupported_tex_formats;
    bool reported_draw = false;
    std::unordered_set<std::uint64_t> diagnostic;
    bool reported_texture_draw = false;
    bool reported_offscreen_draw = false;
    std::uint32_t offscreen_vp = 0u;
    std::uint32_t offscreen_fp = 0u;
    std::uint32_t current_scene_target = 0;
    int scene_draw_count = 0;
};

bool gxm_trace_enabled() {
    static const bool enabled = std::getenv("DIABOLIK_GXM_TRACE") != nullptr;
    return enabled;
}

std::array<float, 4> read_attr_vec4(const vitarecomp::GuestMemory &mem, std::uint32_t addr, const AttrInfo &attr,
                                    const std::array<float, 4> &defaults) {
    std::array<float, 4> out = defaults;
    if (!attr.present) return out;
    const std::uint32_t base = addr + attr.offset;
    const std::uint8_t n = std::min<std::uint8_t>(attr.component_count, 4u);
    if (attr.format == 9u) { // F32
        if (!mem.is_mapped(base, n * 4u)) return out;
        for (std::uint8_t i = 0; i < n; ++i) {
            out[i] = std::bit_cast<float>(mem.read32(base + i * 4u));
        }
    } else if (attr.format == 8u) { // F16
        if (!mem.is_mapped(base, n * 2u)) return out;
        for (std::uint8_t i = 0; i < n; ++i) {
            out[i] = half_to_float(mem.read16(base + i * 2u));
        }
    } else if (attr.format == 4u || attr.format == 0u) { // U8N / U8
        if (!mem.is_mapped(base, n)) return out;
        for (std::uint8_t i = 0; i < n; ++i) {
            const float v = static_cast<float>(mem.read8(base + i));
            out[i] = (attr.format == 4u) ? (v / 255.0f) : v;
        }
    }
    return out;
}

bool draw(vitarecomp::Runtime &rt, Pipeline &pipeline, const DrawState &state, std::uint32_t primitive,
          std::uint32_t index_format, std::uint32_t indices, std::uint32_t count) {
    auto &mem = rt.memory();
    const auto &target = state.target;
    const auto &texture = state.texture;
    const bool strip = (primitive == 0x0C000000u);
    const bool fan = (primitive == 0x10000000u);
    const auto index_bytes = index_format == 0u ? 2u : 4u;
    if ((!strip && !fan && primitive != 0u) || (index_format != 0u && index_format != 0x01000000u) ||
        !state.vertices || count < 3 || count > 65536 || !mapped_image(mem, target) ||
        !mem.is_mapped(indices, count * index_bytes)) {
        return false;
    }

    const auto vp_it = pipeline.vertex_programs.find(state.vertex_program);
    const VertexProgramInfo *vp = (vp_it != pipeline.vertex_programs.end()) ? &vp_it->second : nullptr;
    const auto fp_it = pipeline.fragment_programs.find(state.fragment_program);
    const FragmentProgramInfo *fp = (fp_it != pipeline.fragment_programs.end()) ? &fp_it->second : nullptr;

    const bool has_tex = state.textured && mapped_image(mem, texture);
    if (state.textured && !has_tex) return false;

    const std::uint32_t vub = state.vertex_default_uniform_buffer;
    const bool has_cam = vp && vp->mat_2d_camera_off >= 0 && vub != 0u &&
                         mem.is_mapped(vub + static_cast<std::uint32_t>(vp->mat_2d_camera_off), 64u);
    const bool has_xform = vp && vp->mat_transform_off >= 0 && vub != 0u &&
                           mem.is_mapped(vub + static_cast<std::uint32_t>(vp->mat_transform_off), 64u);
    const bool has_mvp = vp && vp->mvp_off >= 0 && vub != 0u &&
                         mem.is_mapped(vub + static_cast<std::uint32_t>(vp->mvp_off), 64u);
    const auto mat_cam = has_cam ? read_mat4(mem, vub + static_cast<std::uint32_t>(vp->mat_2d_camera_off))
                                 : std::array<float, 16>{};
    const auto mat_xform = has_xform ? read_mat4(mem, vub + static_cast<std::uint32_t>(vp->mat_transform_off))
                                     : std::array<float, 16>{};
    const auto mat_mvp = has_mvp ? read_mat4(mem, vub + static_cast<std::uint32_t>(vp->mvp_off))
                                 : std::array<float, 16>{};

    float uv_add_u = 0.0f, uv_add_v = 0.0f;
    if (vp && vp->uv_add0_off >= 0 && vub != 0u &&
        mem.is_mapped(vub + static_cast<std::uint32_t>(vp->uv_add0_off), 8u)) {
        uv_add_u = std::bit_cast<float>(mem.read32(vub + static_cast<std::uint32_t>(vp->uv_add0_off)));
        uv_add_v = std::bit_cast<float>(mem.read32(vub + static_cast<std::uint32_t>(vp->uv_add0_off) + 4u));
    }

    std::array<float, 4> frag_color{1.0f, 1.0f, 1.0f, 1.0f};
    const std::uint32_t fub = state.fragment_default_uniform_buffer;
    if (fp && fub != 0u) {
        if (fp->color_off >= 0) {
            const std::uint32_t addr = fub + static_cast<std::uint32_t>(fp->color_off);
            if (fp->color_is_f16 && mem.is_mapped(addr, 8u)) {
                for (unsigned i = 0; i < 4u; ++i) frag_color[i] = half_to_float(mem.read16(addr + i * 2u));
            } else if (!fp->color_is_f16 && mem.is_mapped(addr, 16u)) {
                for (unsigned i = 0; i < 4u; ++i) frag_color[i] = std::bit_cast<float>(mem.read32(addr + i * 4u));
            }
        } else if (fp->param_color_all_off >= 0) {
            const std::uint32_t addr = fub + static_cast<std::uint32_t>(fp->param_color_all_off);
            if (mem.is_mapped(addr, 16u)) {
                for (unsigned i = 0; i < 4u; ++i) frag_color[i] = std::bit_cast<float>(mem.read32(addr + i * 4u));
            }
        } else if (fp->mod_color_off >= 0) {
            const std::uint32_t addr = fub + static_cast<std::uint32_t>(fp->mod_color_off);
            if (mem.is_mapped(addr, 16u)) {
                for (unsigned i = 0; i < 4u; ++i) frag_color[i] = std::bit_cast<float>(mem.read32(addr + i * 4u));
            }
        }
    } else if (!state.textured && (!vp || !vp->col.present)) {
        // Untextured clear pass without uniform color defaults to opaque black.
        frag_color = {0.0f, 0.0f, 0.0f, 1.0f};
    }

    auto &vertices = pipeline.vertices;
    vertices.clear();
    vertices.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto index = index_bytes == 2 ? mem.read16(indices + i * 2u) : mem.read32(indices + i * 4u);
        const auto address = std::uint64_t{state.vertices} + std::uint64_t{index} * state.stride;
        if (address > UINT32_MAX - state.stride || !mem.is_mapped(static_cast<std::uint32_t>(address), state.stride))
            return false;
        const auto base = static_cast<std::uint32_t>(address);

        std::array<float, 4> pos{0.0f, 0.0f, 0.0f, 1.0f};
        if (vp && vp->pos.present) {
            pos = read_attr_vec4(mem, base, vp->pos, {0.0f, 0.0f, 0.0f, 1.0f});
        } else {
            pos[0] = std::bit_cast<float>(mem.read32(base));
            pos[1] = std::bit_cast<float>(mem.read32(base + 4u));
        }

        if (has_xform) {
            // Check whether matrix translation sits in row-major [3,7,11] or column-major [12,13,14].
            const bool col_major = (std::abs(mat_xform[15] - 1.0f) < 1e-3f &&
                                    (std::abs(mat_xform[12]) > 1e-4f || std::abs(mat_xform[13]) > 1e-4f ||
                                     (std::abs(mat_xform[3]) < 1e-4f && std::abs(mat_xform[7]) < 1e-4f)));
            pos = col_major ? mul_mat4_col(mat_xform, pos) : mul_mat4_row(mat_xform, pos);
        }
        if (has_cam) {
            const bool col_major = (std::abs(mat_cam[15] - 1.0f) < 1e-3f &&
                                    (std::abs(mat_cam[12]) > 1e-4f || std::abs(mat_cam[13]) > 1e-4f ||
                                     (std::abs(mat_cam[3]) < 1e-4f && std::abs(mat_cam[7]) < 1e-4f)));
            pos = col_major ? mul_mat4_col(mat_cam, pos) : mul_mat4_row(mat_cam, pos);
        } else if (has_mvp) {
            const bool col_major = (std::abs(mat_mvp[15] - 1.0f) < 1e-3f &&
                                    (std::abs(mat_mvp[12]) > 1e-4f || std::abs(mat_mvp[13]) > 1e-4f ||
                                     (std::abs(mat_mvp[3]) < 1e-4f && std::abs(mat_mvp[7]) < 1e-4f)));
            pos = col_major ? mul_mat4_col(mat_mvp, pos) : mul_mat4_row(mat_mvp, pos);
        }

        const float inv_w = (std::abs(pos[3]) > 1e-6f) ? (1.0f / pos[3]) : 1.0f;
        const float ndc_x = pos[0] * inv_w;
        const float ndc_y = pos[1] * inv_w;

        float u = 0.0f, v = 0.0f;
        if (has_tex) {
            if (vp && vp->tex.present) {
                const auto uv = read_attr_vec4(mem, base, vp->tex, {0.0f, 0.0f, 0.0f, 1.0f});
                u = uv[0] + uv_add_u;
                v = uv[1] + uv_add_v;
            } else if (state.stride >= 20u) {
                u = std::bit_cast<float>(mem.read32(base + 12u)) + uv_add_u;
                v = std::bit_cast<float>(mem.read32(base + 16u)) + uv_add_v;
            }
        }

        std::array<float, 4> vcol{1.0f, 1.0f, 1.0f, 1.0f};
        if (vp && vp->col.present) {
            vcol = read_attr_vec4(mem, base, vp->col, {1.0f, 1.0f, 1.0f, 1.0f});
        }
        if (!std::isfinite(ndc_x) || !std::isfinite(ndc_y) || !std::isfinite(u) || !std::isfinite(v)) {
            return false;
        }

        vertices.push_back({
            (ndc_x + 1.0f) * target.width * 0.5f,
            (1.0f - ndc_y) * target.height * 0.5f,
            u,
            v,
            std::clamp(vcol[0] * frag_color[0], 0.0f, 1.0f),
            std::clamp(vcol[1] * frag_color[1], 0.0f, 1.0f),
            std::clamp(vcol[2] * frag_color[2], 0.0f, 1.0f),
            std::clamp(vcol[3] * frag_color[3], 0.0f, 1.0f),
        });
    }

    if (pipeline.limited_v && has_tex && !strip && !fan && state.stride == 24 &&
        target.width == 960 && target.height == 544 && texture.width == 512 &&
        texture.height == 256 && count >= 180)
        fit_monologue_rows(std::span{vertices});
    if (pipeline.limited_v && has_tex && !strip && !fan && count % 6 == 0 &&
        texture.width == 1024 && (texture.height == 872 ||
        (texture.height == 464 && mem.is_mapped(ChapterFade::scene_address, 4) &&
         (menu_scene(mem.read32(ChapterFade::scene_address)) == 0x070d1e06 ||
          mem.read32(ChapterFade::scene_address) == 0x000b0006)))) {
        for (unsigned i = 0; i < count; i += 6)
            restore_chapter_sprite(std::span<Vertex, 6>(vertices.data() + i, 6), float(texture.height));
    }
    if (pipeline.limited_v && target.width == 960 && target.height == 544) {
        if (has_tex && fan && count == 4 && texture.width == 960 && texture.height == 544 &&
            fp && !fp->color_func && !fp->alpha_func && mem.is_mapped(ChapterFade::scene_address, 4)) {
            pipeline.chapter_fade.begin_composite(target.base, mem.read32(ChapterFade::scene_address));
        } else if (!has_tex && count == 6 && fp && fp->color_func == 1 &&
                   fp->color_src == 4 && fp->color_dst == 5 && pipeline.chapter_fade.armed) {
            // Match the guest's full-screen black triangle pair at 254/255 alpha.
            // A changing fade, tinted overlay or smaller menu panel must still draw.
            unsigned corners = 0;
            for (const auto &v : vertices) {
                if (v.r != 0 || v.g != 0 || v.b != 0 || std::abs(v.a - 254.f / 255.f) > 0.001f ||
                    std::min(std::abs(v.x), std::abs(v.x - 960.f)) > 1.f ||
                    std::min(std::abs(v.y), std::abs(v.y - 544.f)) > 1.f) {
                    corners = 0;
                    break;
                }
                corners |= 1u << ((v.x > 480.f ? 1u : 0u) + (v.y > 272.f ? 2u : 0u));
            }
            if (corners == 15 && pipeline.chapter_fade.suppress_blackout(target.base)) return true;
        }
    }
    if (pipeline.create_device) {
        pipeline.create_device = false;
        pipeline.gpu = create_gpu(pipeline.stats, pipeline.shared ? rt.sdl_renderer() : nullptr);
        if (pipeline.shared) {
            pipeline.shared->gpu = pipeline.gpu;
            if (pipeline.gpu && pipeline.gpu->native_presentation())
                pipeline.gpu->pending = pipeline.shared->pending;
        }
    }
    if (pipeline.gpu) {
        if (pipeline.gpu->draw(mem, target, has_tex ? &texture : nullptr, vertices,
                               strip, fan, fp ? *fp : FragmentProgramInfo{})) {
            ++pipeline.gpu_draws;
            return true;
        }
        // Any CPU draw must see all preceding GPU writes, even in a mixed scene.
        pipeline.finish(mem);
    }
    ++pipeline.software_draws;
    auto fast = mem.aot_fast_view();
    // Fast path for full-screen / large untextured solid clears (e.g., 3-vertex fullscreen triangle)
    if (!has_tex && (!fp || (fp->color_func == 0u && fp->alpha_func == 0u)) && count == 3) {
        const auto &a = vertices[0], &b = vertices[1], &c = vertices[2];
        if (std::abs(a.r - b.r) < 1e-4f && std::abs(a.r - c.r) < 1e-4f &&
            std::abs(a.g - b.g) < 1e-4f && std::abs(a.g - c.g) < 1e-4f &&
            std::abs(a.b - b.b) < 1e-4f && std::abs(a.b - c.b) < 1e-4f &&
            std::abs(a.a - b.a) < 1e-4f && std::abs(a.a - c.a) < 1e-4f) {
            const auto tr = static_cast<std::uint32_t>(std::clamp(a.r, 0.0f, 1.0f) * 255.0f + 0.5f);
            const auto tg = static_cast<std::uint32_t>(std::clamp(a.g, 0.0f, 1.0f) * 255.0f + 0.5f);
            const auto tb = static_cast<std::uint32_t>(std::clamp(a.b, 0.0f, 1.0f) * 255.0f + 0.5f);
            const auto ta = static_cast<std::uint32_t>(std::clamp(a.a, 0.0f, 1.0f) * 255.0f + 0.5f);
            const std::uint32_t fill_abgr = tr | (tg << 8u) | (tb << 16u) | (ta << 24u);
            const auto area = edge(a, b, c.x, c.y);
            if (std::abs(area) >= 1e-6f) {
                const float minx = std::min({a.x, b.x, c.x});
                const float miny = std::min({a.y, b.y, c.y});
                const float maxx = std::max({a.x, b.x, c.x});
                const float maxy = std::max({a.y, b.y, c.y});
                if (minx <= 0.0f && miny <= 0.0f && maxx >= static_cast<float>(target.width) &&
                    maxy >= static_cast<float>(target.height) &&
                    edge(b, c, 0.5f, 0.5f) / area >= 0.0f && edge(c, a, 0.5f, 0.5f) / area >= 0.0f &&
                    edge(b, c, target.width - 0.5f, target.height - 0.5f) / area >= 0.0f &&
                    edge(c, a, target.width - 0.5f, target.height - 0.5f) / area >= 0.0f) {
                    for (std::uint32_t y = 0; y < target.height; ++y) {
                        const std::uint32_t row = target.base + y * target.pitch * 4u;
                        if (fill_abgr == 0u) {
                            mem.zero_bytes(row, target.width * 4u);
                            continue;
                        }
                        for (std::uint32_t x = 0; x < target.width; ++x) {
                            fast.store32(row + x * 4u, fill_abgr);
                        }
                    }
                    return true;
                }
            }
        }
    }
    // Movies use either edge coordinates or the last pixel index as their extent.
    if (has_tex && !strip && !fan && count == 6 && !texture.tiled && !texture.swizzled &&
        is_yuv420p3(texture.swizzle) && texture.width == target.width && texture.height == target.height &&
        target.width > 1 && target.height > 1) {
        const auto near_f = [](float a, float b) { return std::abs(a - b) < 1e-3f; };
        float fw = 0, fh = 0;
        for (const auto &v : vertices) {
            fw = std::max(fw, v.x);
            fh = std::max(fh, v.y);
        }
        const auto &color = vertices.front();
        bool rect_quad = (near_f(fw, target.width) || near_f(fw, target.width - 1)) &&
                         (near_f(fh, target.height) || near_f(fh, target.height - 1));
        for (const auto &vx : vertices) {
            if (!rect_quad || vx.r != color.r || vx.g != color.g || vx.b != color.b || vx.a != color.a ||
                (!near_f(vx.x, 0.0f) && !near_f(vx.x, fw)) ||
                (!near_f(vx.y, 0.0f) && !near_f(vx.y, fh)) ||
                !near_f(vx.u, vx.x / fw) || !near_f(vx.v, vx.y / fh)) {
                rect_quad = false;
                break;
            }
        }
        auto tri_covers = [&](const Vertex &p0, const Vertex &p1, const Vertex &p2, float px, float py) {
            const float area = edge(p0, p1, p2.x, p2.y);
            if (std::abs(area) < 1e-3f) return false;
            const float w0 = edge(p1, p2, px, py) / area;
            const float w1 = edge(p2, p0, px, py) / area;
            const float w2 = edge(p0, p1, px, py) / area;
            return w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f;
        };
        if (rect_quad &&
            (tri_covers(vertices[0], vertices[1], vertices[2], 0.5f, 0.5f) ||
             tri_covers(vertices[3], vertices[4], vertices[5], 0.5f, 0.5f)) &&
            (tri_covers(vertices[0], vertices[1], vertices[2], fw - 0.5f, 0.5f) ||
             tri_covers(vertices[3], vertices[4], vertices[5], fw - 0.5f, 0.5f)) &&
            (tri_covers(vertices[0], vertices[1], vertices[2], 0.5f, fh - 0.5f) ||
             tri_covers(vertices[3], vertices[4], vertices[5], 0.5f, fh - 0.5f)) &&
            (tri_covers(vertices[0], vertices[1], vertices[2], fw - 0.5f, fh - 0.5f) ||
             tri_covers(vertices[3], vertices[4], vertices[5], fw - 0.5f, fh - 0.5f))) {
            Image region = target;
            region.width = static_cast<std::uint32_t>(std::round(fw));
            region.height = static_cast<std::uint32_t>(std::round(fh));
            if (region.width == target.width && region.height == target.height &&
                near_f(color.r, 1) && near_f(color.g, 1) && near_f(color.b, 1) && near_f(color.a, 1) &&
                (!fp || (!fp->color_func && !fp->alpha_func))) {
                for (std::uint32_t y = 0; y < target.height; ++y) {
                    const std::uint32_t row = target.base + y * target.pitch * 4u;
                    for (std::uint32_t x = 0; x < target.width; ++x) {
                        fast.store32(row + x * 4u, sample_yuv420p3_abgr(fast, texture, x, y));
                    }
                }
                return true;
            }
        }
    }
    // Fast path for full-screen 1:1 opaque textured copy (e.g., offscreen RT -> display buffer)
    if (has_tex && fan && count == 4 && texture.storage == TextureStorage::Direct &&
        !texture.tiled && !texture.swizzled && !is_yuv420p3(texture.swizzle) &&
        (!fp || (fp->color_func == 0u && fp->alpha_func == 0u)) &&
        texture.width == target.width && texture.height == target.height) {
        const auto &v0 = vertices[0], &v1 = vertices[1], &v2 = vertices[2], &v3 = vertices[3];
        const auto near_f = [](float a, float b) { return std::abs(a - b) < 1e-3f; };
        const auto unit_col = [&](const Vertex &vx) {
            return near_f(vx.r, 1.0f) && near_f(vx.g, 1.0f) && near_f(vx.b, 1.0f) && near_f(vx.a, 1.0f);
        };
        const float fw = static_cast<float>(target.width);
        const float fh = static_cast<float>(target.height);
        if (unit_col(v0) && unit_col(v1) && unit_col(v2) && unit_col(v3) &&
            near_f(v0.x, 0.0f) && near_f(v0.y, fh) && near_f(v0.u, 0.0f) && near_f(v0.v, 1.0f) &&
            near_f(v1.x, fw) && near_f(v1.y, fh) && near_f(v1.u, 1.0f) && near_f(v1.v, 1.0f) &&
            near_f(v2.x, fw) && near_f(v2.y, 0.0f) && near_f(v2.u, 1.0f) && near_f(v2.v, 0.0f) &&
            near_f(v3.x, 0.0f) && near_f(v3.y, 0.0f) && near_f(v3.u, 0.0f) && near_f(v3.v, 0.0f)) {
            for (std::uint32_t y = 0; y < target.height; ++y) {
                const std::uint32_t src_row = texture.base + y * texture.pitch * 4u;
                const std::uint32_t dst_row = target.base + y * target.pitch * 4u;
                if (texture.swizzle == PixelSwizzle::Abgr && !texture.force_opaque &&
                    (src_row > dst_row ? src_row - dst_row : dst_row - src_row) >= target.width * 4u) {
                    // mapped_image verified the range. A host pointer is only
                    // contiguous through the end of its guest page.
                    using Memory = vitarecomp::GuestMemory;
                    const auto bytes = target.width * 4u;
                    for (std::uint32_t i = 0; i < bytes;) {
                        const auto chunk = std::min(bytes - i, Memory::kPageSize - ((src_row + i) & Memory::kPageMask));
                        const auto *source = mem.host_ptr(src_row + i);
                        if (!source) return false;
                        mem.write_bytes(dst_row + i, {source, chunk});
                        i += chunk;
                    }
                    continue;
                }
                for (std::uint32_t x = 0; x < target.width; ++x) {
                    std::uint32_t texel = swizzle_to_abgr(fast.load32(src_row + x * 4u), texture.swizzle);
                    if (texture.force_opaque) texel |= 0xFF000000u;
                    fast.store32(dst_row + x * 4u, texel);
                }
            }
            return true;
        }
    }
    Bc1Block bc1; // The guest may rewrite texture data between draws.
    const std::uint32_t step = strip ? 1u : (fan ? 1u : 3u);
    for (std::uint32_t i = 0; i + 2 < count; i += step) {
        const auto &a = fan ? vertices[0] : vertices[i];
        const auto &b = vertices[i + 1];
        const auto &c = vertices[i + 2];
        const auto area = edge(a, b, c.x, c.y);
        if (std::abs(area) < 1e-6f) continue;
        const int left = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
        const int top = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
        const int right = std::min(static_cast<int>(target.width), static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
        const int bottom = std::min(static_cast<int>(target.height), static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
        if (left >= right || top >= bottom) continue;
        // Match D3D's top-left rule. A shared diagonal belongs to only one
        // triangle, otherwise the software fallback blends that seam twice.
        const auto inclusive = [area](const Vertex &p, const Vertex &q) {
            return p.y == q.y ? (q.x > p.x) == (area > 0) : (q.y < p.y) == (area > 0);
        };
        const bool ea = inclusive(b,c), eb = inclusive(c,a), ec = inclusive(a,b);
        const float inv_area = 1.f / area;
        for (int y = top; y < bottom; ++y) {
            for (int x = left; x < right; ++x) {
                const float wa = edge(b, c, x + 0.5f, y + 0.5f) * inv_area;
                const float wb = edge(c, a, x + 0.5f, y + 0.5f) * inv_area;
                const float wc = edge(a, b, x + 0.5f, y + 0.5f) * inv_area;
                if (wa < 0 || wb < 0 || wc < 0 || (!ea && wa == 0) ||
                    (!eb && wb == 0) || (!ec && wc == 0)) continue;
                const float cr = wa * a.r + wb * b.r + wc * c.r;
                const float cg = wa * a.g + wb * b.g + wc * c.g;
                const float cb = wa * a.b + wb * b.b + wc * c.b;
                const float ca = wa * a.a + wb * b.a + wc * c.a;

                std::uint32_t src_abgr = 0u;
                if (has_tex) {
                    const auto u = std::clamp(wa * a.u + wb * b.u + wc * c.u, 0.0f, 1.0f);
                    const auto v = std::clamp(wa * a.v + wb * b.v + wc * c.v, 0.0f, 1.0f);
                    const auto tx = std::min(static_cast<std::uint32_t>(u * texture.width), texture.width - 1u);
                    const auto ty = std::min(static_cast<std::uint32_t>(v * texture.height), texture.height - 1u);
                    std::uint32_t texel = 0u;
                    if (is_yuv420p3(texture.swizzle)) {
                        texel = sample_yuv420p3_abgr(fast, texture, tx, ty);
                    } else if (texture.storage == TextureStorage::Bc1) {
                        texel = bc1.sample(fast, texture, tx, ty);
                    } else {
                        std::uint32_t index = ty * texture.pitch + tx;
                        if (texture.tiled) {
                            const auto tile = (ty / 32u) * (texture.pitch / 32u) + tx / 32u;
                            index = tile * 1024u + (ty & 31u) * 32u + (tx & 31u);
                        } else if (texture.swizzled) {
                            index = swizzled_index(tx, ty, texture.pitch, std::bit_ceil(texture.height));
                        }
                        const auto address = texture.storage == TextureStorage::Indexed8
                            ? texture.palette + 4u * fast.load8(texture.base + index)
                            : texture.base + 4u * index;
                        texel = swizzle_to_abgr(fast.load32(address), texture.swizzle);
                    }
                    if (texture.force_opaque) {
                        texel |= 0xFF000000u;
                    }
                    const auto tr = static_cast<std::uint32_t>(static_cast<float>(texel & 0xFFu) * cr + 0.5f);
                    const auto tg = static_cast<std::uint32_t>(static_cast<float>((texel >> 8u) & 0xFFu) * cg + 0.5f);
                    const auto tb = static_cast<std::uint32_t>(static_cast<float>((texel >> 16u) & 0xFFu) * cb + 0.5f);
                    const auto ta = static_cast<std::uint32_t>(static_cast<float>((texel >> 24u) & 0xFFu) * ca + 0.5f);
                    src_abgr = std::min(tr, 255u) | (std::min(tg, 255u) << 8u) |
                               (std::min(tb, 255u) << 16u) | (std::min(ta, 255u) << 24u);
                } else {
                    const auto tr = static_cast<std::uint32_t>(std::clamp(cr, 0.0f, 1.0f) * 255.0f + 0.5f);
                    const auto tg = static_cast<std::uint32_t>(std::clamp(cg, 0.0f, 1.0f) * 255.0f + 0.5f);
                    const auto tb = static_cast<std::uint32_t>(std::clamp(cb, 0.0f, 1.0f) * 255.0f + 0.5f);
                    const auto ta = static_cast<std::uint32_t>(std::clamp(ca, 0.0f, 1.0f) * 255.0f + 0.5f);
                    src_abgr = tr | (tg << 8u) | (tb << 16u) | (ta << 24u);
                }
                const std::uint32_t dst_addr = target.base + (static_cast<std::uint32_t>(y) * target.pitch +
                                                              static_cast<std::uint32_t>(x)) * 4u;
                const std::uint32_t out_abgr =
                    (fp && (fp->color_func != 0u || fp->alpha_func != 0u))
                        ? apply_blend(src_abgr, fast.load32(dst_addr), fp)
                        : src_abgr;
                fast.store32(dst_addr, out_abgr);
            }
        }
    }
    return true;
}

bool execute_draw(vitarecomp::Runtime &rt, Pipeline &pipeline, std::uint32_t ctx_handle,
                  const DrawState &state, std::uint32_t prim_type, std::uint32_t index_format,
                  std::uint32_t indices, std::uint32_t count) {
    const bool trace = gxm_trace_enabled();
    const auto start = pipeline.stats ? Pipeline::Clock::now() : Pipeline::Clock::time_point{};
    const bool rendered = state.stride && draw(rt, pipeline, state, prim_type, index_format, indices, count);
    const auto draw_key = (std::uint64_t{state.vertex_program} << 32u) | state.fragment_program;
    if (pipeline.stats) {
        pipeline.render_time += Pipeline::Clock::now() - start;
        ++pipeline.draws;
        if (!rendered) ++pipeline.rejected;
    }
    if (rendered) pipeline.scene_draw_count++;
    if (trace && pipeline.diagnostic.size() < 4096u && pipeline.diagnostic.insert(draw_key).second) {
        const auto vp_it = pipeline.vertex_programs.find(state.vertex_program);
        const auto fp_it = pipeline.fragment_programs.find(state.fragment_program);
        if (vp_it != pipeline.vertex_programs.end() && state.vertex_default_uniform_buffer != 0u) {
            const auto &vp = vp_it->second;
            const auto vub = state.vertex_default_uniform_buffer;
            auto dump_mat = [&](const char *label, std::int32_t off) {
                if (off >= 0 && rt.memory().is_mapped(vub + static_cast<std::uint32_t>(off), 64u)) {
                    const auto m = read_mat4(rt.memory(), vub + static_cast<std::uint32_t>(off));
                    std::cerr << "[UNIFORM MAT] " << label << ":";
                    for (float f : m) std::cerr << ' ' << f;
                    std::cerr << '\n';
                }
            };
            dump_mat("Mat2dCamera", vp.mat_2d_camera_off);
            dump_mat("MatTransform", vp.mat_transform_off);
            dump_mat("MVP", vp.mvp_off);
        }
        if (fp_it != pipeline.fragment_programs.end()) {
            const auto &fp = fp_it->second;
            std::cerr << "[FP BLEND] fp=" << vitarecomp::hex32(state.fragment_program)
                      << " raw=" << vitarecomp::hex32(fp.blend_raw)
                      << " cFunc=" << int(fp.color_func) << " cSrc=" << int(fp.color_src) << " cDst=" << int(fp.color_dst)
                      << " aFunc=" << int(fp.alpha_func) << " aSrc=" << int(fp.alpha_src) << " aDst=" << int(fp.alpha_dst) << '\n';
        }
        if (count >= 4 && rt.memory().is_mapped(indices, std::min<std::uint32_t>(count, 24u) * 2u) &&
            (state.stride == 24 || state.stride == 20)) {
            if (vp_it != pipeline.vertex_programs.end()) {
                const auto &vp = vp_it->second;
                std::cerr << "[VP ATTRS] pos=(pres=" << vp.pos.present << " off=" << int(vp.pos.offset) << " fmt=" << int(vp.pos.format) << " cnt=" << int(vp.pos.component_count) << ")"
                          << " tex=(pres=" << vp.tex.present << " off=" << int(vp.tex.offset) << " fmt=" << int(vp.tex.format) << " cnt=" << int(vp.tex.component_count) << ")"
                          << " col=(pres=" << vp.col.present << " off=" << int(vp.col.offset) << " fmt=" << int(vp.col.format) << " cnt=" << int(vp.col.component_count) << ")"
                          << " verts=" << vitarecomp::hex32(state.vertices) << '\n';
            }
            const int lim = static_cast<int>(std::min<std::uint32_t>(count, 36u));
            for (int j = 0; j < lim; ++j) {
                const auto n = rt.memory().read16(indices + static_cast<std::uint32_t>(j) * 2u);
                const auto vaddr = std::uint64_t{state.vertices} + std::uint64_t{n} * state.stride;
                if (vaddr <= UINT32_MAX - state.stride &&
                    rt.memory().is_mapped(static_cast<std::uint32_t>(vaddr), state.stride)) {
                    std::cerr << "[VERTEX] " << n;
                    for (unsigned i = 0; i < state.stride; i += 4u) {
                        const auto w = rt.memory().read32(static_cast<std::uint32_t>(vaddr) + i);
                        std::cerr << ' ' << std::bit_cast<float>(w) << "(0x" << std::hex << w << std::dec << ")";
                    }
                    std::cerr << '\n';
                }
            }
        }
        std::cerr << "[DRAW] ctx=" << vitarecomp::hex32(ctx_handle)
                  << " vp=" << vitarecomp::hex32(state.vertex_program)
                  << " fp=" << vitarecomp::hex32(state.fragment_program)
                  << " target=" << vitarecomp::hex32(state.target.base)
                  << "(" << state.target.width << "x" << state.target.height << "@" << state.target.pitch << ")"
                  << " tex=" << vitarecomp::hex32(state.texture.base)
                  << "(" << state.texture.width << "x" << state.texture.height << "@" << state.texture.pitch << ")"
                  << " mode=" << vitarecomp::hex32(prim_type)
                  << " idxfmt=" << vitarecomp::hex32(index_format)
                  << " indices=" << vitarecomp::hex32(indices)
                  << " count=" << count << " stride=" << state.stride
                  << " textured=" << state.textured
                  << " rendered=" << rendered << '\n';
    }
    if (trace && !rendered && state.textured && state.texture.base == 0u) {
        std::cerr << "[NULLTEX] textured draw to " << vitarecomp::hex32(state.target.base)
                  << " skipped: source texture handle is 0x00000000\n";
    }
    if (trace && rendered && !pipeline.reported_draw) {
        std::cerr << "[Gxm] First draw to " << vitarecomp::hex32(state.target.base) << '\n';
        pipeline.reported_draw = true;
    }
    if (trace && rendered && state.textured && !pipeline.reported_texture_draw) {
        std::cerr << "[Gxm] First textured draw from " << vitarecomp::hex32(state.texture.base)
                  << " to " << vitarecomp::hex32(state.target.base) << '\n';
        pipeline.reported_texture_draw = true;
    }
    if (trace && state.target.base == 0xE08C0000u) {
        if (!pipeline.reported_offscreen_draw) {
            std::cerr << "[OFFSCREEN] First draw to offscreen surface 0xE08C0000 from ctx="
                      << vitarecomp::hex32(ctx_handle)
                      << " vp=" << vitarecomp::hex32(state.vertex_program)
                      << " fp=" << vitarecomp::hex32(state.fragment_program)
                      << " mode=" << vitarecomp::hex32(prim_type)
                      << " stride=" << state.stride
                      << " rendered=" << rendered << '\n';
            pipeline.reported_offscreen_draw = true;
            pipeline.offscreen_vp = state.vertex_program;
            pipeline.offscreen_fp = state.fragment_program;
        } else {
            std::cerr << "[OFFSCREEN] draw to offscreen surface 0xE08C0000 from ctx="
                      << vitarecomp::hex32(ctx_handle)
                      << " vp=" << vitarecomp::hex32(state.vertex_program)
                      << " fp=" << vitarecomp::hex32(state.fragment_program)
                      << " mode=" << vitarecomp::hex32(prim_type)
                      << " stride=" << state.stride
                      << " rendered=" << rendered << '\n';
        }
    }
    if (trace && state.textured && state.texture.base >= 0xE1300000u) {
        static int big_tex_logs = 0;
        if (big_tex_logs < 12) {
            ++big_tex_logs;
            std::cerr << "[BIG TEX DRAW] target=" << vitarecomp::hex32(state.target.base)
                      << " tex=" << vitarecomp::hex32(state.texture.base)
                      << " vp=" << vitarecomp::hex32(state.vertex_program)
                      << " fp=" << vitarecomp::hex32(state.fragment_program)
                      << " cnt=" << count << " rendered=" << rendered << '\n';
        }
    }
    if (trace && rendered && state.vertex_program != 0x9013A000u &&
        (state.target.base == 0xE02C0000u || state.target.base == 0xE04C0000u || state.target.base == 0xE06C0000u)) {
        static int hit_count = 0;
        if (hit_count < 15) {
            ++hit_count;
            auto &m = rt.memory();
            std::size_t nz = 0;
            for (std::uint32_t y = 0; y < state.target.height; y += 2u) {
                for (std::uint32_t x = 0; x < state.target.width; x += 2u) {
                    const auto px = m.read32(state.target.base + (y * state.target.pitch + x) * 4u);
                    if ((px & 0x00FFFFFFu) != 0u) ++nz;
                }
            }
            std::cerr << "[SURF CHECK #" << hit_count << "] target=" << vitarecomp::hex32(state.target.base)
                      << " vp=" << vitarecomp::hex32(state.vertex_program)
                      << " tex=" << vitarecomp::hex32(state.texture.base)
                      << " cnt=" << count << " sample_non_black=" << nz << '\n';
        }
    }
    return rendered;
}
} // namespace

void register_sce_gxm(vitarecomp::Runtime &runtime, const std::string &title_id, std::shared_ptr<gxm::SharedGpu> shared) {
    auto pipeline = std::make_shared<Pipeline>();
    pipeline->limited_v = title_id == "PCSG00272";
    const auto *setting = std::getenv("DIABOLIK_GPU_GXM");
    if (setting ? *setting && *setting != '0' : pipeline->limited_v)
        pipeline->create_device = true;
    pipeline->shared = std::move(shared);
    const auto *defer = std::getenv("DIABOLIK_DEFER_READBACK");
    if (pipeline->shared && pipeline->create_device && (!defer || *defer != '0'))
        pipeline->shared->pending = std::make_shared<vitarecomp::DeferredWrites>(runtime.memory());
    struct DisplayQueue {
        std::uint32_t callback = 0;
        std::uint32_t data_size = 0;
    };
    auto display_queue = std::make_shared<DisplayQueue>();
    runtime.register_hle("SceGxm", 0xB0F1E4ECu, [display_queue](auto &rt, auto &ctx) {
        const auto params = ctx.gpr[0];
        if (!params || !rt.memory().is_mapped(params, 16u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        display_queue->callback = rt.memory().read32(params + 8u);
        display_queue->data_size = rt.memory().read32(params + 12u);
        ctx.gpr[0] = 0;
    });
    // Publish completed GPU surfaces before dispatching the guest display callback.
    runtime.register_hle("SceGxm", 0xEC5C26B5u, [display_queue, pipeline](auto &rt, auto &ctx) {
        if (!rt.can_dispatch(display_queue->callback) ||
            (display_queue->data_size && !rt.memory().is_mapped(ctx.gpr[2], display_queue->data_size))) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        pipeline->finish(rt.memory());
        pipeline->submitted();
        auto callback_ctx = ctx;
        callback_ctx.gpr[0] = ctx.gpr[2];
        vitarecomp::run_guest_context(rt, display_queue->callback, callback_ctx, 4096u);
        if (gxm_trace_enabled()) {
            std::cerr << "[DISP QUEUE ADD] cb=" << vitarecomp::hex32(display_queue->callback)
                      << " fb=" << vitarecomp::hex32(rt.framebuffer_addr()) << '\n';
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xB627DE66u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        pipeline->finish(rt.memory());
        ctx.gpr[0] = 0u; // sceGxmTerminate
    });
    runtime.register_hle("SceGxm", 0xC61E34FCu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceGxmMapMemory
    });
    runtime.register_hle("SceGxm", 0x828C68E8u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        pipeline->finish(rt.memory());
        ctx.gpr[0] = 0u; // sceGxmUnmapMemory
    });
    runtime.register_hle("SceGxm", 0xFA437510u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmMapVertexUsseMemory(base, size, *offset)
        if (ctx.gpr[2] != 0u && rt.memory().is_mapped(ctx.gpr[2], 4u)) {
            rt.memory().write32(ctx.gpr[2], g_next_usse_offset);
            g_next_usse_offset += 0x00100000u;
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x008402C6u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmMapFragmentUsseMemory(base, size, *offset)
        if (ctx.gpr[2] != 0u && rt.memory().is_mapped(ctx.gpr[2], 4u)) {
            rt.memory().write32(ctx.gpr[2], g_next_usse_offset);
            g_next_usse_offset += 0x00100000u;
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xE84CE5B4u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmCreateContext(params, *context)
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], alloc_gxm_handle(rt, "SceGxmContext", 4096u));
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xB291C959u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmGetRenderTargetMemSize(params, *hostMemSize)
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], 2u * 1024u * 1024u);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x207AF96Bu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmCreateRenderTarget(params, *renderTarget)
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], alloc_gxm_handle(rt, "SceGxmRenderTarget", 1024u));
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x49553737u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmRenderTargetGetDriverMemBlock(rt, *driverMemBlock)
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            const std::int32_t uid = rt.memory().alloc_memblock("GxmRtDriverMem", vitarecomp::MemBlockType::UserRw, 64u * 1024u);
            rt.memory().write32(ctx.gpr[1], static_cast<std::uint32_t>(uid));
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x6A6013E1u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmSyncObjectCreate(*syncObject)
        if (ctx.gpr[0] != 0u && rt.memory().is_mapped(ctx.gpr[0], 4u)) {
            rt.memory().write32(ctx.gpr[0], alloc_gxm_handle(rt, "SceGxmSyncObject", 64u));
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x05032658u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmShaderPatcherCreate(params, *shaderPatcher)
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], alloc_gxm_handle(rt, "SceGxmShaderPatcher", 1024u));
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x2B528462u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmShaderPatcherRegisterProgram(patcher, programHeader, *programId)
        const std::uint32_t id = g_next_program_id++;
        g_registered_programs[id] = ctx.gpr[1];
        if (gxm_trace_enabled()) std::cerr << "[PROGRAM REG] id=" << vitarecomp::hex32(id) << " header=" << vitarecomp::hex32(ctx.gpr[1]) << '\n';
        if (ctx.gpr[2] != 0u && rt.memory().is_mapped(ctx.gpr[2], 4u)) {
            rt.memory().write32(ctx.gpr[2], id);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xA949A803u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmShaderPatcherGetProgramFromId(programId) -> const SceGxmProgram*
        const auto it = g_registered_programs.find(ctx.gpr[0]);
        const auto result = (it != g_registered_programs.end()) ? it->second : 0u;
        if (gxm_trace_enabled()) std::cerr << "[PROGRAM GET] id=" << vitarecomp::hex32(ctx.gpr[0]) << " -> " << vitarecomp::hex32(result) << '\n';
        ctx.gpr[0] = result;
    });
    runtime.register_hle("SceGxm", 0xF103AF8Au, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        g_registered_programs.erase(ctx.gpr[1]);
        ctx.gpr[0] = 0u; // sceGxmShaderPatcherUnregisterProgram
    });
    runtime.register_hle("SceGxm", 0xB7BBA6D5u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmShaderPatcherCreateVertexProgram(patcher, programId, attributes, attributeCount, streams, streamCount, *vertexProgram)
        const std::uint32_t out_ptr = rt.memory().read32(ctx.sp() + 8u);
        if (out_ptr != 0u && rt.memory().is_mapped(out_ptr, 4u)) {
            auto &mem = rt.memory();
            const auto program = alloc_gxm_handle(rt, "SceGxmVertexProgram", 256u);
            const auto reg_it = g_registered_programs.find(ctx.gpr[1]);
            const std::uint32_t header = (reg_it != g_registered_programs.end()) ? reg_it->second : 0u;
            const auto stream = mem.read32(ctx.sp());
            const auto stream_count = mem.read32(ctx.sp() + 4u);
            const auto attributes = ctx.gpr[2];
            const auto count = ctx.gpr[3];

            VertexProgramInfo vp_info{};
            vp_info.header = header;

            // Map GXP attribute reg_index -> semantic (11=POS, 14=TEXCOORD, 6=COLOR)
            std::unordered_map<std::uint32_t, std::uint32_t> reg_to_sem;
            const std::uint32_t pcount = gxp_param_count(mem, header);
            for (std::uint32_t k = 0; k < pcount; ++k) {
                const std::uint32_t pa = gxp_param_addr(mem, header, k);
                if (!pa) continue;
                const std::uint32_t w1 = mem.read32(pa + 4u);
                const std::uint32_t cat = w1 & 0xFu;
                const std::uint32_t res_idx = mem.read32(pa + 12u);
                if (cat == 0u) {
                    reg_to_sem[res_idx] = (w1 >> 16u) & 0xFFu;
                } else if (cat == 1u && ((w1 >> 12u) & 0xFu) == 14u) {
                    const std::string pname = gxp_param_name(mem, pa);
                    const std::int32_t byte_off = static_cast<std::int32_t>(res_idx * 4u);
                    if (pname == "Mat2dCamera") vp_info.mat_2d_camera_off = byte_off;
                    else if (pname == "MatTransform") vp_info.mat_transform_off = byte_off;
                    else if (pname == "ModelViewProjection") vp_info.mvp_off = byte_off;
                    else if (pname == "ParamUVAdd0") vp_info.uv_add0_off = byte_off;
                    else if (pname == "ParamUVAdd1") vp_info.uv_add1_off = byte_off;
                }
            }

            if (stream_count >= 1u && mem.is_mapped(stream, 4u)) {
                vp_info.stride = mem.read16(stream);
            }
            if (count >= 1u && count <= 16u && mem.is_mapped(attributes, count * 8u)) {
                for (std::uint32_t i = 0; i < count; ++i) {
                    const std::uint32_t a = attributes + i * 8u;
                    AttrInfo attr{};
                    attr.present = true;
                    attr.stream_index = mem.read16(a + 0u);
                    attr.offset = mem.read16(a + 2u);
                    attr.format = mem.read8(a + 4u);
                    attr.component_count = mem.read8(a + 5u);
                    attr.reg_index = mem.read16(a + 6u);
                    const auto sem_it = reg_to_sem.find(attr.reg_index);
                    const std::uint32_t sem = (sem_it != reg_to_sem.end()) ? sem_it->second : 0xFFu;
                    if (sem == 11u || (!vp_info.pos.present && attr.offset == 0u)) {
                        vp_info.pos = attr;
                    } else if (sem == 14u || (sem == 0xFFu && attr.offset == 12u && attr.format == 9u && attr.component_count == 2u)) {
                        vp_info.tex = attr;
                    } else if (sem == 6u || (sem == 0xFFu && attr.format == 4u && attr.component_count == 4u)) {
                        vp_info.col = attr;
                    }
                }
            }
            vp_info.textured = vp_info.tex.present;
            if (vp_info.stride >= 8u && vp_info.stride <= 256u) {
                pipeline->layouts[program] = {vp_info.stride, vp_info.textured};
                pipeline->vertex_programs[program] = vp_info;
                if (gxm_trace_enabled()) {
                    std::cerr << "[VP CREATE] prog=" << vitarecomp::hex32(program)
                              << " hdr=" << vitarecomp::hex32(header)
                              << " stride=" << vp_info.stride
                              << " textured=" << vp_info.textured
                              << " col=" << vp_info.col.present << '\n';
                }
            }
            mem.write32(out_ptr, program);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x4ED2E49Du, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmShaderPatcherCreateFragmentProgram(patcher, programId, outputFormat, multisampleMode, blendInfo, vertexProgram, *fragmentProgram)
        const std::uint32_t out_ptr = rt.memory().read32(ctx.sp() + 8u);
        if (out_ptr != 0u && rt.memory().is_mapped(out_ptr, 4u)) {
            auto &mem = rt.memory();
            const auto program = alloc_gxm_handle(rt, "SceGxmFragmentProgram", 256u);
            const auto reg_it = g_registered_programs.find(ctx.gpr[1]);
            const std::uint32_t header = (reg_it != g_registered_programs.end()) ? reg_it->second : 0u;

            FragmentProgramInfo fp_info{};
            fp_info.header = header;
            const std::uint32_t blend_ptr = mem.is_mapped(ctx.sp(), 4u) ? mem.read32(ctx.sp()) : 0u;
            if (blend_ptr != 0u && mem.is_mapped(blend_ptr, 4u)) {
                const std::uint32_t raw = mem.read32(blend_ptr);
                fp_info.blend_raw = raw;
                fp_info.color_mask = static_cast<std::uint8_t>(raw & 0xFFu);
                fp_info.color_func = static_cast<std::uint8_t>((raw >> 8u) & 0xFu);
                fp_info.alpha_func = static_cast<std::uint8_t>((raw >> 12u) & 0xFu);
                fp_info.color_src = static_cast<std::uint8_t>((raw >> 16u) & 0xFu);
                fp_info.color_dst = static_cast<std::uint8_t>((raw >> 20u) & 0xFu);
                fp_info.alpha_src = static_cast<std::uint8_t>((raw >> 24u) & 0xFu);
                fp_info.alpha_dst = static_cast<std::uint8_t>((raw >> 28u) & 0xFu);
            }
            const std::uint32_t pcount = gxp_param_count(mem, header);
            for (std::uint32_t k = 0; k < pcount; ++k) {
                const std::uint32_t pa = gxp_param_addr(mem, header, k);
                if (!pa) continue;
                const std::uint32_t w1 = mem.read32(pa + 4u);
                if ((w1 & 0xFu) == 1u && ((w1 >> 12u) & 0xFu) == 14u) {
                    const std::string pname = gxp_param_name(mem, pa);
                    const std::int32_t byte_off = static_cast<std::int32_t>(mem.read32(pa + 12u) * 4u);
                    if (pname == "Color") {
                        fp_info.color_off = byte_off;
                        fp_info.color_is_f16 = (((w1 >> 4u) & 0xFu) == 1u);
                    } else if (pname == "ParamColorAll") {
                        fp_info.param_color_all_off = byte_off;
                    } else if (pname == "modColor") {
                        fp_info.mod_color_off = byte_off;
                    } else if (pname == "EffectPower") {
                        fp_info.effect_power_off = byte_off;
                    }
                }
            }
            pipeline->fragment_programs[program] = fp_info;
            mem.write32(out_ptr, program);
            if (gxm_trace_enabled()) {
                std::cerr << "[FP CREATE] prog=" << vitarecomp::hex32(program)
                          << " hdr=" << vitarecomp::hex32(header)
                          << " blend=" << vitarecomp::hex32(fp_info.blend_raw) << '\n';
            }
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x277794C4u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramFindParameterByName(program, name)
        const std::uint32_t prog = ctx.gpr[0];
        const std::uint32_t name_ptr = ctx.gpr[1];
        if (prog == 0u || name_ptr == 0u || !rt.memory().is_mapped(name_ptr, 1u)) {
            ctx.gpr[0] = 0u;
            return;
        }
        const std::string name = rt.memory().read_c_string(name_ptr, 256u);
        const std::uint32_t count = gxp_param_count(rt.memory(), prog);
        std::uint32_t found = 0u;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t pa = gxp_param_addr(rt.memory(), prog, i);
            if (pa && gxp_param_name(rt.memory(), pa) == name) {
                found = pa;
                break;
            }
        }
        if (gxm_trace_enabled() && found != 0u && pipeline->logged_param_names.insert(vitarecomp::hex32(prog) + ":" + name).second) {
            std::cerr << "[GXM PARAM] prog=" << vitarecomp::hex32(prog)
                      << " name=" << name << " -> param=" << vitarecomp::hex32(found) << '\n';
        }
        ctx.gpr[0] = found;
    });
    runtime.register_hle("SceGxm", 0x633CAA54u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramFindParameterBySemantic(program, semantic, index)
        const std::uint32_t prog = ctx.gpr[0];
        const std::uint32_t semantic = ctx.gpr[1];
        const std::uint32_t index = ctx.gpr[2];
        const std::uint32_t count = gxp_param_count(rt.memory(), prog);
        std::uint32_t seen = 0u;
        std::uint32_t found = 0u;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t pa = gxp_param_addr(rt.memory(), prog, i);
            if (!pa) continue;
            const std::uint32_t w1 = rt.memory().read32(pa + 4u);
            if (((w1 >> 16u) & 0xFFu) == semantic) {
                if (seen == index) {
                    found = pa;
                    break;
                }
                ++seen;
            }
        }
        ctx.gpr[0] = found;
    });
    runtime.register_hle("SceGxm", 0x06FF9151u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramGetParameter(program, index)
        ctx.gpr[0] = gxp_param_addr(rt.memory(), ctx.gpr[0], ctx.gpr[1]);
    });
    runtime.register_hle("SceGxm", 0xD5D5FCCDu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramGetParameterCount(program)
        ctx.gpr[0] = gxp_param_count(rt.memory(), ctx.gpr[0]);
    });
    runtime.register_hle("SceGxm", 0x6AF88A5Du, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramParameterGetName(parameter)
        ctx.gpr[0] = gxp_param_name_addr(rt.memory(), ctx.gpr[0]);
    });
    runtime.register_hle("SceGxm", 0x5C79D59Au, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramParameterGetResourceIndex(parameter)
        const std::uint32_t pa = ctx.gpr[0];
        ctx.gpr[0] = (pa && rt.memory().is_mapped(pa, 16u)) ? rt.memory().read32(pa + 12u) : 0u;
    });
    runtime.register_hle("SceGxm", 0x1997DC17u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramParameterGetCategory(parameter)
        const std::uint32_t pa = ctx.gpr[0];
        ctx.gpr[0] = (pa && rt.memory().is_mapped(pa, 16u)) ? (rt.memory().read32(pa + 4u) & 0xFu) : 0u;
    });
    runtime.register_hle("SceGxm", 0x8FA3F9C3u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmProgramGetDefaultUniformBufferSize(program)
        const std::uint32_t prog = ctx.gpr[0];
        if (is_valid_gxp(rt.memory(), prog)) {
            const std::uint32_t words = rt.memory().read32(prog + 0x30u) >> 16u;
            ctx.gpr[0] = std::max(16u, words * 4u);
        } else {
            ctx.gpr[0] = 256u;
        }
    });
    runtime.register_hle("SceGxm", 0x97118913u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmReserveVertexDefaultUniformBuffer(context, **uniformBuffer)
        const std::uint32_t buf = reserve_uniform_scratch(rt, 512u);
        pipeline->contexts[ctx.gpr[0]].vertex_default_uniform_buffer = buf;
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], buf);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x7B1FABB6u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmReserveFragmentDefaultUniformBuffer(context, **uniformBuffer)
        const std::uint32_t buf = reserve_uniform_scratch(rt, 512u);
        pipeline->contexts[ctx.gpr[0]].fragment_default_uniform_buffer = buf;
        if (ctx.gpr[1] != 0u && rt.memory().is_mapped(ctx.gpr[1], 4u)) {
            rt.memory().write32(ctx.gpr[1], buf);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x41BBD792u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 256u; }); // sceGxmGetPrecomputedDrawSize
    runtime.register_hle("SceGxm", 0x9D83CA3Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 256u; }); // sceGxmGetPrecomputedVertexStateSize
    runtime.register_hle("SceGxm", 0x85DE8506u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 256u; }); // sceGxmGetPrecomputedFragmentStateSize
    runtime.register_hle("SceGxm", 0xED0F6E25u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto sp = ctx.sp();
        auto &mem = rt.memory();
        if (ctx.gpr[1] == 0u && ctx.gpr[2] == 0u) {
            pipeline->surfaces[ctx.gpr[0]] = {mem.read32(sp + 16), mem.read32(sp + 4),
                                              mem.read32(sp + 8), mem.read32(sp + 12)};
            if (gxm_trace_enabled()) {
                std::cerr << "[SURFACE INIT] id=" << vitarecomp::hex32(ctx.gpr[0])
                          << " base=" << vitarecomp::hex32(pipeline->surfaces[ctx.gpr[0]].base)
                          << " width=" << pipeline->surfaces[ctx.gpr[0]].width
                          << " height=" << pipeline->surfaces[ctx.gpr[0]].height
                          << " pitch=" << pipeline->surfaces[ctx.gpr[0]].pitch << '\n';
            }
        } else {
            pipeline->surfaces.erase(ctx.gpr[0]);
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x4811AECBu, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto height = rt.memory().read32(ctx.sp());
        const auto width = ctx.gpr[3];
        const auto fmt = ctx.gpr[2];
        if (gxm_trace_enabled()) {
            std::cerr << "[TEXARGS] " << vitarecomp::hex32(ctx.gpr[0]) << ' ' << vitarecomp::hex32(ctx.gpr[1])
                      << ' ' << vitarecomp::hex32(fmt) << ' ' << width << ' ' << height << '\n';
        }
        Image image{ctx.gpr[1], width, height};
        const bool supported_fmt = decode_texture_format(fmt, image);
        if (supported_fmt && width <= 4096u && height <= 4096u) {
            image.pitch = (width + 7u) & ~7u;
            pipeline->textures[ctx.gpr[0]] = image;
            if (gxm_trace_enabled()) {
                std::cerr << "[TEXTURE INIT] id=" << vitarecomp::hex32(ctx.gpr[0])
                          << " data=" << vitarecomp::hex32(ctx.gpr[1])
                          << " width=" << width << " height=" << height
                          << " pitch=" << ((width + 7u) & ~7u) << '\n';
            }
        } else {
            if (!supported_fmt && pipeline->unsupported_tex_formats.insert(fmt).second) {
                std::cerr << "[GXM TEX] Unsupported linear texture format " << vitarecomp::hex32(fmt)
                          << " w=" << width << " h=" << height << '\n';
            }
            pipeline->textures.erase(ctx.gpr[0]);
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xD572D547u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmTextureInitSwizzled
        const auto height = rt.memory().read32(ctx.sp());
        const auto width = ctx.gpr[3];
        const auto fmt = ctx.gpr[2];
        if (gxm_trace_enabled()) {
            std::cerr << "[TEXARGS] " << vitarecomp::hex32(ctx.gpr[0]) << ' ' << vitarecomp::hex32(ctx.gpr[1])
                      << ' ' << vitarecomp::hex32(fmt) << ' ' << width << ' ' << height << '\n';
        }
        Image image{ctx.gpr[1], width, height};
        image.swizzled = true;
        const bool supported_fmt = decode_texture_format(fmt, image);
        if (supported_fmt && width <= 4096u && height <= 4096u) {
            const std::uint32_t aligned_w = std::bit_ceil(width);
            const std::uint32_t aligned_h = std::bit_ceil(height);
            image.pitch = aligned_w;
            pipeline->textures[ctx.gpr[0]] = image;
            if (gxm_trace_enabled()) {
                std::cerr << "[TEX INIT SWIZZLED] id=" << vitarecomp::hex32(ctx.gpr[0])
                          << " data=" << vitarecomp::hex32(ctx.gpr[1])
                          << " w=" << width << " h=" << height << " aligned=" << aligned_w << "x" << aligned_h << '\n';
            }
        } else {
            if (!supported_fmt && pipeline->unsupported_tex_formats.insert(fmt).second) {
                std::cerr << "[GXM TEX] Unsupported swizzled texture format " << vitarecomp::hex32(fmt)
                          << " w=" << width << " h=" << height << '\n';
            }
            pipeline->textures.erase(ctx.gpr[0]);
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xE6F0DB27u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmTextureInitTiled
        const auto height = rt.memory().read32(ctx.sp());
        const auto width = ctx.gpr[3];
        const auto fmt = ctx.gpr[2];
        if (gxm_trace_enabled()) {
            std::cerr << "[TEXARGS] " << vitarecomp::hex32(ctx.gpr[0]) << ' ' << vitarecomp::hex32(ctx.gpr[1])
                      << ' ' << vitarecomp::hex32(fmt) << ' ' << width << ' ' << height << '\n';
        }
        Image image{ctx.gpr[1], width, height};
        image.tiled = true;
        const bool supported_fmt = decode_texture_format(fmt, image);
        if (supported_fmt && width <= 4096u && height <= 4096u) {
            const std::uint32_t pitch = (width + 31u) & ~31u;
            image.pitch = pitch;
            pipeline->textures[ctx.gpr[0]] = image;
            if (gxm_trace_enabled()) {
                std::cerr << "[TEX INIT TILED] id=" << vitarecomp::hex32(ctx.gpr[0])
                          << " data=" << vitarecomp::hex32(ctx.gpr[1])
                          << " w=" << width << " h=" << height << '\n';
            }
        } else {
            if (!supported_fmt && pipeline->unsupported_tex_formats.insert(fmt).second) {
                std::cerr << "[GXM TEX] Unsupported tiled texture format " << vitarecomp::hex32(fmt)
                          << " w=" << width << " h=" << height << '\n';
            }
            pipeline->textures.erase(ctx.gpr[0]);
        }
        ctx.gpr[0] = 0;
    });
    // Depth stencil
    runtime.register_hle("SceGxm", 0xCA9D41D1u, [](auto &, auto &ctx) {
        // sceGxmDepthStencilSurfaceInit
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x12AAA7AFu, [](auto &, auto &ctx) {
        // sceGxmDepthStencilSurfaceSetForceStoreMode
        ctx.gpr[0] = 0;
    });
    // W buffer
    runtime.register_hle("SceGxm", 0xEED86975u, [](auto &, auto &ctx) {
        // sceGxmSetWBufferEnable
        ctx.gpr[0] = 0;
    });
    // Front stencil
    runtime.register_hle("SceGxm", 0xB8645A9Au, [](auto &, auto &ctx) {
        // sceGxmSetFrontStencilFunc
        ctx.gpr[0] = 0;
    });
    // Front point/line width
    runtime.register_hle("SceGxm", 0x06752183u, [](auto &, auto &ctx) {
        // sceGxmSetFrontPointLineWidth
        ctx.gpr[0] = 0;
    });
    // Viewport
    runtime.register_hle("SceGxm", 0x3EB3380Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmSetViewport(context, xOffset, xScale, yOffset, yScale, zOffset, zScale)
        if (gxm_trace_enabled()) {
            std::cerr << "[VIEWPORT] ctx=" << vitarecomp::hex32(ctx.gpr[0]) << '\n';
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x814F61EBu, [](auto &, auto &ctx) {
        // sceGxmSetViewportEnable(enable)
        ctx.gpr[0] = 0;
    });
    // Cull mode
    runtime.register_hle("SceGxm", 0xE1CA72AEu, [](auto &, auto &ctx) {
        // sceGxmSetCullMode(mode)
        ctx.gpr[0] = 0;
    });
    // Polygon mode
    runtime.register_hle("SceGxm", 0xFD93209Du, [](auto &, auto &ctx) {
        // sceGxmSetFrontPolygonMode(mode)
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xF66EC6FEu, [](auto &, auto &ctx) {
        // sceGxmSetBackPolygonMode(mode)
        ctx.gpr[0] = 0;
    });
    // Depth test
    runtime.register_hle("SceGxm", 0x14BD831Fu, [](auto &, auto &ctx) {
        // sceGxmSetFrontDepthFunc(func)
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xF32CBF34u, [](auto &, auto &ctx) {
        // sceGxmSetFrontDepthWriteEnable(enable)
        ctx.gpr[0] = 0;
    });
    // Fragment program enable
    runtime.register_hle("SceGxm", 0x575958A8u, [](auto &, auto &ctx) {
        // sceGxmSetFrontFragmentProgramEnable(enable)
        ctx.gpr[0] = 0;
    });
    // W clamping
    runtime.register_hle("SceGxm", 0x1BF8B853u, [](auto &, auto &ctx) {
        // sceGxmSetWClampEnable(enable)
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xD096336Eu, [](auto &, auto &ctx) {
        // sceGxmSetWClampValue(value)
        ctx.gpr[0] = 0;
    });
    // Texture parameters
    runtime.register_hle("SceGxm", 0x416764E3u, [](auto &, auto &ctx) {
        // sceGxmTextureSetMinFilter
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xFA695FD7u, [](auto &, auto &ctx) {
        // sceGxmTextureSetMagFilter
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x1CA9FE0Bu, [](auto &, auto &ctx) {
        // sceGxmTextureSetMipFilter
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x4281763Eu, [](auto &, auto &ctx) {
        // sceGxmTextureSetUAddrMode
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x126CDAA3u, [](auto &, auto &ctx) {
        // sceGxmTextureSetVAddrMode
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xDD6AABFAu, [pipeline](auto &, auto &ctx) {
        // sceGxmTextureSetPalette. The palette is guest-owned and can change between draws.
        const auto it = pipeline->textures.find(ctx.gpr[0]);
        if (it != pipeline->textures.end() && it->second.storage == TextureStorage::Indexed8) {
            it->second.palette = ctx.gpr[1];
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x8734FF4Eu, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto surface = pipeline->surfaces.find(rt.memory().read32(ctx.sp() + 8));
        auto &state = pipeline->contexts[ctx.gpr[0]];
        state.target = surface != pipeline->surfaces.end() ? surface->second : Image{};
        pipeline->current_scene_target = state.target.base;
        pipeline->scene_draw_count = 0;
        if (gxm_trace_enabled()) {
            std::cerr << "[SCENE BEGIN] ctx=" << vitarecomp::hex32(ctx.gpr[0])
                      << " target=" << vitarecomp::hex32(state.target.base)
                      << " texture=" << vitarecomp::hex32(state.texture.base) << '\n';
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x895DF2E9u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        if (ctx.gpr[1] == 0) pipeline->contexts[ctx.gpr[0]].vertices = ctx.gpr[2];
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x29C34DF5u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        if (ctx.gpr[1] != 0) {
            ctx.gpr[0] = 0;
            return;
        }
        const auto texture = pipeline->textures.find(ctx.gpr[2]);
        static std::unordered_set<std::uint32_t> binds;
        if (gxm_trace_enabled() && binds.size() < 50 && binds.insert(ctx.gpr[2]).second && rt.memory().is_mapped(ctx.gpr[2], 16)) {
            std::cerr << "[BIND] " << vitarecomp::hex32(ctx.gpr[2]) << " known=" << (texture != pipeline->textures.end());
            for (int i = 0; i < 16; i += 4) std::cerr << ' ' << vitarecomp::hex32(rt.memory().read32(ctx.gpr[2] + i));
            std::cerr << '\n';
        }
        if (texture != pipeline->textures.end()) {
            pipeline->contexts[ctx.gpr[0]].texture = texture->second;
        } else {
            pipeline->contexts[ctx.gpr[0]].texture = Image{};
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0x9EB4380Fu, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmSetVertexTexture(context, textureIndex, texture)
        const auto texture = pipeline->textures.find(ctx.gpr[2]);
        auto &vtex = pipeline->contexts[ctx.gpr[0]].vertex_textures;
        if (texture != pipeline->textures.end()) {
            vtex[ctx.gpr[1]] = texture->second;
        } else {
            vtex.erase(ctx.gpr[1]);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x31FF8ABDu, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        auto &state = pipeline->contexts[ctx.gpr[0]];
        const auto layout = pipeline->layouts.find(ctx.gpr[1]);
        state.stride = layout == pipeline->layouts.end() ? 0u : layout->second.first;
        state.textured = layout != pipeline->layouts.end() && layout->second.second;
        state.vertex_program = ctx.gpr[1];
        if (gxm_trace_enabled()) {
            std::cerr << "[SET VP] ctx=" << vitarecomp::hex32(ctx.gpr[0])
                      << " vp=" << vitarecomp::hex32(ctx.gpr[1])
                      << " stride=" << state.stride
                      << " textured=" << state.textured << '\n';
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xBC059AFCu, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto &state = pipeline->contexts[ctx.gpr[0]];
        const std::uint32_t count = rt.memory().read32(ctx.sp());
        const bool rendered = execute_draw(rt, *pipeline, ctx.gpr[0], state, ctx.gpr[1], ctx.gpr[2], ctx.gpr[3], count);
        if (gxm_trace_enabled() && state.stride == 24u) {
            static int printed_caller = 0;
            if (printed_caller < 1) {
                ++printed_caller;
                std::cerr << "[TBL 32B8]:";
                for (std::uint32_t i = 0; i < 12u; ++i)
                    std::cerr << " " << vitarecomp::hex32(rt.memory().read32(0x811F32B8u + i * 4u));
                std::cerr << "\n[TBL 3478]:";
                for (std::uint32_t i = 0; i < 8u; ++i)
                    std::cerr << " " << vitarecomp::hex32(rt.memory().read32(0x811F3478u + i * 8u))
                              << ":" << rt.memory().read32(0x811F3478u + i * 8u + 4u);
                const auto gren = rt.memory().read32(0x816481B0u);
                std::cerr << "\n[GREN=" << vitarecomp::hex32(gren) << "]:";
                if (rt.memory().is_mapped(gren + 2440u, 24u)) {
                    for (std::uint32_t i = 0; i < 6u; ++i)
                        std::cerr << " " << vitarecomp::hex32(rt.memory().read32(gren + 2440u + i * 4u));
                }
                std::cerr << '\n';
            }
        }
        if (gxm_trace_enabled() && !rendered && state.stride == 24u) {
            std::cerr << "[DRAW FAIL lr=" << vitarecomp::hex32(ctx.lr()) << "] vp=" << vitarecomp::hex32(state.vertex_program)
                      << " verts=" << vitarecomp::hex32(state.vertices) << " count=" << count << '\n';
        }
        ctx.gpr[0] = rendered ? 0u : 0xFFFFFFFFu;
    });
    runtime.register_hle("SceGxm", 0xFE300E2Fu, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // Limited V submits several scenes to CDRAM before queuing a display
        // buffer. Preserve synchronous behavior for guest RAM and notifications.
        if (!pipeline->limited_v || pipeline->current_scene_target < vitarecomp::GuestMemory::kDefaultCdramBase ||
            ctx.gpr[1] || ctx.gpr[2]) pipeline->finish(rt.memory());
        if (gxm_trace_enabled()) {
            std::cerr << "[SCENE END] target=" << vitarecomp::hex32(pipeline->current_scene_target)
                      << " draws=" << pipeline->scene_draw_count << '\n';
        }
        pipeline->current_scene_target = 0;
        pipeline->scene_draw_count = 0;
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xBE937F8Du, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedVertexStateInit(state, vertexProgram, memBlock)
        if (ctx.gpr[0] != 0u) {
            auto &pvs = pipeline->precomputed_vertex_states[ctx.gpr[0]];
            pvs = PrecomputedVertexState{};
            pvs.vertex_program = ctx.gpr[1];
            pvs.mem_block = ctx.gpr[2];
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x34BF64E3u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedVertexStateSetDefaultUniformBuffer(state, defaultBuffer)
        if (ctx.gpr[0] != 0u) {
            pipeline->precomputed_vertex_states[ctx.gpr[0]].default_uniform_buffer = ctx.gpr[1];
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xDBF97ED6u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedVertexStateSetUniformBuffer(state, bufferIndex, bufferData)
        if (ctx.gpr[0] != 0u) {
            pipeline->precomputed_vertex_states[ctx.gpr[0]].uniform_buffers[ctx.gpr[1]] = ctx.gpr[2];
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x6A29EB06u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedVertexStateSetTexture(state, textureIndex, texture)
        if (ctx.gpr[0] != 0u) {
            const auto tex = pipeline->textures.find(ctx.gpr[2]);
            auto &textures = pipeline->precomputed_vertex_states[ctx.gpr[0]].textures;
            if (tex != pipeline->textures.end()) {
                textures[ctx.gpr[1]] = tex->second;
            } else {
                textures.erase(ctx.gpr[1]);
            }
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xB7626A93u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmSetPrecomputedVertexState(context, precomputedState)
        auto &state = pipeline->contexts[ctx.gpr[0]];
        if (ctx.gpr[1] != 0u) {
            const auto it = pipeline->precomputed_vertex_states.find(ctx.gpr[1]);
            if (it != pipeline->precomputed_vertex_states.end()) {
                const auto &pvs = it->second;
                state.vertex_program = pvs.vertex_program;
                const auto layout = pipeline->layouts.find(pvs.vertex_program);
                state.stride = (layout == pipeline->layouts.end()) ? 0u : layout->second.first;
                state.textured = (layout != pipeline->layouts.end()) && layout->second.second;
                state.vertex_default_uniform_buffer = pvs.default_uniform_buffer;
                for (const auto &[idx, buf] : pvs.uniform_buffers) {
                    state.vertex_uniform_buffers[idx] = buf;
                }
                for (const auto &[idx, img] : pvs.textures) {
                    state.vertex_textures[idx] = img;
                }
            }
        } else {
            state.vertex_program = 0u;
            state.stride = 0u;
            state.textured = false;
            state.vertex_default_uniform_buffer = 0u;
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[SET PCVS] ctx=" << vitarecomp::hex32(ctx.gpr[0])
                      << " state=" << vitarecomp::hex32(ctx.gpr[1])
                      << " vp=" << vitarecomp::hex32(state.vertex_program)
                      << " stride=" << state.stride << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xE297D7AFu, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedFragmentStateInit(state, fragmentProgram, memBlock)
        if (ctx.gpr[0] != 0u) {
            auto &pfs = pipeline->precomputed_fragment_states[ctx.gpr[0]];
            pfs = PrecomputedFragmentState{};
            pfs.fragment_program = ctx.gpr[1];
            pfs.mem_block = ctx.gpr[2];
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x91236858u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer(state, defaultBuffer)
        if (ctx.gpr[0] != 0u) {
            pipeline->precomputed_fragment_states[ctx.gpr[0]].default_uniform_buffer = ctx.gpr[1];
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xB452F1FBu, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedFragmentStateSetUniformBuffer(state, bufferIndex, bufferData)
        if (ctx.gpr[0] != 0u) {
            pipeline->precomputed_fragment_states[ctx.gpr[0]].uniform_buffers[ctx.gpr[1]] = ctx.gpr[2];
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x29118BF1u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedFragmentStateSetTexture(precomputedFragmentState, textureIndex, texture)
        if (ctx.gpr[0] != 0u) {
            const auto tex = pipeline->textures.find(ctx.gpr[2]);
            auto &textures = pipeline->precomputed_fragment_states[ctx.gpr[0]].textures;
            if (tex != pipeline->textures.end()) {
                textures[ctx.gpr[1]] = tex->second;
            } else {
                textures.erase(ctx.gpr[1]);
            }
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[PRECOMP FRAG SET TEX] state=" << vitarecomp::hex32(ctx.gpr[0])
                      << " idx=" << ctx.gpr[1]
                      << " tex=" << vitarecomp::hex32(ctx.gpr[2]) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xAD2F48D9u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        auto &state = pipeline->contexts[ctx.gpr[0]];
        state.fragment_program = ctx.gpr[1];
        if (gxm_trace_enabled()) {
            std::cerr << "[SET FP] ctx=" << vitarecomp::hex32(ctx.gpr[0]) << " fp=" << vitarecomp::hex32(ctx.gpr[1]) << '\n';
        }
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceGxm", 0xF8952750u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmSetPrecomputedFragmentState(context, precomputedState)
        auto &state = pipeline->contexts[ctx.gpr[0]];
        if (ctx.gpr[1] != 0u) {
            const auto it = pipeline->precomputed_fragment_states.find(ctx.gpr[1]);
            if (it != pipeline->precomputed_fragment_states.end()) {
                const auto &pfs = it->second;
                state.fragment_program = pfs.fragment_program;
                state.fragment_default_uniform_buffer = pfs.default_uniform_buffer;
                for (const auto &[idx, buf] : pfs.uniform_buffers) {
                    state.fragment_uniform_buffers[idx] = buf;
                }
                if (!pfs.textures.empty()) {
                    const auto tex0 = pfs.textures.find(0u);
                    state.texture = (tex0 != pfs.textures.end()) ? tex0->second : pfs.textures.begin()->second;
                } else {
                    state.texture = Image{};
                }
            }
        } else {
            state.fragment_program = 0u;
            state.fragment_default_uniform_buffer = 0u;
            state.texture = Image{};
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[SET PCFS] ctx=" << vitarecomp::hex32(ctx.gpr[0])
                      << " state=" << vitarecomp::hex32(ctx.gpr[1])
                      << " fp=" << vitarecomp::hex32(state.fragment_program)
                      << " tex=" << vitarecomp::hex32(state.texture.base) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x65DD0C84u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmSetUniformDataF(uniformBuffer, parameter, componentOffset, componentCount, sourceData)
        const std::uint32_t uniform_buffer = ctx.gpr[0];
        const std::uint32_t param = ctx.gpr[1];
        const std::uint32_t component_offset = ctx.gpr[2];
        const std::uint32_t component_count = ctx.gpr[3];
        const std::uint32_t source_data = rt.memory().is_mapped(ctx.sp(), 4u) ? rt.memory().read32(ctx.sp()) : 0u;
        if (uniform_buffer != 0u && param != 0u && source_data != 0u &&
            component_count > 0u && component_count <= 1024u &&
            rt.memory().is_mapped(param, 16u) &&
            rt.memory().is_mapped(source_data, component_count * 4u)) {
            const std::uint32_t w1 = rt.memory().read32(param + 4u);
            const std::uint32_t ptype = (w1 >> 4u) & 0xFu;
            const std::uint32_t res_idx = rt.memory().read32(param + 12u);
            if (gxm_trace_enabled()) {
                static std::unordered_set<std::string> seen_uniforms;
                const std::string uname = gxp_param_name(rt.memory(), param);
                bool any_nonzero = false;
                for (std::uint32_t k = 0; k < component_count; ++k) {
                    if (std::bit_cast<float>(rt.memory().read32(source_data + k * 4u)) != 0.0f) {
                        any_nonzero = true;
                        break;
                    }
                }
                const std::string tag = uname + ":" + std::to_string(res_idx) + (any_nonzero ? ":nz" : ":z");
                if (seen_uniforms.insert(tag).second) {
                    std::cerr << "[SET UNIFORM] buf=" << vitarecomp::hex32(uniform_buffer)
                              << " lr=" << vitarecomp::hex32(ctx.lr())
                              << " name=" << uname
                              << " res=" << res_idx << " ptype=" << ptype
                              << " off=" << component_offset << " cnt=" << component_count
                              << " vals=";
                    for (std::uint32_t k = 0; k < std::min(component_count, 16u); ++k) {
                        std::cerr << ' ' << std::bit_cast<float>(rt.memory().read32(source_data + k * 4u));
                    }
                    std::cerr << '\n';
                }
            }
            if (ptype == 1u) { // F16
                const std::uint32_t dst_addr = uniform_buffer + res_idx * 4u + component_offset * 2u;
                if (rt.memory().is_mapped(dst_addr, component_count * 2u)) {
                    for (std::uint32_t i = 0; i < component_count; ++i) {
                        const float f = std::bit_cast<float>(rt.memory().read32(source_data + i * 4u));
                        rt.memory().write16(dst_addr + i * 2u, float_to_half(f));
                    }
                }
            } else { // F32 (default)
                const std::uint32_t dst_addr = uniform_buffer + res_idx * 4u + component_offset * 4u;
                const std::uint32_t byte_count = component_count * 4u;
                if (rt.memory().is_mapped(dst_addr, byte_count)) {
                    std::vector<std::uint8_t> bytes(byte_count);
                    rt.memory().read_bytes(source_data, bytes);
                    rt.memory().write_bytes(dst_addr, bytes);
                }
            }
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xC68015E4u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmSetVertexUniformBuffer(context, bufferIndex, bufferData)
        pipeline->contexts[ctx.gpr[0]].vertex_uniform_buffers[ctx.gpr[1]] = ctx.gpr[2];
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xEA0FC310u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmSetFragmentUniformBuffer(context, bufferIndex, bufferData)
        pipeline->contexts[ctx.gpr[0]].fragment_uniform_buffers[ctx.gpr[1]] = ctx.gpr[2];
        ctx.gpr[0] = 0u;
    });
    // Precomputed draw functions
    runtime.register_hle("SceGxm", 0xA197F096u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedDrawInit(precomputedDraw, vertexProgram, memBlock)
        if (ctx.gpr[0] != 0u) {
            auto &pd = pipeline->precomputed_draws[ctx.gpr[0]];
            pd = PrecomputedDraw{};
            pd.vertex_program = ctx.gpr[1];
            pd.mem_block = ctx.gpr[2];
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[PRECOMP DRAW INIT] draw=" << vitarecomp::hex32(ctx.gpr[0])
                      << " vp=" << vitarecomp::hex32(ctx.gpr[1])
                      << " mem=" << vitarecomp::hex32(ctx.gpr[2]) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x884D0D08u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedDrawSetParams(precomputedDraw, primType, indexType, indexData, indexCount)
        if (ctx.gpr[0] != 0u) {
            auto &pd = pipeline->precomputed_draws[ctx.gpr[0]];
            pd.prim_type = ctx.gpr[1];
            pd.index_type = ctx.gpr[2];
            pd.index_data = ctx.gpr[3];
            pd.index_count = rt.memory().is_mapped(ctx.sp(), 4u) ? rt.memory().read32(ctx.sp()) : 0u;
            pd.index_wrap = 0u;
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[PRECOMP SET PARAMS] draw=" << vitarecomp::hex32(ctx.gpr[0])
                      << " prim=" << vitarecomp::hex32(ctx.gpr[1])
                      << " idxType=" << vitarecomp::hex32(ctx.gpr[2])
                      << " indices=" << vitarecomp::hex32(ctx.gpr[3]) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x3A7B1633u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedDrawSetParamsInstanced(precomputedDraw, primType, indexType, indexData, indexCount, indexWrap)
        if (ctx.gpr[0] != 0u) {
            auto &pd = pipeline->precomputed_draws[ctx.gpr[0]];
            pd.prim_type = ctx.gpr[1];
            pd.index_type = ctx.gpr[2];
            pd.index_data = ctx.gpr[3];
            pd.index_count = rt.memory().is_mapped(ctx.sp(), 4u) ? rt.memory().read32(ctx.sp()) : 0u;
            pd.index_wrap = rt.memory().is_mapped(ctx.sp() + 4u, 4u) ? rt.memory().read32(ctx.sp() + 4u) : 0u;
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[PRECOMP SET PARAMS INST] draw=" << vitarecomp::hex32(ctx.gpr[0])
                      << " prim=" << vitarecomp::hex32(ctx.gpr[1])
                      << " idxType=" << vitarecomp::hex32(ctx.gpr[2])
                      << " indices=" << vitarecomp::hex32(ctx.gpr[3]) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0x6C936214u, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedDrawSetVertexStream(precomputedDraw, streamIndex, streamData)
        if (ctx.gpr[0] != 0u && ctx.gpr[1] < 16u) {
            pipeline->precomputed_draws[ctx.gpr[0]].vertex_streams[ctx.gpr[1]] = ctx.gpr[2];
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[PRECOMP SET VS] draw=" << vitarecomp::hex32(ctx.gpr[0])
                      << " stream=" << ctx.gpr[1] << " vs=" << vitarecomp::hex32(ctx.gpr[2]) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xB6C6F571u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmPrecomputedDrawSetAllVertexStreams(precomputedDraw, streamDataArray)
        if (ctx.gpr[0] != 0u) {
            auto &pd = pipeline->precomputed_draws[ctx.gpr[0]];
            pd.stream_data_array = ctx.gpr[1];
            if (ctx.gpr[1] != 0u) {
                for (std::uint32_t i = 0u; i < 4u; ++i) {
                    if (rt.memory().is_mapped(ctx.gpr[1] + i * 4u, 4u)) {
                        pd.vertex_streams[i] = rt.memory().read32(ctx.gpr[1] + i * 4u);
                    }
                }
            }
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[PRECOMP SET ALL VS] draw=" << vitarecomp::hex32(ctx.gpr[0])
                      << " streams=" << vitarecomp::hex32(ctx.gpr[1]) << '\n';
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceGxm", 0xED3F78B8u, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceGxmDrawPrecomputed(context, precomputedDraw)
        const auto pd_it = pipeline->precomputed_draws.find(ctx.gpr[1]);
        if (pd_it == pipeline->precomputed_draws.end()) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        const auto &pd = pd_it->second;
        DrawState effective = pipeline->contexts[ctx.gpr[0]];
        if (pd.vertex_program != 0u && effective.vertex_program == 0u) {
            effective.vertex_program = pd.vertex_program;
            const auto layout = pipeline->layouts.find(pd.vertex_program);
            effective.stride = (layout == pipeline->layouts.end()) ? 0u : layout->second.first;
            effective.textured = (layout != pipeline->layouts.end()) && layout->second.second;
        }
        if (pd.vertex_streams[0] != 0u) {
            effective.vertices = pd.vertex_streams[0];
        } else if (pd.stream_data_array != 0u && rt.memory().is_mapped(pd.stream_data_array, 4u)) {
            const std::uint32_t stream0 = rt.memory().read32(pd.stream_data_array);
            if (stream0 != 0u) effective.vertices = stream0;
        }
        if (gxm_trace_enabled()) {
            std::cerr << "[DRAW PRECOMPUTED] ctx=" << vitarecomp::hex32(ctx.gpr[0])
                      << " precomp=" << vitarecomp::hex32(ctx.gpr[1])
                      << " count=" << pd.index_count << '\n';
        }
        const bool rendered = execute_draw(
            rt, *pipeline, ctx.gpr[0], effective, pd.prim_type, pd.index_type, pd.index_data, pd.index_count);
        ctx.gpr[0] = rendered ? 0u : 0xFFFFFFFFu;
    });
    // Remaining SceGxm lifecycle/state stubs
    runtime.register_hle("SceGxm", 0x0733D8AEu, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        pipeline->finish(rt.memory());
        ctx.gpr[0] = 0u; // sceGxmFinish
    });
    runtime.register_hle("SceGxm", 0x099134F5u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceGxmUnmapVertexUsseMemory
    });
    runtime.register_hle("SceGxm", 0x80CCEDBBu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceGxmUnmapFragmentUsseMemory
    });
    runtime.register_hle("SceGxm", 0x0B94C50Au, [pipeline](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        pipeline->finish(rt.memory());
        ctx.gpr[0] = 0u; // sceGxmDestroyRenderTarget
    });
    runtime.register_hle("SceGxm", 0x889AE88Cu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceGxmSyncObjectDestroy
    });
    runtime.register_hle("SceGxm", 0x613639FAu, [pipeline](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        pipeline->surfaces.erase(ctx.gpr[0]);
        ctx.gpr[0] = 0u; // sceGxmColorSurfaceInitDisabled
    });
    runtime.register_hle("SceGxm", 0x70C86868u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceGxmSetRegionClip
    });
}

} // namespace vitahle
