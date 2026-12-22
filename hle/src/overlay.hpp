#pragma once

#include "save_slot.hpp"
#include <SDL2/SDL.h>
#include <vector>

namespace vitahle {

class Overlay {
    SDL_Renderer *renderer;
    SDL_Rect dst;
    Uint8 r{}, g{}, b{}, a{};
    std::vector<SDL_Rect> pixels;
    // Five columns per glyph, least significant bit at the top. Keep the overlay
    // independent of host fonts and draw only to the scaled presentation target.
    static constexpr std::uint8_t glyphs[][5] = {
        {62,81,73,69,62}, {0,66,127,64,0}, {98,81,73,73,70}, {34,65,73,73,54},
        {24,20,18,127,16}, {39,69,69,69,57}, {62,73,73,73,50}, {1,113,9,5,3},
        {54,73,73,73,54}, {38,73,73,73,62},
        {126,9,9,9,126}, {127,73,73,73,54}, {62,65,65,65,34}, {127,65,65,34,28},
        {127,73,73,73,65}, {127,9,9,9,1}, {62,65,73,73,122}, {127,8,8,8,127},
        {0,65,127,65,0}, {32,64,65,63,1}, {127,8,20,34,65}, {127,64,64,64,64},
        {127,2,12,2,127}, {127,4,8,16,127}, {62,65,65,65,62}, {127,9,9,9,6},
        {62,65,81,33,94}, {127,9,25,41,70}, {38,73,73,73,50}, {1,1,127,1,1},
        {63,64,64,64,63}, {31,32,64,32,31}, {127,32,24,32,127}, {99,20,8,20,99},
        {3,4,120,4,3}, {97,81,73,69,67}, {2,1,89,9,6}, {8,8,8,8,8},
        {0,0,95,0,0}, {0,96,96,0,0}, {0,64,32,0,0}, {0,0,3,0,0}
    };
    static_assert(std::size(glyphs) == slot_glyphs.size());

    // Mixed-case input needs an eighth pixel row for descenders.
    static constexpr std::uint8_t lower[][5] = {
        {32,84,84,84,120}, {127,72,68,68,56}, {56,68,68,68,32}, {56,68,68,72,127},
        {56,84,84,84,24}, {8,126,9,1,2}, {24,164,164,164,124}, {127,8,4,4,120},
        {0,68,125,64,0}, {64,128,132,125,0}, {127,16,40,68,0}, {0,65,127,64,0},
        {124,4,56,4,120}, {124,8,4,4,120}, {56,68,68,68,56}, {252,36,36,36,24},
        {24,36,36,36,252}, {124,8,4,4,8}, {72,84,84,84,32}, {4,63,68,64,32},
        {60,64,64,32,124}, {28,32,64,32,28}, {60,64,48,64,60}, {68,40,16,40,68},
        {28,160,160,160,124}, {68,100,84,76,68}
    };
    static_assert(std::size(lower) == 26);

public:
    Overlay(SDL_Renderer *target, const SDL_Rect &area) : renderer(target), dst(area) {
        SDL_GetRenderDrawColor(renderer, &r, &g, &b, &a);
    }
    ~Overlay() { SDL_SetRenderDrawColor(renderer, r, g, b, a); }
    SDL_Rect rect(int x, int y, int w, int h) {
        return SDL_Rect{dst.x + x * dst.w / 960, dst.y + y * dst.h / 544,
                        (x + w) * dst.w / 960 - x * dst.w / 960,
                        (y + h) * dst.h / 544 - y * dst.h / 544};
    }
    void box(int x, int y, int w, int h, unsigned rgb) {
        auto area = rect(x, y, w, h);
        SDL_SetRenderDrawColor(renderer, rgb >> 16, rgb >> 8, rgb, 255);
        SDL_RenderFillRect(renderer, &area);
    }
    void label(int x, int y, std::string_view value, int scale, unsigned rgb, bool mixed_case = false) {
        pixels.clear();
        for (char c : value) {
            const auto index = slot_glyphs.find(c);
            const bool small = mixed_case && c >= 'a' && c <= 'z';
            if (small || index != std::string_view::npos) {
                const auto &glyph = small ? lower[c - 'a'] : glyphs[index];
                for (int col = 0; col < 5; ++col)
                    for (int row = 0; row < (small ? 8 : 7); ++row)
                        if ((glyph[col] >> row) & 1)
                            pixels.push_back(rect(x + col * scale, y + row * scale, scale, scale));
            }
            x += 6 * scale;
        }
        SDL_SetRenderDrawColor(renderer, rgb >> 16, rgb >> 8, rgb, 255);
        SDL_RenderFillRects(renderer, pixels.data(), static_cast<int>(pixels.size()));
    }
};

} // namespace vitahle
