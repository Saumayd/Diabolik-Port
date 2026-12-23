#pragma once

#include "save_dialog.hpp"
#include "chapter_fade.hpp"
#include "vitahle/hle_runtime.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifdef VITAHLE_HAS_SDL2
#include <SDL2/SDL_scancode.h>
#endif

namespace vitahle {

// Strictly headless-only input/capture driver parsed from DIABOLIK_HEADLESS_INPUT.
// Format: comma-separated steps "<cond>:<wait_frames>:<action>".
// Conditions: any | mode=<hex> | scene=<hex> | dlg=<mode>.<msg> | !dlg
// Actions: C | V | UP | DOWN | LEFT | RIGHT | SPACE | X | Z | Q | E | BKSP | SNAP=<path> | EXIT
class HeadlessScript {
public:
    struct Step {
        enum class Cond { Any, Mode, Scene, Dialog, NoDialog };
        enum class Kind { Key, Snap, Exit };
        Cond cond = Cond::Any;
        std::uint32_t arg0 = 0;
        std::uint32_t arg1 = 0;
        unsigned wait_frames = 0;
        Kind kind = Kind::Key;
        int scancode = 0;
        std::string snap_path;
    };

    static std::optional<HeadlessScript> from_env(const char *spec = std::getenv("DIABOLIK_HEADLESS_INPUT")) {
        if (!spec || !*spec) return std::nullopt;
        HeadlessScript script;
        std::string_view rest(spec);
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            const auto item = rest.substr(0, comma);
            if (!item.empty()) {
                Step s;
                if (!parse_step(item, s)) return std::nullopt;
                script.steps_.push_back(std::move(s));
            }
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
        if (script.steps_.empty()) return std::nullopt;
        if (std::getenv("DIABOLIK_DIALOG_TRACE"))
            std::cerr << "[HEADLESS] parsed " << script.steps_.size() << " steps\n";
        return script;
    }

    std::size_t size() const noexcept { return steps_.size(); }
    bool done() const noexcept { return index_ >= steps_.size(); }

    bool tick(vitarecomp::Runtime &rt, KeyboardInput &keys, std::uint32_t scene,
              const std::function<void(const std::filesystem::path &)> &snap_cb = {}) {
        if (done()) return false;
        const auto &step = steps_[index_];
        if (!matches(rt, keys, scene, step)) {
            held_frames_ = 0;
            return false;
        }
        if (held_frames_ < step.wait_frames) {
            ++held_frames_;
            return false;
        }
        held_frames_ = 0;
        const std::size_t fired = index_++;
        if (std::getenv("DIABOLIK_DIALOG_TRACE")) {
            std::cerr << "[HEADLESS] step " << fired << '/' << steps_.size()
                      << " kind=" << static_cast<int>(step.kind)
                      << " cond=" << static_cast<int>(step.cond)
                      << " arg0=" << step.arg0 << " arg1=" << step.arg1
                      << " sc=" << step.scancode << '\n';
        }
        if (step.kind == Step::Kind::Key) {
            keys.press(step.scancode);
        } else if (step.kind == Step::Kind::Snap) {
            if (snap_cb) snap_cb(step.snap_path);
        } else if (step.kind == Step::Kind::Exit) {
            rt.stop("Headless script complete");
        }
        return true;
    }

