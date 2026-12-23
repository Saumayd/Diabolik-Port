#include "save_dialog.hpp"
#include "chapter_fade.hpp"
#include "gxm_gpu.hpp"
#include "headless_input.hpp"
#include "vitahle/hle_runtime.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <vector>

#ifdef VITAHLE_HAS_SDL2
#include "desktop_controls.hpp"
#endif

namespace vitahle {

#ifdef VITAHLE_HAS_SDL2
namespace {
// Word choices share a scene with ordinary dialogue. Only cover the baked-in
// legend when both the D-pad and confirm glyphs are present in the footer.
bool has_choice_legend(std::span<const std::uint8_t> frame) {
    const bool compact = frame.size() == gxm::Gpu::hint_bytes;
    if (!compact && frame.size() != 960 * 544 * 4) return false;
    auto bright = [&](unsigned x, unsigned y) {
        const auto offset = compact ? (y - gxm::Gpu::hint_y) * gxm::Gpu::hint_width + x : y * 960 + x;
        const auto pixel = frame.subspan(offset * 4, 3);
        return std::min({pixel[0], pixel[1], pixel[2]}) > 165;
    };
    return bright(16, 515) && bright(16, 536) && bright(6, 525) && bright(26, 525)
        && !bright(16, 525) && bright(105, 515) && bright(105, 525) && !bright(105, 519);
}

void draw_english_hints(SDL_Renderer *renderer, const SDL_Rect &dst, std::uint32_t scene,
                        std::span<const std::uint8_t> frame) {
    constexpr unsigned ink = 0x211420, gold = 0xedc38e, white = 0xfff4e6;
    const char *hint = nullptr;
    switch (scene) {
    case 0x00000005:
        if (!has_choice_legend(frame)) return;
        hint = "ARROWS MOVE   C SELECT";
        break;
    case 0x00000006:
        hint = "TAB TYPE  ARROWS MOVE  C PICK  V BACK  Q E FIELD  SPACE DONE  BKSP TITLE";
        break;
    case 0x00101e06:
    case 0x000d1e06:
        if (!has_choice_legend(frame)) return;
        hint = "ARROWS MOVE   C SELECT";
        break;
    case 0x070d1e06:
        hint = "C OR V BACK   Q E CHANGE CHARACTER";
        break;
    case 0x080d1e06:
        if (!has_choice_legend(frame)) return;
        hint = "ARROWS MOVE   C SELECT   V BACK   Q E PAGE   Z RESET";
        break;
    case 0x00140000: // Special menu and its character selector
    case 0x060d1e06:
        if (!has_choice_legend(frame)) return;
        hint = "ARROWS MOVE   C SELECT   V BACK";
        break;
    case 0x090d1e06:
    case 0x00090006:
        if (!has_choice_legend(frame)) return;
        hint = "ARROWS MOVE   C SELECT   V BACK   Q E CHAPTER PAGE   SPACE MENU";
        break;
    case 0x020d1e06:
        hint = "ARROWS SCROLL   C REPLAY   V BACK";
        break;
    default:
        return;
    }
    Overlay ui(renderer, dst);
    if (scene == 6) {
        ui.box(314, 94, 457, 37, ink);
        ui.box(314, 129, 457, 2, gold);
        ui.label(354, 105, "FAMILY NAME", 2, white);
        ui.label(609, 105, "FIRST NAME", 2, white);
    }
    ui.box(0, 510, 960, 34, ink);
    ui.label(18, 521, hint, 2, white);
}
} // namespace
#endif

void register_sce_display(vitarecomp::Runtime &runtime, std::shared_ptr<GuestThreads> threads,
                          std::shared_ptr<KeyboardInput> keyboard, bool english, std::shared_ptr<gxm::SharedGpu> shared) {
    struct Scanout {
        std::uint32_t width = 960, height = 544, pitch = 960;
        std::vector<std::uint8_t> last;
#ifdef VITAHLE_HAS_SDL2
        DesktopControls controls;
#endif
        std::uint64_t updates = 0, repeats = 0, presents = 0;
        bool pending = true, need_upload = false, seen_title = false;
        std::optional<HeadlessScript> headless_script;
        ~Scanout() {
            if (std::getenv("DIABOLIK_GXM_STATS"))
                std::cerr << "[GXM stats] scanout_uploads=" << updates << " unchanged=" << repeats << " presents=" << presents << '\n';
        }
    };
    auto scanout = std::make_shared<Scanout>();
    if (keyboard->headless) {
        scanout->headless_script = HeadlessScript::from_env();
    }
#ifdef VITAHLE_HAS_SDL2
    runtime.register_hle("LimitedNameEntry", 0x8107329Au,
        [scanout, keyboard, english](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
            scanout->controls.name_input.update(rt, ctx, *keyboard, english);
        });
#endif
    auto present = [scanout, keyboard, english, shared](vitarecomp::Runtime &rt) {
#ifdef VITAHLE_HAS_SDL2
        auto *renderer = static_cast<SDL_Renderer *>(rt.sdl_renderer());
        auto *texture = static_cast<SDL_Texture *>(rt.framebuffer_texture());
        if (!renderer || !texture || !rt.framebuffer_addr() || !rt.framebuffer_size()) return;

        // A dialogue frame can span many waits and rotate through several guest
        // buffers. Compare contents, since the CPU can also update the same address.
        const auto base = rt.framebuffer_addr();
        const auto bytes = scanout->pitch * scanout->height * 4u;
        const auto *block = rt.memory().find_memblock_by_addr(base);
        auto scene = english && rt.memory().is_mapped(ChapterFade::scene_address, 4)
                   ? menu_scene(rt.memory().read32(ChapterFade::scene_address)) : 0;
        // After restarting, Special uses mode zero without the ending marker.
        // Avoid inspecting every boot movie frame before the first title menu.
        if (scene == 5) scanout->seen_title = true;
        if (!scene && scanout->seen_title) scene = 0x140000;
        // The translated control legend inspects a few rendered pixels.
        const bool inspect = scene == 5 || scene == 0x140000 || scene == 0x101e06 || scene == 0xd1e06 || scene == 0x80d1e06 ||
                             scene == 0x60d1e06 || scene == 0x90d1e06 || scene == 0x90006;
        bool resident = shared && shared->gpu && shared->pending &&
            scanout->width == 960 && scanout->height == 544 && scanout->pitch == 960 &&
            shared->pending->lookup(base);
        std::span<const std::uint8_t> hints;
        if (resident && inspect) {
            hints = shared->gpu->hint_pixels(base);
            if (hints.empty()) resident = false;
        }
        if (block && scanout->width == 960 && scanout->height == 544 && scanout->pitch == 960 &&
            bytes <= block->size - (base - block->base)) {
            if (!resident) {
                const auto *src = rt.memory().host_ptr(base);
                if (!src) return;
                if (scanout->last.size() == bytes && !std::memcmp(src, scanout->last.data(), bytes)) {
                    ++scanout->repeats;
                } else {
                    scanout->last.assign(src, src + bytes);
                    scanout->need_upload = true;
                    scanout->pending = true;
                }
            } else {
                scanout->last.clear();
            }
        } else {
            scanout->last.clear();
            scanout->need_upload = false;
            void *pixels = nullptr;
            int pitch = 0;
            if (SDL_LockTexture(texture, nullptr, &pixels, &pitch) == 0) {
                for (std::uint32_t y = 0; y < scanout->height; ++y)
                    rt.memory().read_bytes(base + y * scanout->pitch * 4u,
                        {static_cast<std::uint8_t *>(pixels) + y * pitch, scanout->width * 4u});
                SDL_UnlockTexture(texture);
                ++scanout->updates;
                scanout->pending = true;
            }
        }

        // The guest often waits twice for one submission. Avoid a second
        // blocking vsync, but keep polling input and refreshing the save dialog.
        const bool dialog = keyboard->dialog && keyboard->dialog->active();
        scanout->controls.name_input.scene(*keyboard, english && scene == 6 && !dialog);
        if (scanout->controls.needs_redraw(SDL_GetTicks64()) || scanout->pending || dialog) {
            int w = 0, h = 0;
            if (SDL_GetRendererOutputSize(renderer, &w, &h) == 0) {
                const double scale = std::min(w / 960.0, h / 544.0);
                const int width = static_cast<int>(960 * scale + 0.5);
                const int height = static_cast<int>(544 * scale + 0.5);
                const SDL_Rect dst{(w - width) / 2, (h - height) / 2, width, height};
                SDL_RenderClear(renderer);
                if ((!resident && scanout->last.empty()) || !shared || !shared->gpu ||
                    !shared->gpu->present(renderer, scanout->last, base, dst.x, dst.y, width, height)) {
                    if (resident) {
                        scanout->last.resize(bytes);
                        rt.memory().read_bytes(base, scanout->last);
                        scanout->need_upload = true;
                    }
                    if (scanout->need_upload && !scanout->last.empty()) {
                        if (SDL_UpdateTexture(texture, nullptr, scanout->last.data(), 960 * 4) != 0) return;
                        scanout->need_upload = false;
                        ++scanout->updates;
                    }
                    SDL_RenderCopy(renderer, texture, nullptr, &dst);
                }
                if (english && !dialog)
                    draw_english_hints(renderer, dst, scene, hints.empty()
                        ? std::span<const std::uint8_t>(scanout->last) : hints);
                if (dialog) keyboard->dialog->draw(renderer, dst);
                scanout->controls.draw(renderer, dst);
                if (keyboard->headless && scanout->headless_script.has_value()) {
                    scanout->headless_script->tick(rt, *keyboard, scene, [&](const std::filesystem::path &snap_path) {
                        std::vector<std::uint8_t> rgba(960u * 544u * 4u);
                        const bool read_ok = (SDL_RenderReadPixels(renderer, &dst, SDL_PIXELFORMAT_ABGR8888,
                                                                   rgba.data(), 960 * 4) == 0);
                        if (!read_ok && base && bytes >= rgba.size()) {
                            rt.memory().read_bytes(base, rgba);
                        }
                        std::uint64_t hash = 14695981039346656037ull;
                        std::size_t non_black = 0;
                        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
                            const std::uint32_t px = static_cast<std::uint32_t>(rgba[i]) |
                                                     (static_cast<std::uint32_t>(rgba[i + 1]) << 8u) |
                                                     (static_cast<std::uint32_t>(rgba[i + 2]) << 16u);
                            if (px != 0u) ++non_black;
                        }
                        for (std::uint8_t b : rgba) {
                            hash ^= static_cast<std::uint64_t>(b);
                            hash *= 1099511628211ull;
                        }
                        (void)HeadlessScript::write_bmp24(snap_path, rgba, 960u, 544u);
                        std::cerr << "[FB SNAP] path=" << snap_path.string()
                                  << " non_black=" << non_black << "/" << (960u * 544u)
                                  << " hash=0x" << std::hex << hash << std::dec << '\n';
                    });
                }
                SDL_RenderPresent(renderer);
                ++scanout->presents;
                scanout->pending = dialog; // redraw once after the dialog closes
            }
        }

        SDL_Event event;
        auto *window = static_cast<SDL_Window *>(rt.sdl_window());
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_RENDER_DEVICE_RESET || event.type == SDL_RENDER_TARGETS_RESET)
                scanout->last.clear();
            if (event.type == SDL_WINDOWEVENT) scanout->pending = true;
            if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                scanout->controls.reset(*keyboard);
            if (scanout->controls.event(*keyboard, window, event)) scanout->pending = true;
            if (event.type == SDL_QUIT) rt.stop("Window closed");
        }
