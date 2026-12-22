#pragma once

#include "vitarecomp/deferred_writes.hpp"

#include <bit>
#include <memory>
#include <span>

namespace vitahle::gxm {

enum class PixelSwizzle {
    Abgr,
    Argb,
    Rgba,
    Bgra,
    Yuv420p3,
    Yvu420p3,
};

enum class TextureStorage { Direct, Indexed8, Bc1 };

struct Image {
    std::uint32_t base = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pitch = 0;
    PixelSwizzle swizzle = PixelSwizzle::Abgr;
    bool tiled = false;
    bool swizzled = false;
    bool force_opaque = false;
    TextureStorage storage = TextureStorage::Direct;
    std::uint32_t palette = 0;
};

struct FragmentProgramInfo {
    std::uint32_t header = 0;
    std::uint32_t blend_raw = 0;
    std::uint8_t color_mask = 0xFu;
    std::uint8_t color_func = 0u;
    std::uint8_t alpha_func = 0u;
    std::uint8_t color_src = 1u;
    std::uint8_t color_dst = 0u;
    std::uint8_t alpha_src = 1u;
    std::uint8_t alpha_dst = 0u;
    std::int32_t color_off = -1;
    bool color_is_f16 = false;
    std::int32_t param_color_all_off = -1;
    std::int32_t mod_color_off = -1;
    std::int32_t effect_power_off = -1;
};

struct Vertex {
    float x, y, u, v;
    float r, g, b, a;
};

inline bool is_yuv420p3(PixelSwizzle swizzle) noexcept {
    return swizzle == PixelSwizzle::Yuv420p3 || swizzle == PixelSwizzle::Yvu420p3;
}

// Bounds checks and raw GPU uploads must cover the same guest bytes.
inline std::uint32_t image_bytes(const Image &image) {
    if (is_yuv420p3(image.swizzle)) return image.pitch * image.height * 3u / 2u;
    const auto rows = image.swizzled ? std::bit_ceil(image.height) :
                      image.tiled ? (image.height + 31u) & ~31u : image.height;
    if (image.storage == TextureStorage::Indexed8) return image.pitch * rows;
    if (image.storage == TextureStorage::Bc1)
        return ((image.pitch + 3u) / 4u) * ((rows + 3u) / 4u) * 8u;
    return image.pitch * rows * 4u;
}

class Gpu {
public:
    virtual ~Gpu() = default;
    std::shared_ptr<vitarecomp::DeferredWrites> pending;
    virtual bool native_presentation() const = 0;
    virtual void *decoder_device() const = 0;
    virtual bool video(unsigned base, void *texture, unsigned slice, std::shared_ptr<void> frame) = 0;
    virtual void forget_video(unsigned base) = 0;
    // Compact control-hint region at the bottom left of a 960x544 frame.
    static constexpr unsigned hint_width = 112, hint_y = 513, hint_rows = 24;
    static constexpr unsigned hint_bytes = hint_width * hint_rows * 4;
    virtual std::span<const std::uint8_t> hint_pixels(unsigned base) = 0;
    virtual bool present(void *renderer, std::span<const std::uint8_t> frame, unsigned base, int x, int y, int w, int h) = 0;
    virtual bool draw(vitarecomp::GuestMemory &, const Image &target, const Image *source,
                      std::span<const Vertex>, bool strip, bool fan, const FragmentProgramInfo &) = 0;
    virtual void finish(vitarecomp::GuestMemory &) = 0;
};

struct SharedGpu {
    std::shared_ptr<vitarecomp::DeferredWrites> pending;
    std::shared_ptr<Gpu> gpu;
};
#ifdef _WIN32
std::unique_ptr<Gpu> create_gpu(bool stats, void *renderer);
#else
inline std::unique_ptr<Gpu> create_gpu(bool, void *) { return {}; }
#endif

} // namespace vitahle::gxm
