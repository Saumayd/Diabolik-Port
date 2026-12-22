#pragma once

#include "overlay.hpp"
#include "name_input.hpp"
#include "playback_volume.hpp"
#include "vitahle/hle_runtime.hpp"

#include <string>

namespace vitahle {

// All input sources feed the existing guest bindings and save dialog.
class DesktopControls {
    SDL_GameController *controller = nullptr;
    SDL_JoystickID instance = -1;
    Uint64 notice_until = 0, sample_start = 0;
    unsigned frames = 0, fps = 0;
    bool stats = false, help = false;
    int axis_x = 0, axis_y = 0;
    std::uint32_t buttons = 0;

    static int direction(int value, int previous) {
        if (value > 16000) return 1;
        if (value < -16000) return -1;
        if (value > 9000 && previous == 1) return 1;
        if (value < -9000 && previous == -1) return -1;
        return 0;
    }
    void publish(KeyboardInput &keys) const {
        keys.pad_held = buttons | (axis_x < 0 ? 128u : axis_x > 0 ? 32u : 0u)
                                | (axis_y < 0 ? 16u : axis_y > 0 ? 64u : 0u);
    }
    void connect(int index) {
        if (controller || !SDL_IsGameController(index)) return;
        controller = SDL_GameControllerOpen(index);
        if (controller)
            instance = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
    }

public:
    NameInput name_input;

    DesktopControls() = default;
    DesktopControls(const DesktopControls &) = delete;
    DesktopControls &operator=(const DesktopControls &) = delete;
    ~DesktopControls() {
        if (controller && SDL_WasInit(SDL_INIT_GAMECONTROLLER)) SDL_GameControllerClose(controller);
    }

    void reset(KeyboardInput &keys) {
        name_input.scene(keys, false);
        axis_x = axis_y = 0;
        buttons = keys.pad_held = 0;
        // Block keys still held when focus returns, including overlay shortcuts.
        keys.set_capture(help);
    }

    void submitted(Uint64 now) {
        if (!stats) return;
        if (!sample_start) sample_start = now;
        ++frames;
        const auto ms = now - sample_start;
        if (ms >= 1000) {
            fps = static_cast<unsigned>((1000ull * frames + ms / 2) / ms);
            frames = 0;
            sample_start = now;
        }
    }

    bool key(KeyboardInput &keys, int code, bool repeat, Uint64 now) {
        if (!help && name_input.key(keys, code, repeat, now)) return true;
        if (repeat && code != SDL_SCANCODE_F9 && code != SDL_SCANCODE_F10) return false;
        if (code == SDL_SCANCODE_F1 || (help && code == SDL_SCANCODE_ESCAPE)) {
            help = !help;
            keys.set_capture(help);
        } else if (code == SDL_SCANCODE_F3) {
            stats = !stats;
            frames = fps = 0;
            sample_start = now;
        } else if (code == SDL_SCANCODE_F8 || code == SDL_SCANCODE_F9 || code == SDL_SCANCODE_F10) {
            if (code == SDL_SCANCODE_F8) playback_volume.toggle_mute();
            else playback_volume.adjust(code == SDL_SCANCODE_F9 ? -5 : 5);
            notice_until = now + 1500;
        } else {
            keys.press(code);
            return false;
        }
        return true;
    }

    void pad_button(KeyboardInput &keys, Uint8 button, bool down) {
        struct Binding { Uint8 button; int key; std::uint32_t mask; };
        constexpr Binding map[]{
            {SDL_CONTROLLER_BUTTON_A, SDL_SCANCODE_C, 0x2000},
            {SDL_CONTROLLER_BUTTON_B, SDL_SCANCODE_V, 0x4000},
            {SDL_CONTROLLER_BUTTON_X, SDL_SCANCODE_X, 0x1000},
            {SDL_CONTROLLER_BUTTON_Y, SDL_SCANCODE_Z, 0x8000},
            {SDL_CONTROLLER_BUTTON_BACK, SDL_SCANCODE_BACKSPACE, 1},
            {SDL_CONTROLLER_BUTTON_START, SDL_SCANCODE_SPACE, 8},
            {SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_SCANCODE_UP, 16},
            {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, SDL_SCANCODE_RIGHT, 32},
            {SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_SCANCODE_DOWN, 64},
            {SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_SCANCODE_LEFT, 128},
            {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_SCANCODE_Q, 256},
            {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_SCANCODE_E, 512}
        };
        for (auto b : map) if (b.button == button) {
            if (down && !(buttons & b.mask)) keys.press(b.key);
            if (down) buttons |= b.mask;
            else buttons &= ~b.mask;
            publish(keys);
            break;
        }
    }