#else
        (void)rt;
#endif
    };
    auto set_fb = [scanout](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto params = ctx.gpr[0];
        if (params == 0u) {
            rt.set_framebuffer(0u, 0u);
            ctx.gpr[0] = 0u;
            return;
        }
        auto &mem = rt.memory();
        if (!mem.is_mapped(params, 24u) || mem.read32(params) != 24u) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        const auto base = mem.read32(params + 4u);
        const auto pitch = mem.read32(params + 8u);
        const auto width = mem.read32(params + 16u);
        const auto height = mem.read32(params + 20u);
        const auto bytes = std::uint64_t{pitch} * height * 4u;
        if (!base || !width || !height || width > 960u || height > 544u || width > pitch || bytes > UINT32_MAX ||
            !mem.is_mapped(base, static_cast<std::uint32_t>(bytes))) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        if (std::getenv("DIABOLIK_GXM_TRACE") != nullptr) {
            static std::uint32_t last_fb = 0u;
            if (base != last_fb) {
                std::cerr << "[SET FB] base=" << vitarecomp::hex32(base) << " " << width << "x" << height
                          << "@" << pitch << '\n';
                last_fb = base;
            }
        }
        scanout->pending = true;
#ifdef VITAHLE_HAS_SDL2
        scanout->controls.submitted(SDL_GetTicks64());
#endif
        scanout->width = width;
        scanout->height = height;
        scanout->pitch = pitch;
        rt.set_framebuffer(base, static_cast<std::uint32_t>(bytes));
        ctx.gpr[0] = 0u;
    };
    runtime.register_hle("SceDisplay", 0x7A410B64u, set_fb);
    runtime.register_hle("SceDisplayUser", 0x7A410B64u, set_fb);
    auto wait = [present, threads](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        present(rt);
        static const bool fast_mode = std::getenv("DIABOLIK_FAST") != nullptr;
        delay_guest_thread(*threads, fast_mode ? 2'000u : 16'000u);
        ctx.gpr[0] = 0;
    };
    runtime.register_hle("SceDisplay", 0x5795E898u, wait);
    runtime.register_hle("SceDisplay", 0x9423560Cu, wait);
    runtime.register_hle("SceDisplay", 0x7D9864A8u, wait); // sceDisplayWaitSetFrameBufMulti
    runtime.register_hle("SceDisplay", 0x98436A80u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceDisplayUnregisterVblankStartCallback
    });
}

} // namespace vitahle
