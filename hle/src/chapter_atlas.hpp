#pragma once

#include <algorithm>
#include <cmath>
#include <span>

namespace vitahle {

// PCSG00272's chapter and status menus can submit collapsed source rectangles.
// The guest's one-texel inset then leaves both UV ranges reversed by one
// texel. These sprites are drawn at native size, so the destination supplies
// the missing extent. Leave solid samples and other atlas regions alone.
template<class Vertex>
bool restore_chapter_sprite(std::span<Vertex, 6> quad, float height = 872.f) {
    constexpr float width = 1024.f;
    float left = quad[0].x, top = quad[0].y, right = left, bottom = top;
    float u = quad[0].u * width, v = quad[0].v * height, umin = u, vmin = v;
    for (const auto &p : quad) {
        left = std::min(left, p.x);
        right = std::max(right, p.x);
        top = std::min(top, p.y);
        bottom = std::max(bottom, p.y);
        u = std::max(u, p.u * width);
        v = std::max(v, p.v * height);
        umin = std::min(umin, p.u * width);
        vmin = std::min(vmin, p.v * height);
    }
    // The three horizontal status bars intentionally stretch four source
    // columns. Repair only the collapsed vertical extent for these.
    const bool gauge = height == 464.f && std::abs(v - 96.f) < 0.05f &&
        (umin == 1002.f || umin == 1010.f || umin == 1018.f) && u - umin == 4.f;
    if ((!gauge && std::abs(u - umin - 1.f) > 0.05f) || std::abs(v - vmin - 1.f) > 0.05f) return false;
    u = std::round(u);
    v = std::round(v);
    const auto w = std::round(right - left), h = std::round(bottom - top);
    if (w < 2 || h < 2 || u < 0 || v < 0 || (!gauge && u + w > width) || v + h > height) return false;
    for (const auto &p : quad) {
        if (std::min(p.x - left, right - p.x) > 0.05f ||
            std::min(p.y - top, bottom - p.y) > 0.05f) return false;
    }
    for (auto &p : quad) {
        if (!gauge) p.u = (u + (p.x - left < 0.05f ? 0.f : w)) / width;
        p.v = (v + (p.y - top < 0.05f ? 0.f : h)) / height;
    }
    return true;
}

} // namespace vitahle
