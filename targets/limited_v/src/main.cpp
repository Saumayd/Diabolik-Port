#include "vitarecomp/arm_interpreter.hpp"
#include "vitarecomp/common.hpp"
#include "vitarecomp/guest_execution.hpp"
#include "vitahle/hle_runtime.hpp"
#include "vitarecomp/vita_elf.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(DIABOLIK_HAS_GENERATED_CODE)
void vitarecomp_register_all(vitarecomp::Runtime &rt);
namespace vitarecomp::generated {
void sub_8109E5EA(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_810A0D26(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8115D93A(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8115F188(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_81167090(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_811678D4(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_811684C0(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_81096A12(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_811651EC(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8116548A(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_811959CE(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_811968DC(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_81195034(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8119502A(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8119503E(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_81162F28(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8116024A(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8115EF66(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8104FD30(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8105080C(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_81033C0A(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_810500CA(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_8115F070(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_81164356(vitarecomp::Runtime &, vitarecomp::ArmContext &);
void sub_81165946(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8116B4D8(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8116B620(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8116B6B2(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8116B78A(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8116B86A(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
void sub_8116BAFC(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx);
}
#endif

namespace {

#if defined(DIABOLIK_HAS_GENERATED_CODE)
#define DIABOLIK_AOT_FN(sym) &vitarecomp::generated::sym
#else
#define DIABOLIK_AOT_FN(sym) nullptr
#endif

inline void call_guest_original(vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx,
                                [[maybe_unused]] std::uint32_t encoded_pc,
                                [[maybe_unused]] vitarecomp::Runtime::RecompiledFunction aot_fn) {
#if defined(DIABOLIK_HAS_GENERATED_CODE)
    aot_fn(rt, ctx);
#else
    rt.dispatch_fallback(encoded_pc, ctx);
#endif
}

} // namespace

#ifdef VITAHLE_HAS_SDL2
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#endif
#ifdef _WIN32
#include "windows_player.hpp"
#endif

namespace {

std::uint32_t g_framebuffer_addr = 0u;
std::uint32_t g_framebuffer_size = 0u;
SDL_Window *g_window = nullptr;
SDL_Surface *g_surface = nullptr;
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_framebuffer_texture = nullptr;

struct RunnerOptions {
    std::optional<std::filesystem::path> eboot_path;
#ifdef _WIN32
    bool portable = windows_player::packaged();
    bool check_game = false;
#else
    static constexpr bool portable = false;
#endif
    bool headless = false;
    std::optional<std::uint64_t> exit_ms;
    std::optional<std::filesystem::path> dump_fb_path;
};

bool env_flag_enabled(const char *name) noexcept {
    const char *val = std::getenv(name);
    return val != nullptr && val[0] != '\0' && std::string_view(val) != "0";
}

std::optional<std::uint64_t> parse_uint64(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0u;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

bool parse_options(int argc, char **argv, RunnerOptions &out) {
    out.headless = env_flag_enabled("DIABOLIK_HEADLESS");
    if (const char *env_exit = std::getenv("DIABOLIK_EXIT_MS"); env_exit != nullptr && env_exit[0] != '\0') {
        const auto parsed = parse_uint64(env_exit);
        if (!parsed.has_value()) {
            std::cerr << "Invalid DIABOLIK_EXIT_MS value: " << env_exit << "\n";
            return false;
        }
        out.exit_ms = *parsed;
    }
    if (const char *env_dump = std::getenv("DIABOLIK_DUMP_FB"); env_dump != nullptr && env_dump[0] != '\0') {
        out.dump_fb_path = std::filesystem::path(env_dump);
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--headless") {
            out.headless = true;
#ifdef _WIN32
        } else if (arg == "--portable" || arg == "--check-game") {
            out.portable = true;
            out.check_game |= arg == "--check-game";
#endif
        } else if (arg == "--exit-ms") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --exit-ms\n";
                return false;
            }
            const auto parsed = parse_uint64(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --exit-ms value: " << argv[i] << "\n";
                return false;
            }
            out.exit_ms = *parsed;
        } else if (arg.starts_with("--exit-ms=")) {
            const auto val = arg.substr(10);
            const auto parsed = parse_uint64(val);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --exit-ms value: " << val << "\n";
                return false;
            }
            out.exit_ms = *parsed;
        } else if (arg == "--dump-fb") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --dump-fb\n";
                return false;
            }
            out.dump_fb_path = std::filesystem::path(argv[++i]);
        } else if (arg.starts_with("--dump-fb=")) {
            const auto val = arg.substr(10);
            if (val.empty()) {
                std::cerr << "Invalid empty --dump-fb path\n";
                return false;
            }
            out.dump_fb_path = std::filesystem::path(val);
        } else if (arg.starts_with('-')) {
            std::cerr << "Unknown option: " << arg << "\n";
            return false;
        } else if (!out.eboot_path.has_value()) {
#ifdef _WIN32
            out.eboot_path = windows_player::argument(i);
#else
            out.eboot_path = std::filesystem::path(arg);
#endif
        } else {
            std::cerr << "Unexpected positional argument: " << arg << "\n";
            return false;
        }
    }
    return true;
}

std::string hex64(std::uint64_t value) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x0000000000000000";
    for (int i = 0; i < 16; ++i) {
        out[17 - i] = digits[value & 0xFu];
        value >>= 4u;
    }
    return out;
}

bool write_bmp24(const std::filesystem::path &path,
                 std::span<const std::uint8_t> rgba,
                 std::uint32_t width,
                 std::uint32_t height) {
    if (width == 0u || height == 0u) {
        return false;
    }
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "Failed to open framebuffer dump output: " << path.string() << "\n";
        return false;
    }

    const std::uint32_t row_stride = (width * 3u + 3u) & ~3u;
    const std::uint32_t pixel_bytes = row_stride * height;
    const std::uint32_t file_size = 54u + pixel_bytes;

    std::array<std::uint8_t, 54> hdr{};
    hdr[0] = 'B';
    hdr[1] = 'M';
    vitarecomp::write_le32(&hdr[2], file_size);
    vitarecomp::write_le32(&hdr[10], 54u);
    vitarecomp::write_le32(&hdr[14], 40u);
    vitarecomp::write_le32(&hdr[18], width);
    vitarecomp::write_le32(&hdr[22], height);
    vitarecomp::write_le16(&hdr[26], 1u);
    vitarecomp::write_le16(&hdr[28], 24u);
    vitarecomp::write_le32(&hdr[34], pixel_bytes);

    out.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));

    std::vector<std::uint8_t> row_buf(row_stride, 0u);
    for (std::uint32_t y = height; y > 0u; --y) {
        const std::size_t row = static_cast<std::size_t>(y - 1u);
        for (std::uint32_t x = 0u; x < width; ++x) {
            const std::size_t src_off = (row * width + x) * 4u;
            if (src_off + 2u < rgba.size()) {
                row_buf[x * 3u + 0u] = rgba[src_off + 2u]; // B
                row_buf[x * 3u + 1u] = rgba[src_off + 1u]; // G
                row_buf[x * 3u + 2u] = rgba[src_off + 0u]; // R
            } else {
                row_buf[x * 3u + 0u] = 0u;
                row_buf[x * 3u + 1u] = 0u;
                row_buf[x * 3u + 2u] = 0u;
            }
        }
        out.write(reinterpret_cast<const char *>(row_buf.data()), static_cast<std::streamsize>(row_buf.size()));
    }
    if (!out) {
        std::cerr << "Failed while writing framebuffer dump: " << path.string() << "\n";
        return false;
    }
    return true;
}

void dump_framebuffer(const vitarecomp::Runtime &runtime, const std::filesystem::path &path) {
    constexpr std::uint32_t kWidth = 960u;
    constexpr std::uint32_t kHeight = 544u;
    constexpr std::size_t kDefaultPixels = static_cast<std::size_t>(kWidth) * kHeight;

    const std::uint32_t fb_addr = runtime.framebuffer_addr();
    const std::uint32_t fb_size = runtime.framebuffer_size();
    if (fb_addr == 0u || fb_size == 0u || !runtime.memory().is_mapped(fb_addr, fb_size)) {
        std::cout << "[FB CHECK] size=0 non_black=0/" << kDefaultPixels
                  << " hash=" << hex64(14695981039346656037ull) << "\n";
        std::cerr << "Framebuffer is unmapped or empty; skipping image dump to " << path.string() << "\n";
        return;
    }

    std::vector<std::uint8_t> fb_bytes(fb_size);
    runtime.memory().read_bytes(fb_addr, fb_bytes);

    std::uint64_t hash = 14695981039346656037ull;
    for (const std::uint8_t b : fb_bytes) {
        hash ^= static_cast<std::uint64_t>(b);
        hash *= 1099511628211ull;
    }

    const std::size_t pixel_count = fb_bytes.size() / 4u;
    std::size_t non_black = 0u;
    for (std::size_t i = 0u; i < pixel_count; ++i) {
        const std::uint32_t pixel = vitarecomp::read_le32(fb_bytes.data() + i * 4u);
        if ((pixel & 0x00FFFFFFu) != 0u) {
            ++non_black;
        }
    }

    std::cout << "[FB CHECK] size=" << fb_size
              << " non_black=" << non_black << "/" << pixel_count
              << " hash=" << hex64(hash) << "\n";

    std::uint32_t width = kWidth;
    std::uint32_t height = static_cast<std::uint32_t>(pixel_count / width);
    if (height == 0u && pixel_count > 0u) {
        width = static_cast<std::uint32_t>(pixel_count);
        height = 1u;
    } else if (height > kHeight) {
        height = kHeight;
    }
    (void)write_bmp24(path, fb_bytes, width, height);
}

struct WatchdogGuard {
    std::atomic<bool> done{false};
    std::thread worker;

    WatchdogGuard() = default;
    ~WatchdogGuard() { join(); }

    void join() {
        done.store(true, std::memory_order_release);
        if (worker.joinable()) {
            worker.join();
        }
    }

    WatchdogGuard(const WatchdogGuard &) = delete;
    WatchdogGuard &operator=(const WatchdogGuard &) = delete;
};

} // namespace

int main(int argc, char **argv) {
    RunnerOptions opts;
    const auto report = [&](const char *message) {
#ifdef _WIN32
        if (opts.portable && !opts.headless && !opts.check_game)
            MessageBoxA(nullptr, message, "Diabolik Port", MB_OK | MB_ICONERROR);
#endif
    };
    try {
        if (!parse_options(argc, argv, opts)) {
            return 1;
        }

        vitahle::HleConfig cfg;
        cfg.title_id = "PCSG00272"; // Diabolik Lovers: Limited V Edition
        const std::filesystem::path default_gamefile = std::filesystem::current_path() / "gamefile" / "app" / "PCSG00272";
        cfg.app_root = std::filesystem::is_directory(default_gamefile)
                           ? default_gamefile
                           : (std::filesystem::current_path() / "data" / "limited_v" / "app0");
        cfg.patch_root = std::filesystem::current_path() / "data" / "limited_v" / "patch";
        cfg.savedata_root = std::filesystem::current_path() / "data" / "limited_v" / "savedata0";
        if (opts.headless) {
            cfg.headless = true;
            const char *save_root = std::getenv("DIABOLIK_HEADLESS_SAVE_ROOT");
            if (save_root && *save_root) cfg.savedata_root = save_root;
        }

        auto eboot_path = opts.eboot_path.value_or(cfg.app_root / "eboot.bin");
#ifdef _WIN32
        if (opts.portable) {
            std::filesystem::path settings;
            if (!opts.check_game) {
                cfg.savedata_root = windows_player::profile(opts.headless);
                settings = (opts.headless ? cfg.savedata_root : cfg.savedata_root.parent_path()) / "game-path.txt";
            }
            cfg.app_root = windows_player::select_game(opts.eboot_path.value_or(std::filesystem::path{}),
                                                      settings, !opts.headless && !opts.check_game);
            if (cfg.app_root.empty()) return 0;
            if (opts.check_game) {
                std::cout << "Compatible PCSG00272 executable and four CPK headers found.\n";
                return 0;
            }
            eboot_path = cfg.app_root / "eboot.bin";
            cfg.patch_root.clear();
            std::filesystem::create_directories(cfg.savedata_root);
            if (!std::getenv("DIABOLIK_FAST")) _putenv_s("DIABOLIK_FAST", "1");
            if (!std::getenv("DIABOLIK_GPU_GXM")) _putenv_s("DIABOLIK_GPU_GXM", "1");
        }
#endif

        vitarecomp::Runtime runtime;
        const std::filesystem::path nids_path = std::filesystem::current_path() / "configs" / "vita_nids.csv";
        if (!opts.portable && std::filesystem::is_regular_file(nids_path)) {
            runtime.nids().load_csv(nids_path);
        }
        const auto threads = vitahle::register_all_hle_modules(runtime, cfg);

#if defined(DIABOLIK_HAS_GENERATED_CODE)
        vitarecomp_register_all(runtime);
#endif

#if defined(DIABOLIK_HAS_GENERATED_CODE)
        // Bring-up stubs for unmapped addresses inside sub_81087944's range.
        // sub_810880B6 returns via bx lr to 0x81087967, which falls mid-function
        // in sub_81087944 (not a registered entry point). Jump directly to
        // sub_810879E4, skipping the init-array iterator functions (sub_8108797C,
        // sub_81087998) whose function-pointer tables reference unregistered code.
        // Set lr to the guest return sentinel so sub_810879E4's epilogue (bx lr)
        // stops cleanly instead of looping back to 0x81087967.
        runtime.register_function(0x81087967u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
            ctx.gpr[0] = 0u;
            ctx.gpr[15] = 0x810879E5u; // jump to sub_810879E4
            ctx.set_lr(0xFFFFFFFEu); // guest return sentinel: clean stop
        }, "gap_stub_fast");
#endif

        struct MovieClock {
            std::chrono::steady_clock::time_point start;
            std::uint32_t last_frame = 0, rate_num = 1, rate_den = 1;
        };
        static std::unordered_map<std::uint32_t, MovieClock> clocks;
        // The silent wrapper drops frames older than its monotonic clock.
        // Give the presenter the whole current frame interval. Its readiness
        // check may otherwise reject a timestamp just beyond the rounded frame
        // start, only for the queue to discard it on the next tick.
        runtime.register_function(0x8115F071u, [](auto &rt, auto &ctx) {
            const auto movie = ctx.gpr[0];
            const auto num = ctx.gpr[1], den = ctx.gpr[2];
#if defined(DIABOLIK_HAS_GENERATED_CODE)
            call_guest_original(rt, ctx, 0x8115F071u, &vitarecomp::generated::sub_8115F070);
#else
            call_guest_original(rt, ctx, 0x8115F071u, nullptr);
#endif
            if (rt.stopped()) return;
            auto &mem = rt.memory();
            const auto wrapper = mem.read32(movie + 4);
            const auto it = clocks.find(wrapper);
            if (it == clocks.end()) return;
            const auto &clock = it->second;
            const auto ticks = (std::uint64_t{clock.last_frame} + 1u) * clock.rate_den;
            const auto scale = clock.rate_num;
            const auto oldnum = mem.read64(num), oldden = mem.read64(den);
            if (!oldden || double(oldnum) / oldden < double(ticks) / scale) {
                mem.write64(num, ticks);
                mem.write64(den, scale);
            }
        }, "limited_v_frame_time");
        runtime.register_function(0x81164357u, [](auto &rt, auto &ctx) {
            const auto wrapper = ctx.gpr[0];
            auto &mem = rt.memory();
            const auto state = mem.read32(wrapper + 4u);
            const auto source = mem.read32(wrapper + 3672u);
            const auto codec = source && mem.is_mapped(source, 4u) ? mem.read32(source) : 0u;
            if (state != 4u && state != 5u) {
                if (const auto clock = clocks.find(wrapper); clock != clocks.end()) {
                    if (mem.read32(wrapper + 3736u) == clock->second.last_frame)
                        mem.write32(wrapper + 3736u, 0);
                    clocks.erase(clock);
                }
            } else if (codec && mem.is_mapped(codec, 88u) && mem.read32(codec + 84u) != 0u &&
                       mem.read32(wrapper + 1912u) == 0u) {
                // The silent player has no audio clock. Base its minimum
                // presentation position on elapsed time since its first frame.
                const auto fps_num = mem.read32(codec + 36u), fps_den = mem.read32(codec + 40u);
                const auto now = std::chrono::steady_clock::now();
                if (fps_den && fps_num >= fps_den && fps_num / fps_den <= 120u) {
                    const auto [it, inserted] = clocks.try_emplace(wrapper, MovieClock{now});
                    auto &clock = it->second;
                    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - clock.start).count();
                    const auto host_frame = static_cast<std::uint32_t>(static_cast<std::uint64_t>(elapsed) *
                        fps_num / (std::uint64_t{fps_den} * 1000000u));
                    clock.last_frame = std::max(mem.read32(wrapper + 3736u), host_frame);
                    clock.rate_num = fps_num;
                    clock.rate_den = fps_den;
                    mem.write32(wrapper + 3736u, clock.last_frame);
                    // Reevaluate the presentation queue as the silent clock advances.
                    // The guest otherwise leaves its initial synchronization latch set.
                    mem.write32(wrapper + 3748u, 0u);
                    mem.write32(wrapper + 3752u, 0u);
                    if (inserted && std::getenv("DIABOLIK_MOVIE_TRACE"))
                        std::cerr << "[MOVIE CLOCK] " << vitarecomp::hex32(wrapper)
                                  << " rate=" << fps_num << '/' << fps_den << '\n';
                }
            }
#if defined(DIABOLIK_HAS_GENERATED_CODE)
            call_guest_original(rt, ctx, 0x81164357u, &vitarecomp::generated::sub_81164356);
#else
            call_guest_original(rt, ctx, 0x81164357u, nullptr);
#endif
        }, "limited_v_movie_clock");
        runtime.register_function(0x811968DDu, [](auto &rt, auto &ctx) {
            auto &mem = rt.memory();
            const auto source = ctx.gpr[0];
            const auto wrapper = ctx.gpr[5];
            if (ctx.lr() == 0x811653BFu && mem.read32(wrapper + 3720u) == 0u &&
                mem.read32(wrapper + 1912u) == 0u && mem.read32(wrapper + 4u) == 5u) {
                const auto routes = mem.read32(source + 16u);
                const auto route_count = mem.read32(source + 8u);
                for (std::uint32_t i = 0; i < route_count; ++i) {
                    const auto route = routes + 12u * i;
                    const auto queue = mem.read32(route);
                    if (!queue || mem.read32(route + 4u) != 0x40534641u) continue; // @SFA
                    // Return unplayed audio via the demuxer's unused-stream path.
                    auto call = ctx;
                    call.set_sp(ctx.sp() - 8u);
                    const auto descriptor = call.sp();
                    for (unsigned packet = 0; packet < 64 && !rt.stopped(); ++packet) {
                        call.set_lr(0xFFFFFFFEu);
                        call.gpr[0] = queue;
                        call.gpr[1] = 1u;
                        call.gpr[2] = UINT32_MAX;
                        call.gpr[3] = descriptor;
#if defined(DIABOLIK_HAS_GENERATED_CODE)
                        call_guest_original(rt, call, 0x8119502Bu, &vitarecomp::generated::sub_8119502A);
#else
                        call_guest_original(rt, call, 0x8119502Bu, nullptr);
#endif
                        if (!mem.read32(descriptor + 4u) || rt.stopped()) break;
                        call.set_lr(0xFFFFFFFEu);
                        call.gpr[0] = queue;
                        call.gpr[1] = 0u;
                        call.gpr[2] = descriptor;
#if defined(DIABOLIK_HAS_GENERATED_CODE)
                        call_guest_original(rt, call, 0x8119503Fu, &vitarecomp::generated::sub_8119503E);
#else
                        call_guest_original(rt, call, 0x8119503Fu, nullptr);
#endif
                    }
                }
            }
            if (!rt.stopped()) {
#if defined(DIABOLIK_HAS_GENERATED_CODE)
                call_guest_original(rt, ctx, 0x811968DDu, &vitarecomp::generated::sub_811968DC);
#else
                call_guest_original(rt, ctx, 0x811968DDu, nullptr);
#endif
            }
        }, "limited_v_movie_demux");
        runtime.register_function(0x81162F29u, [](auto &rt, auto &ctx) {
            const auto wrapper = ctx.gpr[1];
            if (ctx.lr() == 0x81165919u) {
                auto &mem = rt.memory();
                const auto source = mem.read32(wrapper + 3580u);
                // The caller waits for video to finish before checking the auxiliary tracks.
                // Silent playback has no audio output to wait for once the demuxer is drained.
                if (source && mem.read8(source + 5u) == 3u && mem.read32(wrapper + 1912u) == 0u &&
                    mem.read32(wrapper + 3720u) == 0u) {
                    ctx.gpr[0] = 1u;
                    ctx.branch_exchange(ctx.lr());
                    return;
                }
            }
#if defined(DIABOLIK_HAS_GENERATED_CODE)
            call_guest_original(rt, ctx, 0x81162F29u, &vitarecomp::generated::sub_81162F28);
#else
            call_guest_original(rt, ctx, 0x81162F29u, nullptr);
#endif
        }, "limited_v_movie_audio_end");
#if !defined(DIABOLIK_HAS_GENERATED_CODE)
        // Host-only equivalents of the manual PCSG00272 fixes in generated units
        // (units 0064, 0119, 0037, 0038), without linking or modifying generated code.
        runtime.register_function(0x810C1739u, [](auto &rt, auto &ctx) {
            const auto bytes = ctx.gpr[0];
            rt.dispatch_fallback(0x810C1739u, ctx);
            if (rt.stopped()) return;
            if (!ctx.gpr[0] && bytes && bytes <= 64u * 1024u * 1024u) {
                ctx.gpr[0] = 1024u;
                ctx.gpr[1] = bytes;
                rt.invoke_import("SceLibc", 0xA9363E6Bu, ctx);
            }
        }, "limited_v_resource_alloc_fallback");
        runtime.register_function(0x8115FAA3u, [](auto &rt, auto &ctx) {
            auto &mem = rt.memory();
            const auto movie = ctx.gpr[5];
            const auto wrapper = movie && mem.is_mapped(movie + 4u, 4u) ? mem.read32(movie + 4u) : 0u;
            if (wrapper && mem.is_mapped(wrapper, 3724u) &&
                mem.read32(wrapper + 4u) == 6u &&
                mem.read32(wrapper + 1912u) == 0u && mem.read32(wrapper + 3720u) == 0u) {
                ctx.branch_exchange(0x8115FAABu);
                return;
            }
            rt.dispatch_fallback(0x8115FAA3u, ctx);
        }, "limited_v_silent_movie_close");
#if defined(VITAHLE_HAS_SDL2)
        static thread_local bool refresh_typed_name_only = false;
        runtime.register_function(0x8107329Bu, [](auto &rt, auto &ctx) {
            auto edit = ctx;
            edit.gpr[0] = 0u;
            rt.invoke_import("LimitedNameEntry", 0x8107329Au, edit);
            if (rt.stopped()) return;
            if (edit.gpr[0] == 1u) {
                refresh_typed_name_only = true;
                rt.dispatch_fallback(0x81074A19u, edit);
                refresh_typed_name_only = false;
                if (rt.stopped()) return;
            }
            rt.dispatch_fallback(0x8107329Bu, ctx);
        }, "limited_v_name_entry_poll");
        runtime.register_function(0x81074A29u, [](auto &rt, auto &ctx) {
            if (refresh_typed_name_only) {
                ctx.gpr[0] = 0u;
                ctx.branch_exchange(0x81074A95u);
                return;
            }
            rt.dispatch_fallback(0x81074A29u, ctx);
        }, "limited_v_name_entry_refresh");
        runtime.register_function(0x81074A87u, [](auto &rt, auto &ctx) {
            auto &mem = rt.memory();
            if (ctx.gpr[1] >= 2u && ctx.gpr[1] <= 6u) {
                const auto base = ctx.gpr[0], count = ctx.gpr[1];
                bool latin = true;
                for (unsigned i = 0; i < count; ++i) {
                    const auto ch = mem.read8(base + i);
                    latin &= (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
                }
                if (latin) {
                    for (unsigned i = count - 1; i > 0; --i) {
                        const auto ch = mem.read8(base + i - 1);
                        mem.write8(base + 2 * i - 2, 0x82);
                        mem.write8(base + 2 * i - 1, static_cast<std::uint8_t>(
                            ch >= 'a' ? 0x81 + ch - 'a' : 0x60 + ch - 'A'));
                    }
                    mem.write8(base + 2 * (count - 1), 0u);
                    ctx.gpr[0] = 0u;
                    ctx.branch_exchange(0x81074A95u);
                    return;
                }
            }
            rt.dispatch_fallback(0x81074A87u, ctx);
        }, "limited_v_name_entry_delete_ascii");
#endif
#endif
        if (std::getenv("DIABOLIK_MOVIE_TRACE") != nullptr) {
            runtime.register_function(0x8115EF67u, [](auto &rt, auto &ctx) {
                const auto caller = ctx.lr(), movie = ctx.gpr[0];
                call_guest_original(rt, ctx, 0x8115EF67u, DIABOLIK_AOT_FN(sub_8115EF66));
                if (rt.stopped()) return;
                auto &mem = rt.memory();
                const auto mode = mem.read32(movie + 1364u);
                const auto phase = mem.read32(movie + 1368u);
                const auto pending = mem.read32(movie + 1180u);
                static unsigned count = 0;
                if (++count <= 12 || ctx.gpr[0] || count % 900u == 0u)
                    std::cerr << "[CLOSE GATE] lr=" << vitarecomp::hex32(caller)
                              << " ret=" << ctx.gpr[0] << " mode=" << mode
                              << " phase=" << phase << " pending=" << pending << '\n';
            }, "trace_movie_close_gate");
            runtime.register_function(0x8116024Bu, [](auto &rt, auto &ctx) {
                auto &mem = rt.memory();
                const auto movie = ctx.gpr[0], wrapper = mem.read32(movie + 4u);
                const auto status = wrapper ? mem.read32(wrapper + 4u) : 0u;
                const auto callback = mem.read32(movie + 1828u), arg = mem.read32(movie + 1832u);
                const auto before = mem.read8(movie + 1860u);
                call_guest_original(rt, ctx, 0x8116024Bu, DIABOLIK_AOT_FN(sub_8116024A));
                if (!rt.stopped() && std::getenv("DIABOLIK_MOVIE_TRACE") && (status == 6u || status == 9u)) {
                    static unsigned calls = 0;
                    const auto after = mem.read8(movie + 1860u);
                    if (++calls <= 5 || before != after || calls % 900u == 0u) {
                        std::cerr << "[MOVIE CLOSE] wrapper=" << vitarecomp::hex32(wrapper)
                                  << " status=" << status << " state=" << unsigned(before) << "->" << unsigned(after)
                                  << " callback=" << vitarecomp::hex32(callback) << " arg=" << vitarecomp::hex32(arg);
                        for (const auto offset : {1080u, 1084u, 1680u}) {
                            const auto track = mem.read32(movie + offset);
                            if (!track) continue;
                            const auto table = mem.read32(track);
                            std::cerr << " track+" << offset << '=' << vitarecomp::hex32(track)
                                      << " query=" << vitarecomp::hex32(mem.read32(table + 28u))
                                      << " stop=" << vitarecomp::hex32(mem.read32(table + 24u));
                            if (offset == 1084u && mem.is_mapped(track, 328u)) {
                                const auto player = mem.read32(track + 324u);
                                if (player && mem.is_mapped(player, 41u))
                                    std::cerr << " player_state=" << mem.read32(player + 24u)
                                              << " play_requested=" << unsigned(mem.read8(player + 40u));
                            }
                        }
                        std::cerr << " ids=" << mem.read32(movie + 116u) << ',' << mem.read32(movie + 1688u)
                                  << " stop_started=" << mem.read32(movie + 1892u)
                                  << " close_requested=" << mem.read32(movie + 1896u)
                                  << " clock=" << mem.read32(wrapper + 3736u) << '\n';
                    }
                }
            }, "trace_movie_close");
            runtime.register_function(0x8104FD31u, [](auto &rt, auto &ctx) {
                std::cerr << "[TITLE INIT] caller=" << vitarecomp::hex32(ctx.lr()) << '\n';
                call_guest_original(rt, ctx, 0x8104FD31u, DIABOLIK_AOT_FN(sub_8104FD30));
            }, "trace_title_init");
            runtime.register_function(0x8105080Du, [](auto &rt, auto &ctx) {
                auto &mem = rt.memory();
                call_guest_original(rt, ctx, 0x8105080Du, DIABOLIK_AOT_FN(sub_8105080C));
                if (rt.stopped()) return;
                static unsigned last = 0xFFFFu;
                const auto mode = mem.read8(0x8140E8FEu);
                const auto step = mem.read8(0x8140E8FFu);
                const auto state = 256u * mode + step;
                if (state != last) {
                    last = state;
                    std::cerr << "[TITLE MODE] " << unsigned(mode) << " step=" << unsigned(step) << '\n';
                }
            }, "trace_title_mode");
            runtime.register_function(0x81033C0Bu, [](auto &rt, auto &ctx) {
                const auto caller = ctx.lr();
                call_guest_original(rt, ctx, 0x81033C0Bu, DIABOLIK_AOT_FN(sub_81033C0A));
                if (rt.stopped() || caller != 0x8105082Bu) return;
                static std::uint32_t last = UINT32_MAX;
                auto &mem = rt.memory();
                if (mem.read8(0x8140E8FFu) == 10u && last != ctx.gpr[0]) {
                    last = ctx.gpr[0];
                    std::cerr << "[TITLE GATE] busy=" << last << '\n';
                    if (last == 1u) {
                        const auto loader = mem.read32(0x811F2F68u);
                        for (const auto offset : {134216u, 2996u, 3064u, 3132u}) {
                            if (!loader || !mem.is_mapped(loader + offset, 4u)) continue;
                            const auto request = mem.read32(loader + offset);
                            if (!request || !mem.is_mapped(request, 248u)) continue;
                            std::cerr << "[TITLE RESOURCE] slot=" << offset
                                      << " request=" << vitarecomp::hex32(request)
                                      << " priority=" << mem.read32(request + 232u)
                                      << " owner=" << vitarecomp::hex32(mem.read32(request + 236u))
                                      << " alloc=" << vitarecomp::hex32(mem.read32(request + 240u)) << " free=" << vitarecomp::hex32(mem.read32(request + 244u)) << '\n';
                        }
                    }
                }
            }, "trace_title_gate");
            runtime.register_function(0x810500CBu, [](auto &rt, auto &ctx) {
                static unsigned calls = 0;
                auto &mem = rt.memory();
                const auto before = mem.read8(0x8140E8FFu);
                call_guest_original(rt, ctx, 0x810500CBu, DIABOLIK_AOT_FN(sub_810500CA));
                if (rt.stopped()) return;
                const auto after = mem.read8(0x8140E8FFu);
                if (++calls < 5 || before != after || calls % 600 == 0)
                    std::cerr << "[TITLE STEP] " << unsigned(before) << " -> " << unsigned(after) << '\n';
            }, "trace_title_update");
            runtime.register_function(0x811959CFu, [](auto &rt, auto &ctx) {
                const auto caller = ctx.lr(), queue = ctx.gpr[0];
                call_guest_original(rt, ctx, 0x811959CFu, DIABOLIK_AOT_FN(sub_811959CE));
                if (caller == 0x811967B9u || caller == 0x811967C5u) {
                    static std::unordered_map<std::uint64_t, unsigned> stats;
                    auto &n = stats[(std::uint64_t{queue} << 32u) | ctx.gpr[0]];
                    if (++n == 1u || (ctx.gpr[0] <= 2u && n % 800u == 0u))
                        std::cerr << "[ROUTE COUNT] " << vitarecomp::hex32(caller) << ' '
                                  << vitarecomp::hex32(queue) << " available=" << ctx.gpr[0] << '\n';
                }
            }, "trace_demux_queue_count");
            static std::uint32_t video_queue = 0;
            runtime.register_function(0x81195035u, [](auto &rt, auto &ctx) {
                const auto caller = ctx.lr(), queue = ctx.gpr[0], channel = ctx.gpr[1], in = ctx.gpr[2];
                call_guest_original(rt, ctx, 0x81195035u, DIABOLIK_AOT_FN(sub_81195034));
                if (video_queue && queue == video_queue && rt.memory().is_mapped(in, 8)) {
                    static unsigned pushes = 0;
                    if (++pushes <= 24)
                        std::cerr << "[VIDEO RETURN] lr=" << vitarecomp::hex32(caller) << " channel=" << channel
                                  << " ptr=" << vitarecomp::hex32(rt.memory().read32(in))
                                  << " size=" << rt.memory().read32(in + 4u) << '\n';
                }
            }, "trace_movie_feed_put");
            runtime.register_function(0x8119502Bu, [](auto &rt, auto &ctx) {
                const auto caller = ctx.lr(), out = ctx.gpr[3], queue = ctx.gpr[0];
                if (caller == 0x8116B2A1u) video_queue = queue;
                call_guest_original(rt, ctx, 0x8119502Bu, DIABOLIK_AOT_FN(sub_8119502A));
                if (caller == 0x811965EDu && rt.memory().is_mapped(out, 8)) {
                    auto &mem = rt.memory();
                    const auto packet = mem.read32(ctx.sp()), slot = mem.read32(out);
                    static std::unordered_map<std::uint64_t, unsigned> routes;
                    auto &n = routes[(std::uint64_t{queue} << 32u) | packet];
                    if (++n == 800u) {
                        std::cerr << "[DEMUX ROUTE] packet=" << vitarecomp::hex32(packet)
                                  << " q=" << vitarecomp::hex32(queue) << " slot=" << vitarecomp::hex32(slot)
                                  << " room=" << mem.read32(out + 4u) << '\n';
                    }
                }
                if ((caller == 0x811965BDu || caller == 0x81196687u) && rt.memory().is_mapped(out, 8)) {
                    static std::unordered_map<std::uint32_t, unsigned> counts;
                    const auto n = ++counts[caller];
                    const auto data = rt.memory().read32(out), bytes = rt.memory().read32(out + 4u);
                    if (n <= 4 || n % 300 == 0)
                        std::cerr << "[DEMUX INPUT] caller=" << vitarecomp::hex32(caller)
                                  << " q=" << vitarecomp::hex32(queue)
                                  << " data=" << vitarecomp::hex32(data) << " bytes=" << bytes
                                  << " tag=" << vitarecomp::hex32(data && rt.memory().is_mapped(data, 4) ? rt.memory().read32(data) : 0u) << '\n';
                }
                if ((caller == 0x81163F43u || caller == 0x811642D1u || caller == 0x8116B305u || caller == 0x8116B2A1u) && rt.memory().is_mapped(out, 8)) {
                    static unsigned calls = 0;
                    const auto ptr = rt.memory().read32(out);
                    if ((ptr && calls < 42) || ++calls % 250 == 0) {
                        const auto tag = ptr && rt.memory().is_mapped(ptr, 4) ? rt.memory().read32(ptr) : 0u;
                        std::cerr << "[MOVIE FEED] " << vitarecomp::hex32(caller)
                                  << " q=" << vitarecomp::hex32(queue)
                                  << " data=" << vitarecomp::hex32(rt.memory().read32(out))
                                  << " bytes=" << rt.memory().read32(out + 4u)
                                  << " tag=" << vitarecomp::hex32(tag) << '\n';
                        if (ptr) ++calls;
                    }
                }
            }, "trace_movie_feed");
            runtime.register_function(0x81165947u, [](auto &rt, auto &ctx) {
                const auto wrapper = ctx.gpr[0];
                auto &mem = rt.memory();
                const auto state = mem.read32(wrapper + 4u);
                const auto source = mem.read32(wrapper + 3672u);
                const auto codec = source && mem.is_mapped(source, 4u) ? mem.read32(source) : 0u;
                call_guest_original(rt, ctx, 0x81165947u, DIABOLIK_AOT_FN(sub_81165946));
                if (rt.stopped() || !std::getenv("DIABOLIK_MOVIE_TRACE")) return;
                const auto after = mem.read32(wrapper + 4u);
                static unsigned transitions = 0;
                if (state != after && transitions++ < 32u)
                    std::cerr << "[MOVIE STATE] " << vitarecomp::hex32(wrapper)
                              << " codec=" << vitarecomp::hex32(codec) << " audio=" << vitarecomp::hex32(mem.read32(wrapper + 3720u)) << ' ' << state << " -> " << after << '\n';
            }, "trace_movie_wrapper");
            runtime.register_function(0x81096A13u, [](auto &rt, auto &ctx) {
                if (ctx.lr() == 0x8104E69Fu && rt.memory().is_mapped(ctx.gpr[3]))
                    std::cerr << "[CLIP ENTRY] " << ctx.gpr[2] << ' ' << rt.memory().read_c_string(ctx.gpr[3], 96) << '\n';
                if (ctx.lr() == 0x8106702Du && rt.memory().is_mapped(ctx.gpr[3]))
                    std::cerr << "[SCRIPT] " << rt.memory().read_c_string(ctx.gpr[3], 96) << '\n';
                call_guest_original(rt, ctx, 0x81096A13u, DIABOLIK_AOT_FN(sub_81096A12));
            }, "trace_clip_entry");
            runtime.register_function(0x811651EDu, [](auto &rt, auto &ctx) {
                static unsigned calls = 0;
                const auto player = ctx.gpr[0], caller = ctx.lr(), command = ctx.gpr[1];
                call_guest_original(rt, ctx, 0x811651EDu, DIABOLIK_AOT_FN(sub_811651EC));
                if (player && rt.memory().is_mapped(player, 8) && rt.memory().read32(player + 4u) == 3u && calls++ < 18) {
                    std::cerr << "[CLIP START] " << vitarecomp::hex32(player)
                              << " caller=" << vitarecomp::hex32(caller)
                              << " command=" << command << '\n';
                }
            }, "trace_clip_start");
            runtime.register_function(0x8116548Bu, [](auto &rt, auto &ctx) {
                static unsigned calls = 0;
                const auto player = ctx.gpr[0];
                auto &mem = rt.memory();
                if (calls++ < 24 && mem.is_mapped(player, 3616)) {
                    std::cerr << "[CLIP OPEN] player=" << vitarecomp::hex32(player)
                              << " caller=" << vitarecomp::hex32(ctx.lr());
                    for (auto offset : {3572u, 3580u, 3584u, 3600u, 3612u})
                        std::cerr << ' ' << vitarecomp::hex32(mem.read32(player + offset));
                    std::cerr << '\n';
                }
                call_guest_original(rt, ctx, 0x8116548Bu, DIABOLIK_AOT_FN(sub_8116548A));
            }, "trace_clip_open");
            runtime.register_function(0x81167091u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t a0 = ctx.gpr[0];
                call_guest_original(rt, ctx, 0x81167091u, DIABOLIK_AOT_FN(sub_81167090));
                if (calls < 15) {
                    const auto st = rt.memory().is_mapped(a0 + 4u, 8u) ? rt.memory().read32(a0 + 4u) : 0u;
                    const auto clk = rt.memory().is_mapped(a0 + 3736u, 4u) ? rt.memory().read32(a0 + 3736u) : 0u;
                    const auto aud = rt.memory().is_mapped(a0 + 3720u, 4u) ? rt.memory().read32(a0 + 3720u) : 0u;
                    std::cerr << "[MV 7090 #" << calls << "] p=" << vitarecomp::hex32(a0)
                              << " st=" << st << " clk=" << clk << " aud=" << vitarecomp::hex32(aud)
                              << " ret=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
                }
                ++calls;
            }, "dbg_sub_81167090");
            runtime.register_function(0x811678D5u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t a0 = ctx.gpr[0], a1 = ctx.gpr[1], a2 = ctx.gpr[2];
                call_guest_original(rt, ctx, 0x811678D5u, DIABOLIK_AOT_FN(sub_811678D4));
                if (calls < 20) {
                    std::cerr << "[MV 78D4 #" << calls << "] p=" << vitarecomp::hex32(a0)
                              << " clk=" << a1 << " a2=" << a2 << "\n";
                }
                ++calls;
            }, "dbg_sub_811678D4");
            runtime.register_function(0x811684C1u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t a0 = ctx.gpr[0], a1 = ctx.gpr[1];
                call_guest_original(rt, ctx, 0x811684C1u, DIABOLIK_AOT_FN(sub_811684C0));
                if (calls < 15) {
                    const auto pts = (ctx.gpr[0] != 0u && rt.memory().is_mapped(a1 + 4u, 4u)) ? rt.memory().read32(a1 + 4u) : 0u;
                    std::cerr << "[MV 84C0 #" << calls << "] a0=" << vitarecomp::hex32(a0)
                              << " ret=" << vitarecomp::hex32(ctx.gpr[0]) << " pts=" << pts << "\n";
                }
                ++calls;
            }, "dbg_sub_811684C0");
            runtime.register_function(0x8115F189u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t a0 = ctx.gpr[0];
                call_guest_original(rt, ctx, 0x8115F189u, DIABOLIK_AOT_FN(sub_8115F188));
                if (calls < 15) {
                    const auto p = rt.memory().is_mapped(a0 + 4u, 4u) ? rt.memory().read32(a0 + 4u) : 0u;
                    const auto f1912 = (p != 0u && rt.memory().is_mapped(p + 1912u, 4u)) ? rt.memory().read32(p + 1912u) : 0u;
                    const auto f1708 = rt.memory().is_mapped(a0 + 1708u, 4u) ? rt.memory().read32(a0 + 1708u) : 0u;
                    const auto f1712 = rt.memory().is_mapped(a0 + 1712u, 4u) ? rt.memory().read32(a0 + 1712u) : 0u;
                    std::cerr << "[MV F188 #" << calls << "] obj=" << vitarecomp::hex32(a0)
                              << " p=" << vitarecomp::hex32(p) << " f1912=" << f1912
                              << " f1708=" << f1708 << " f1712=" << f1712 << "\n";
                }
                ++calls;
            }, "dbg_sub_8115F188");
            runtime.register_function(0x8116B4D9u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t obj = ctx.gpr[0], caller = ctx.lr();
                call_guest_original(rt, ctx, 0x8116B4D9u, DIABOLIK_AOT_FN(sub_8116B4D8));
                if (calls < 25 || (calls % 60) == 0) {
                    const auto state = rt.memory().is_mapped(obj + 12u, 4u) ? rt.memory().read32(obj + 12u) : 0xDEADu;
                    const auto tot = rt.memory().is_mapped(obj + 72u, 4u) ? rt.memory().read32(obj + 72u) : 0u;
                    const auto sub = rt.memory().is_mapped(obj + 76u, 4u) ? rt.memory().read32(obj + 76u) : 0u;
                    const auto pres = rt.memory().is_mapped(obj + 80u, 4u) ? rt.memory().read32(obj + 80u) : 0u;
                    const auto dec = rt.memory().is_mapped(obj + 84u, 4u) ? rt.memory().read32(obj + 84u) : 0u;
                    std::cerr << "[MV B4D8 #" << calls << "] obj=" << vitarecomp::hex32(obj)
                              << " caller=" << vitarecomp::hex32(caller) << " state=" << state << " tot=" << tot << " sub=" << sub
                              << " eof=" << rt.memory().read32(obj + 20u) << " packet=" << rt.memory().read32(obj + 104u)
                              << " pres=" << pres << " dec=" << dec << " ret=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
                }
                ++calls;
            }, "dbg_sub_8116B4D8");
            runtime.register_function(0x8116B86Bu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t obj = ctx.gpr[0];
                call_guest_original(rt, ctx, 0x8116B86Bu, DIABOLIK_AOT_FN(sub_8116B86A));
                if (calls < 25 || (calls % 60) == 0) {
                    const auto state = rt.memory().is_mapped(obj + 12u, 4u) ? rt.memory().read32(obj + 12u) : 0xDEADu;
                    const auto pres = rt.memory().is_mapped(obj + 80u, 4u) ? rt.memory().read32(obj + 80u) : 0u;
                    const auto dec = rt.memory().is_mapped(obj + 84u, 4u) ? rt.memory().read32(obj + 84u) : 0u;
                    const auto d50c = rt.memory().is_mapped(0x811FD50Cu, 4u) ? rt.memory().read32(0x811FD50Cu) : 0u;
                    std::cerr << "[MV B86A #" << calls << "] obj=" << vitarecomp::hex32(obj)
                              << " state=" << state << " eof=" << rt.memory().read32(obj + 20u) << " packet=" << rt.memory().read32(obj + 104u)
                              << " pres=" << pres << " dec=" << dec
                              << " d50c=" << d50c << " ret=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
                }
                ++calls;
            }, "dbg_sub_8116B86A");
            runtime.register_function(0x8116B78Bu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t r0 = ctx.gpr[0], r1 = ctx.gpr[1], r2 = ctx.gpr[2];
                call_guest_original(rt, ctx, 0x8116B78Bu, DIABOLIK_AOT_FN(sub_8116B78A));
                if (calls < 15) {
                    std::cerr << "[MV B78A #" << calls << "] r0=" << vitarecomp::hex32(r0)
                              << " r1=" << vitarecomp::hex32(r1) << " r2=" << vitarecomp::hex32(r2)
                              << " ret=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
                }
                ++calls;
            }, "dbg_sub_8116B78A");
            runtime.register_function(0x8116B621u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t lr = ctx.lr();
                const std::uint32_t a0 = ctx.gpr[0], a1 = ctx.gpr[1];
                call_guest_original(rt, ctx, 0x8116B621u, DIABOLIK_AOT_FN(sub_8116B620));
                if (calls < 25) {
                    const auto f168 = rt.memory().is_mapped(a0 + 168u, 4u) ? rt.memory().read32(a0 + 168u) : 0u;
                    const auto f176 = rt.memory().is_mapped(a0 + 176u, 4u) ? rt.memory().read32(a0 + 176u) : 0u;
                    const auto f196 = rt.memory().is_mapped(a0 + 196u, 4u) ? rt.memory().read32(a0 + 196u) : 0u;
                    const auto r48 = rt.memory().is_mapped(a1 + 48u, 4u) ? rt.memory().read32(a1 + 48u) : 0u;
                    const auto r136 = rt.memory().is_mapped(a1 + 136u, 4u) ? rt.memory().read32(a1 + 136u) : 0u;
                    std::cerr << "[MV B620 #" << calls << "] lr=" << vitarecomp::hex32(lr)
                              << " r0=" << vitarecomp::hex32(ctx.gpr[0]) << " r1=" << vitarecomp::hex32(ctx.gpr[1])
                              << " a1=" << vitarecomp::hex32(a1) << " f168=" << vitarecomp::hex32(f168)
                              << " f176=" << vitarecomp::hex32(f176) << " f196=" << vitarecomp::hex32(f196)
                              << " a1+48=" << r48 << " a1+136=" << r136 << "\n";
                }
                ++calls;
            }, "dbg_sub_8116B620");
            runtime.register_function(0x8116B6B3u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                static int calls = 0;
                const std::uint32_t lr = ctx.lr(), a0 = ctx.gpr[0], a1 = ctx.gpr[1], a2 = ctx.gpr[2];
                call_guest_original(rt, ctx, 0x8116B6B3u, DIABOLIK_AOT_FN(sub_8116B6B2));
                if (calls < 20) {
                    std::cerr << "[MV B6B2 #" << calls << "] lr=" << vitarecomp::hex32(lr)
                              << " a0=" << vitarecomp::hex32(a0) << " a1=" << vitarecomp::hex32(a1)
                              << " a2=" << vitarecomp::hex32(a2) << " ret=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
                }
                ++calls;
            }, "dbg_sub_8116B6B2");
            runtime.register_function(0x8116BAFDu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                std::cerr << "[MV BAFC] enter arg0=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
                call_guest_original(rt, ctx, 0x8116BAFDu, DIABOLIK_AOT_FN(sub_8116BAFC));
                std::cerr << "[MV BAFC] exit ret=" << vitarecomp::hex32(ctx.gpr[0]) << "\n";
            }, "dbg_sub_8116BAFC");
        }
        if (!std::filesystem::is_regular_file(eboot_path)) {
            std::cerr << "Limited V runner ready. Provide decrypted ELF/FSELF at: " << eboot_path.string() << "\n";
            return 0;
        }

        const auto elf = vitarecomp::VitaElfImage::from_file(eboot_path);
        elf.load_into(runtime.memory());
        (void)elf.apply_relocations(runtime.memory());
        (void)runtime.bind_hle_variables(elf);
#if !defined(DIABOLIK_HAS_GENERATED_CODE)
        vitarecomp::ArmInterpreter interpreter;
        interpreter.register_import_stubs(elf, runtime.memory());
        runtime.set_fallback_interpreter(&interpreter, 0u);
#endif
        // The guest calls this audio import through a function pointer,
        // bypassing the generated direct import calls.
        if (const auto module = elf.find_module_info(runtime.memory())) {
            for (const auto &entry : elf.scan_imports(runtime.memory(), *module)) {
                if (entry.library != "SceAudio" || entry.nid != 0x12FB1767u) continue;
                runtime.register_function(entry.stub_address, [](auto &rt, auto &ctx) {
                    rt.invoke_import("SceAudio", 0x12FB1767u, ctx);
                    ctx.branch_exchange(ctx.lr());
                }, "sceAudioOutGetAdopt");
            }
        }

        const std::int32_t stack_uid = runtime.memory().alloc_memblock(
            "main_stack", vitarecomp::MemBlockType::UserRw, 1024u * 1024u);
        const auto *stack_blk = runtime.memory().find_memblock(stack_uid);

        const std::int32_t tls_uid = runtime.memory().alloc_memblock(
            "main_tls", vitarecomp::MemBlockType::UserRw, 64u * 1024u);
        const auto *tls_blk = runtime.memory().find_memblock(tls_uid);

        // Map NULL page as writable to absorb null-pointer writes (common HLE technique)
        runtime.memory().map_fixed(0x00000000u, 4096u, "null_page", vitarecomp::MemBlockType::UserRw, true, false);

#ifdef VITAHLE_HAS_SDL2
        // Allocate framebuffer (960x544 RGBA8888 = 960*544*4 = 2,090,880 bytes)
        g_framebuffer_size = 960u * 544u * 4u;
        const std::int32_t fb_uid = runtime.memory().alloc_memblock(
            "framebuffer", vitarecomp::MemBlockType::UserRw, g_framebuffer_size);
        const auto *fb_blk = runtime.memory().find_memblock(fb_uid);
        g_framebuffer_addr = fb_blk->base;

        // Initialize SDL2 window with hardware-accelerated renderer
        if (SDL_Init(SDL_INIT_VIDEO) < 0) {
            std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
        } else {
            if (!opts.headless && SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
                std::cerr << "Gamepad support unavailable " << SDL_GetError() << "\n";
            const Uint32 window_flags = opts.headless ? SDL_WINDOW_HIDDEN : (SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
            g_window = SDL_CreateWindow("Diabolik Lovers: Limited V Edition",
                                        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                        960, 544, window_flags);
            if (g_window) {
                // Create hardware-accelerated renderer
                const Uint32 renderer_flags =
                    opts.headless ? SDL_RENDERER_ACCELERATED : (SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
#ifdef _WIN32
                const auto *native = std::getenv("DIABOLIK_NATIVE_PRESENT");
                const auto *gpu = std::getenv("DIABOLIK_GPU_GXM");
                if ((!native || *native != '0') && (!gpu || *gpu != '0'))
                    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
#endif
                g_renderer = SDL_CreateRenderer(g_window, -1, renderer_flags);
                if (!g_renderer) {
                    std::cerr << "SDL_CreateRenderer failed: " << SDL_GetError()
                              << " - falling back to software renderer\n";
                    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
                }

                // Create streaming texture for framebuffer (RGBA8888)
                g_framebuffer_texture = SDL_CreateTexture(g_renderer,
                                                          SDL_PIXELFORMAT_ABGR8888,
                                                          SDL_TEXTUREACCESS_STREAMING,
                                                          960, 544);
                if (!g_framebuffer_texture) {
                    std::cerr << "SDL_CreateTexture failed: " << SDL_GetError() << "\n";
                }

                runtime.set_framebuffer(g_framebuffer_addr, g_framebuffer_size);
                runtime.set_sdl_window(g_window);
                runtime.set_sdl_renderer(g_renderer);
                runtime.set_framebuffer_texture(g_framebuffer_texture);
                std::cout << "SDL2 window initialized with hardware renderer, framebuffer at "
                          << vitarecomp::hex32(g_framebuffer_addr) << "\n";
            } else {
                std::cerr << "SDL_CreateWindow failed: " << SDL_GetError() << "\n";
            }
        }
        if (!opts.headless && (!g_window || !g_renderer || !g_framebuffer_texture))
            throw std::runtime_error("Could not start the display. Check your graphics driver.");
#endif

        vitarecomp::ArmContext ctx;
        ctx.set_sp(stack_blk->base + stack_blk->size - 16u);
        ctx.tpidrurw = tls_blk->base;
        ctx.gpr[0] = 0u; // module_start(SceSize args, void *argp)
        ctx.gpr[1] = 0u;
        const std::uint32_t entry = elf.effective_entry(runtime.memory());

        std::cout << "Booting Diabolik Lovers: Limited V Edition @ " << vitarecomp::hex32(entry) << "\n";
        int exit_code = 0;
        WatchdogGuard watchdog;
        if (opts.exit_ms.has_value()) {
            const auto timeout = std::chrono::milliseconds(*opts.exit_ms);
            watchdog.worker = std::thread([&runtime, &watchdog, timeout]() {
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                constexpr auto kPollInterval = std::chrono::milliseconds(20);
                while (!watchdog.done.load(std::memory_order_acquire) && !runtime.stopped()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        runtime.stop("Requested exit timeout");
                        break;
                    }
                    const auto remaining = deadline - now;
                    std::this_thread::sleep_for(remaining < kPollInterval ? remaining : kPollInterval);
                }
            });
        }
        try {
            // The title's resource heap constructor is reached through a
            // startup table that is currently skipped by the module shim.
            auto heap_context = ctx;
            constexpr std::uint32_t resource_heap = 0x811F398Cu;
            constexpr std::uint32_t resource_heap_init = 0x810C1619u;
            vitarecomp::run_guest_context(runtime, resource_heap_init, heap_context, 4096u);
            if (runtime.stopped() || !runtime.memory().read32(resource_heap)) {
                throw vitarecomp::Error("Guest resource heap initialization failed");
            }
            vitahle::run_with_guest_threads(*threads, runtime, entry, ctx, 1000000u);
            watchdog.join();
            std::cout << "Stopped: " << runtime.stop_reason()
                      << " (pc=" << vitarecomp::hex32(ctx.encoded_pc())
                      << ", lr=" << vitarecomp::hex32(ctx.lr())
                      << ", r0=" << vitarecomp::hex32(ctx.gpr[0]) << ")\n";
        } catch (const std::exception &ex) {
            watchdog.join();
            std::cerr << "Exception: " << ex.what()
                      << " | last_fn=" << vitarecomp::hex32(runtime.last_dispatch_pc())
                      << " last_import=" << runtime.last_import()
                      << " lr=" << vitarecomp::hex32(ctx.lr())
                      << " sp=" << vitarecomp::hex32(ctx.sp()) << "\n";
            report(ex.what());
            exit_code = 1;
        }

        if (opts.dump_fb_path.has_value()) {
            dump_framebuffer(runtime, *opts.dump_fb_path);
        }

#ifdef VITAHLE_HAS_SDL2
        if (g_framebuffer_texture) SDL_DestroyTexture(g_framebuffer_texture);
        if (g_renderer) SDL_DestroyRenderer(g_renderer);
        if (g_window) SDL_DestroyWindow(g_window);
        SDL_Quit();
#endif
        return exit_code;
    } catch (const std::exception &ex) {
        std::cerr << "Fatal: " << ex.what() << "\n";
        report(ex.what());
        return 1;
    }
}
