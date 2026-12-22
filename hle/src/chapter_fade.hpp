#pragma once

#include <cstdint>

namespace vitahle {

// The guest keeps the underlying dialogue or choice mode in the low
// three bytes while the same overlay is open. Normalize only overlay IDs.
constexpr std::uint32_t menu_scene(std::uint32_t scene) {
    // The post-ending title retains the Special page marker in byte 2.
    if (scene == 0x00140005u) return 5;
    if ((scene >> 24) != 0 && (scene & 0xffffffu) == 0x101e06u)
        return (scene & 0xff000000u) | 0x0d1e06u;
    return scene;
}

// PCSG00272 can keep submitting the chapter blackout after dialogue resumes.
// Only track the final composite, never an offscreen render target.
struct ChapterFade {
    static constexpr std::uint32_t scene_address = 0x8140E8FE;
    static constexpr std::uint32_t chapter_select = 0x00090006;
    static constexpr std::uint32_t dialogue = 0x000D1E06;

    bool armed = false;
    bool matched = false;
    unsigned repeats = 0;
    std::uint32_t destination = 0;
    std::uint32_t scene = 0;

    void begin_composite(std::uint32_t target, std::uint32_t mode) {
        if (mode == chapter_select) {
            armed = true;
            repeats = 0;
        } else if (!matched && (scene == dialogue || repeats)) {
            // The overlay disappeared. Allow later fades even in the same scene.
            armed = false;
            repeats = 0;
        }
        matched = false;
        destination = target;
        scene = mode;
    }

    bool suppress_blackout(std::uint32_t target) {
        if (!armed || matched || target != destination) return false;
        matched = true;
        // Leave the first few dialogue frames untouched in case a normal
        // transition overlaps the script's first update.
        constexpr unsigned threshold = 4;
        if (repeats < threshold && scene == dialogue) ++repeats;
        return repeats == threshold;
    }
};

} // namespace vitahle
