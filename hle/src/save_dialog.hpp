#pragma once

#include "vitarecomp/runtime.hpp"
#include <string>
#include <vector>

struct SDL_Renderer;
struct SDL_Rect;

namespace vitahle {

// The guest owns the data transfer. The host owns selection and confirmation
// and must not retain pointers to the guest's stack between calls.
class SaveDialog {
public:
    bool active() const { return status != 0; }
    bool begin(vitarecomp::Runtime &rt, std::uint32_t param, bool continuing);
    bool result(vitarecomp::Runtime &rt, std::uint32_t out) const;
    void press(std::uint32_t buttons);
#ifdef VITAHLE_HAS_SDL2
    void draw(SDL_Renderer *renderer, const SDL_Rect &dst) const;
#endif
    std::uint32_t status{}, substatus{};

private:
    struct Slot {
        std::uint32_t id;
        bool occupied;
        std::string preview;
        std::string chapter;
    };
    std::vector<Slot> slots;
    std::size_t cursor{};
    std::uint32_t mode{}, type{}, message{}, userdata{}, button{};
    bool cancelled{};
};

} // namespace vitahle
