#pragma once

#include <algorithm>
#include <cmath>
#include <span>

namespace vitahle {

// Translated monologues can contain a complete line wider than the display.
// Work per row so shorter lines and selection positions keep their layout.
template<class Vertex>
bool fit_monologue_rows(std::span<Vertex> vertices) {
    if (vertices.empty() || vertices.size() % 6) return false;
    bool changed = false;
    while (!vertices.empty()) {
        const float x = vertices.front().x, y = vertices.front().y;
        std::size_t end = 6;
        while (end < vertices.size() && std::abs(vertices[end].y - y) < 0.05f) end += 6;
        auto row = vertices.first(end);
        vertices = vertices.subspan(end);
        const bool shadow = std::abs(x - 130.f) < 0.05f;
        const float start = shadow ? 34.f : 32.f;
        if ((!shadow && std::abs(x - 128.f) > 0.05f) || y < start - 0.05f || y > 446 ||
            std::abs(std::remainder(y - start, 34.f)) > 0.05f || end < 6 * 30) continue;
        float right = x;
        bool glyphs = true;
        for (std::size_t i = 0; i < end; i += 6) {
            const auto &a = row[i], &b = row[i+2];
            if (std::abs(a.x - right) > 0.1f || b.x <= a.x || b.x - a.x > 35 ||
                std::abs(b.y - a.y - 34.f) > 0.05f) {
                glyphs = false;
                break;
            }
            right = b.x;
        }
        if (!glyphs || right - x <= 830.f) continue;
        const float scale = 808.f / (right - x);
        for (auto &point : row) point.x = x + (point.x - x) * scale;
        changed = true;
    }
    return changed;
}

} // namespace vitahle
