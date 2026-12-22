#include "save_slot.hpp"
#include "save_dialog.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

namespace vitahle {
namespace {
constexpr unsigned list_mode = 2, system_mode = 4, progress_mode = 6;
constexpr unsigned save_type = 1, load_type = 2;
constexpr unsigned running = 1, finished = 2;
} // namespace

bool SaveDialog::begin(vitarecomp::Runtime &rt, std::uint32_t param, bool continuing) {
    if (continuing ? status != running || substatus != finished : active()) return false;
    const auto &mem = rt.memory();
    if (!param || !mem.is_mapped(param, 124) || rt.savedata_root().empty()) return false;
    // SceSaveDataDialogParam follows the SDK version and 76-byte common header.
    const auto next = mem.read32(param + 80);
    const auto operation = mem.read32(param + 84);
    if (next != list_mode && next != system_mode && next != progress_mode) return false;
    const auto data = mem.read32(param + 84 + next * 4);
    if (!data || !mem.is_mapped(data, 16)) return false;
    if (next == list_mode) {
        const auto base = mem.read32(data), count = mem.read32(data + 4);
        // After the completion message the guest passes an empty list to
        // redisplay the original slots. Their guest storage may be gone.
        const bool reuse = continuing && !base && !count && !slots.empty();
        if (!reuse && (!base || !count || count > 1024 || !mem.is_mapped(base, 16 * count))) return false;
        const auto requested = operation ? operation : type;
        if (requested != save_type && requested != load_type) return false;
        const auto focus = mem.read32(data + 8);
        const auto wanted = mem.read32(data + 12);
        const auto previous = continuing && !slots.empty() ? slots[cursor].id : UINT32_MAX;
        std::vector<Slot> entries;
        std::size_t selected = 0;
        const auto total = reuse ? slots.size() : count;
        for (unsigned i = 0; i < total; ++i) {
            const auto id = reuse ? slots[i].id : mem.read32(base + 16 * i);
            if (id == UINT32_MAX) continue;
            std::error_code ec;
            const auto path = slot_path(rt, id);
            const auto bytes = std::filesystem::file_size(path, ec);
            if (ec && ec != std::errc::no_such_file_or_directory) return false;
            if (!ec && bytes != slot_size) continue; // Never offer broken metadata as an empty slot.
            const bool occupied = !ec;
            if (requested == load_type && !occupied) continue;
            if (id == previous || (!continuing && focus == 6 && wanted == id)) selected = entries.size();
            Slot slot{id, occupied, "EMPTY", {}};
            if (occupied) {
                std::array<char, slot_size> bytes_on_disk{};
                std::ifstream in(path, std::ios::binary);
                if (!in.read(bytes_on_disk.data(), bytes_on_disk.size())) return false;
                const std::string_view metadata(bytes_on_disk.data(), bytes_on_disk.size());
                slot.chapter = slot_chapter(metadata.substr(68, 128));
                slot.preview = slot_preview(metadata.substr(196, 512));
            }
            entries.push_back(std::move(slot));
        }
        slots = std::move(entries);
        cursor = selected;
        type = requested;
    } else if (!continuing) {
        return false;
    }
    mode = next;
    message = next == system_mode ? mem.read32(data) : 0;
    userdata = mem.read32(param + 120);
    button = 0;
    cancelled = false;
    status = substatus = running;
    return true;
}

void SaveDialog::press(std::uint32_t buttons) {
    if (status != running || substatus != running || mode == progress_mode || message == 5) return;
    if (mode == list_mode && !slots.empty()) {
        if (buttons & 0x10) cursor = (cursor + slots.size() - 1) % slots.size();
        if (buttons & 0x40) cursor = (cursor + 1) % slots.size();
        if (buttons & 0x80) cursor = cursor > 6 ? cursor - 6 : 0;
        if (buttons & 0x20) cursor = std::min(cursor + 6, slots.size() - 1);
    }
    if (!(buttons & 0x6000)) return;
    const bool back = buttons & 0x4000;
    if (mode == list_mode) cancelled = back || slots.empty();
    else button = back ? 2 : 1;
    substatus = finished;
}

bool SaveDialog::result(vitarecomp::Runtime &rt, std::uint32_t out) const {
    auto &mem = rt.memory();
    if (substatus != finished || !out || !mem.is_mapped(out, 24)) return false;
    const auto info = mem.read32(out + 16);
    if (info && !mem.is_mapped(info, 8)) return false;
    const Slot selected = cancelled || slots.empty() ? Slot{UINT32_MAX, false, {}, {}} : slots[cursor];
    if (info) {
        const auto param = mem.read32(info + 4);
        if (selected.occupied && param && !read_slot(rt, selected.id, param)) return false;
        mem.write32(info, selected.occupied);
    }
    mem.write32(out, mode);
    mem.write32(out + 4, cancelled ? 1 : 0);
    mem.write32(out + 8, button);
    mem.write32(out + 12, selected.id);
    mem.write32(out + 20, userdata);
    return true;
}

} // namespace vitahle

#ifdef VITAHLE_HAS_SDL2
#include "overlay.hpp"

namespace vitahle {
void SaveDialog::draw(SDL_Renderer *renderer, const SDL_Rect &dst) const {
    if (status != running || substatus != running) return;
    Overlay canvas(renderer, dst);
    const bool list = mode == list_mode && !slots.empty();
    const bool save = type == save_type;
    const int top = list ? 52 : 164;
    constexpr auto gold = 0xEDC38Eu, white = 0xFFF4E6u;
    canvas.box(176, top, 608, 544 - 2 * top, gold);
    canvas.box(178, top + 2, 604, 540 - 2 * top, 0x211420);
    canvas.label(213, top + 30, save ? "SAVE GAME" : "LOAD GAME", 4, gold);
    canvas.box(212, top + 74, 536, 1, 0x835B53);
    if (list) {
        const auto start = cursor / 6 * 6;
        canvas.label(608, top + 39, "PAGE " + std::to_string(start / 6 + 1), 2, gold);
        for (auto i = start; i < std::min(start + 6, slots.size()); ++i) {
            const int y = 145 + static_cast<int>(i - start) * 46;
            if (i == cursor) canvas.box(208, y - 7, 544, 38, 0x912947);
            canvas.label(228, y, "SLOT " + std::to_string(slots[i].id), 3, white);
            const auto &slot = slots[i];
            if (!slot.chapter.empty()) canvas.label(396, y - 4, slot.chapter, 2, white);
            canvas.label(396, y + (slot.chapter.empty() ? 4 : 13), slot.preview, 2, slot.occupied ? gold : white);
        }
        canvas.label(212, 449, "ARROWS  MOVE     C  SELECT     V  BACK", 2, gold);
    } else {
        const bool busy = message == 5 || mode == progress_mode;
        const bool confirm = message == 2 || message == 3;
        std::string text = "DATA ERROR";
        if (slots.empty() || message == 1) text = "NO SAVED GAMES";
        else if (busy) text = save ? "SAVING" : "LOADING";
        else if (message == 6) text = save ? "GAME SAVED" : "GAME LOADED";
        else if (confirm) {
            text = message == 3 ? "OVERWRITE" : (save ? "SAVE TO" : "LOAD");
            text += " SLOT " + std::to_string(slots[cursor].id) + "?";
        }
        canvas.label(212, 270, text, 3, white);
        if (!busy) canvas.label(212, 332, confirm ? "C  YES     V  NO" : "C  OK", 2, gold);
    }
}
} // namespace vitahle
#endif