    static bool write_bmp24(const std::filesystem::path &path,
                            std::span<const std::uint8_t> rgba,
                            std::uint32_t width,
                            std::uint32_t height) {
        if (width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4u) return false;
        if (path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        const std::uint32_t row_stride = (width * 3u + 3u) & ~3u;
        const std::uint32_t pixel_bytes = row_stride * height;
        const std::uint32_t file_size = 54u + pixel_bytes;
        auto w16 = [](std::uint8_t *p, std::uint16_t v) {
            p[0] = static_cast<std::uint8_t>(v & 0xFFu);
            p[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
        };
        auto w32 = [](std::uint8_t *p, std::uint32_t v) {
            p[0] = static_cast<std::uint8_t>(v & 0xFFu);
            p[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
            p[2] = static_cast<std::uint8_t>((v >> 16u) & 0xFFu);
            p[3] = static_cast<std::uint8_t>((v >> 24u) & 0xFFu);
        };
        std::array<std::uint8_t, 54> hdr{};
        hdr[0] = 'B';
        hdr[1] = 'M';
        w32(&hdr[2], file_size);
        w32(&hdr[10], 54u);
        w32(&hdr[14], 40u);
        w32(&hdr[18], width);
        w32(&hdr[22], height);
        w16(&hdr[26], 1u);
        w16(&hdr[28], 24u);
        w32(&hdr[34], pixel_bytes);
        out.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        std::vector<std::uint8_t> row(row_stride, 0u);
        for (std::uint32_t y = height; y > 0u; --y) {
            const std::size_t r = static_cast<std::size_t>(y - 1u);
            for (std::uint32_t x = 0u; x < width; ++x) {
                const std::size_t off = (r * width + x) * 4u;
                row[x * 3u + 0u] = rgba[off + 2u];
                row[x * 3u + 1u] = rgba[off + 1u];
                row[x * 3u + 2u] = rgba[off + 0u];
            }
            out.write(reinterpret_cast<const char *>(row.data()), static_cast<std::streamsize>(row.size()));
        }
        return static_cast<bool>(out);
    }

private:
    std::vector<Step> steps_;
    std::size_t index_ = 0;
    unsigned held_frames_ = 0;

    static bool parse_u32(std::string_view sv, int base, std::uint32_t &out) {
        if (sv.empty()) return false;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out, base);
        return ec == std::errc{} && ptr == sv.data() + sv.size();
    }

    static bool parse_step(std::string_view token, Step &s) {
        const auto c1 = token.find(':');
        if (c1 == std::string_view::npos) return false;
        const auto c2 = token.find(':', c1 + 1);
        if (c2 == std::string_view::npos) return false;
        const auto cond = token.substr(0, c1);
        const auto wait = token.substr(c1 + 1, c2 - (c1 + 1));
        const auto act = token.substr(c2 + 1);

        if (cond == "any") {
            s.cond = Step::Cond::Any;
        } else if (cond == "!dlg") {
            s.cond = Step::Cond::NoDialog;
        } else if (cond.starts_with("mode=")) {
            s.cond = Step::Cond::Mode;
            const auto hex = cond.substr(5);
            if (!parse_u32(hex, 16, s.arg0)) return false;
            s.arg1 = hex.size() <= 4 ? 0xFFFFu : 0xFFFFFFu;
        } else if (cond.starts_with("scene=")) {
            s.cond = Step::Cond::Scene;
            if (!parse_u32(cond.substr(6), 16, s.arg0)) return false;
        } else if (cond.starts_with("dlg=")) {
            s.cond = Step::Cond::Dialog;
            const auto spec = cond.substr(4);
            const auto dot = spec.find('.');
            if (dot == std::string_view::npos) return false;
            if (!parse_u32(spec.substr(0, dot), 10, s.arg0) ||
                !parse_u32(spec.substr(dot + 1), 10, s.arg1)) return false;
        } else {
            return false;
        }

        std::uint32_t wf = 0;
        if (!parse_u32(wait, 10, wf)) return false;
        s.wait_frames = wf;

        if (act == "EXIT") {
            s.kind = Step::Kind::Exit;
            return true;
        }
        if (act.starts_with("SNAP=")) {
            s.kind = Step::Kind::Snap;
            s.snap_path = std::string(act.substr(5));
            return !s.snap_path.empty();
        }
        s.kind = Step::Kind::Key;
#ifdef VITAHLE_HAS_SDL2
        if (act == "C") s.scancode = SDL_SCANCODE_C;
        else if (act == "V") s.scancode = SDL_SCANCODE_V;
        else if (act == "UP") s.scancode = SDL_SCANCODE_UP;
        else if (act == "DOWN") s.scancode = SDL_SCANCODE_DOWN;
        else if (act == "LEFT") s.scancode = SDL_SCANCODE_LEFT;
        else if (act == "RIGHT") s.scancode = SDL_SCANCODE_RIGHT;
        else if (act == "SPACE") s.scancode = SDL_SCANCODE_SPACE;
        else if (act == "X") s.scancode = SDL_SCANCODE_X;
        else if (act == "Z") s.scancode = SDL_SCANCODE_Z;
        else if (act == "Q") s.scancode = SDL_SCANCODE_Q;
        else if (act == "E") s.scancode = SDL_SCANCODE_E;
        else if (act == "BKSP") s.scancode = SDL_SCANCODE_BACKSPACE;
        else return false;
#else
        (void)act;
        s.scancode = 0;
#endif
        return true;
    }

    static bool matches(const vitarecomp::Runtime &rt, const KeyboardInput &keys,
                        std::uint32_t scene, const Step &step) {
        switch (step.cond) {
        case Step::Cond::Any:
            return true;
        case Step::Cond::NoDialog:
            return !keys.dialog || !keys.dialog->active();
        case Step::Cond::Dialog:
            return keys.dialog && keys.dialog->in_state(step.arg0, step.arg1);
        case Step::Cond::Scene:
            return scene == step.arg0;
        case Step::Cond::Mode: {
            if (!rt.memory().is_mapped(ChapterFade::scene_address, 4u)) return false;
            const auto raw = rt.memory().read32(ChapterFade::scene_address);
            return (raw & step.arg1) == step.arg0;
        }
        }
        return false;
    }
};

} // namespace vitahle