    void axis(KeyboardInput &keys, Uint8 id, int value) {
        if (id != SDL_CONTROLLER_AXIS_LEFTX && id != SDL_CONTROLLER_AXIS_LEFTY) return;
        const bool horizontal = id == SDL_CONTROLLER_AXIS_LEFTX;
        auto &dir = horizontal ? axis_x : axis_y;
        const int next = direction(value, dir);
        if (next == dir) return;
        dir = next;
        if (next) keys.press(horizontal ? (next > 0 ? SDL_SCANCODE_RIGHT : SDL_SCANCODE_LEFT)
                                        : (next > 0 ? SDL_SCANCODE_DOWN : SDL_SCANCODE_UP));
        publish(keys);
    }

    bool event(KeyboardInput &keys, SDL_Window *window, const SDL_Event &e) {
        if (e.type == SDL_CONTROLLERDEVICEADDED) connect(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && controller && e.cdevice.which == instance) {
            reset(keys);
            SDL_GameControllerClose(controller);
            controller = nullptr;
            instance = -1;
            for (int i=0; !controller && i<SDL_NumJoysticks(); ++i) connect(i);
        }
        if (!window || SDL_GetKeyboardFocus() != window) return false;
        return focused_event(keys, window, e);
    }

    bool focused_event(KeyboardInput &keys, SDL_Window *window, const SDL_Event &e) {
        const auto id = SDL_GetWindowID(window);
        if (e.type == SDL_TEXTINPUT && e.text.windowID == id) return name_input.text(e.text.text);
        if (e.type == SDL_KEYDOWN && e.key.windowID == id) {
            if (e.key.keysym.scancode != SDL_SCANCODE_F11)
                return key(keys, e.key.keysym.scancode, e.key.repeat, SDL_GetTicks64());
            if (e.key.repeat) return false;
            const bool full = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
            if (SDL_SetWindowFullscreen(window, full ? 0u : static_cast<Uint32>(SDL_WINDOW_FULLSCREEN_DESKTOP)) < 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Fullscreen change failed: %s", SDL_GetError());
                return false;
            }
            return true;
        }
        if (e.type == SDL_MOUSEBUTTONDOWN && e.button.windowID == id) {
            if (e.button.button == SDL_BUTTON_LEFT) keys.press(SDL_SCANCODE_C);
            if (e.button.button == SDL_BUTTON_RIGHT) keys.press(SDL_SCANCODE_V);
        }
        if (e.type == SDL_MOUSEWHEEL && e.wheel.windowID == id && e.wheel.y) {
            const bool up = (e.wheel.y > 0) != (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED);
            keys.press(up ? SDL_SCANCODE_UP : SDL_SCANCODE_DOWN);
        }
        if (controller && e.type == SDL_CONTROLLERAXISMOTION && e.caxis.which == instance)
            axis(keys, e.caxis.axis, e.caxis.value);
        if (controller && (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP)
            && e.cbutton.which == instance) pad_button(keys, e.cbutton.button, e.type == SDL_CONTROLLERBUTTONDOWN);
        return false;
    }

    bool needs_redraw(Uint64 now) {
        if (notice_until && now >= notice_until) { notice_until = 0; return true; }
        return false;
    }

    void draw(SDL_Renderer *renderer, const SDL_Rect &dst) const {
        name_input.draw(renderer, dst);
        if (!stats && !help && !notice_until) return;
        Overlay ui(renderer, dst);
        constexpr auto gold = 0xEDC38Eu, white = 0xFFF4E6u, ink = 0x211420u;
        if (help) {
            ui.box(124, 68, 712, 408, gold);
            ui.box(126, 70, 708, 404, ink);
            ui.label(160, 100, "CONTROLS", 4, gold);
            ui.label(620, 111, "F1  CLOSE HELP", 2, white);
            ui.box(160, 155, 640, 1, 0x835B53);
            int y = 181;
            auto line = [&](const char *action, const char *binding) {
                ui.label(160, y, action, 2, gold);
                ui.label(386, y, binding, 2, white);
                y += 32;
            };
            line("ADVANCE - YES", "C  ESC  LEFT CLICK  PAD A");
            line("BACK - NO", "V  ENTER  RIGHT CLICK  PAD B");
            line("NAVIGATE", "ARROWS  WHEEL  D-PAD  LEFT STICK");
            line("SYSTEM - START", "SPACE  PAD START");
            line("BACKLOG", "X  PAD X");
            line("GAME AUDIO", "F8 MUTE   F9 DOWN   F10 UP");
            line("DISPLAY", "F3 FPS    F11 FULLSCREEN");
            ui.box(160, 409, 640, 1, 0x835B53);
            ui.label(160, 432, "NAME   TAB TYPE   SPACE THEN LEFT C TO ACCEPT", 2, white);
        }
        if (stats) {
            ui.box(16, 16, 112, 34, ink);
            ui.label(28, 26, (fps ? std::to_string(fps) : "--") + " FPS", 2, gold);
        }
        if (notice_until) {
            ui.box(704, 16, 240, 34, ink);
            ui.label(720, 26, playback_volume.muted() ? "MUTED" :
                     "VOLUME  " + std::to_string(playback_volume.percent()) + " OF 100", 2, gold);
        }
    }
};

} // namespace vitahle
