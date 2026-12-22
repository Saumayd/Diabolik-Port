#pragma once

#include "vitarecomp/runtime.hpp"

#include <array>
#include <fstream>
#include <string>
#include <string_view>

namespace vitahle {
inline constexpr std::size_t slot_size = 0x34C;
inline constexpr std::string_view slot_glyphs = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ?-!.,'";

// New saves may mix English names with Japanese chapter labels.
struct SlotLabel { std::string_view guest, english; };
inline constexpr SlotLabel slot_routes[] = {
    {"アヤト", "AYATO"}, {"カナト", "KANATO"}, {"ライト", "LAITO"},
    {"シュウ", "SHU"}, {"レイジ", "REIJI"}, {"スバル", "SUBARU"}
};

inline bool matches_slot_label(std::string_view word, SlotLabel label) {
    if (word == label.guest) return true;
    if (word.size() != label.english.size()) return false;
    for (std::size_t i = 0; i < word.size(); ++i) {
        auto c = word[i];
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (c != label.english[i]) return false;
    }
    return true;
}

// Metadata is UTF-8. The guest's Latin keyboard produces full-width keys.
// Fold only ASCII equivalents so Japanese labels remain recognizable.
inline std::string slot_text(std::string_view source) {
    std::string out;
    source = source.substr(0, source.find('\0'));
    while (!source.empty()) {
        if (source.starts_with("\u3000")) {
            out += ' ';
            source.remove_prefix(3);
        } else if (source.starts_with("…")) {
            out += "...";
            source.remove_prefix(3);
        } else if (source.size() >= 3 && source[0] == '\xef' &&
                   (source[1] == '\xbc' || source[1] == '\xbd') &&
                   (static_cast<unsigned char>(source[2]) & 0xc0) == 0x80) {
            const int code = (source[1] == '\xbc' ? 0x20 : 0x60) + (source[2] & 0x3f);
            if (code >= 0x21 && code <= 0x7e) out += static_cast<char>(code);
            else out += source.substr(0, 3);
            source.remove_prefix(3);
        } else {
            out += source.front();
            source.remove_prefix(1);
        }
    }
    return out;
}

inline std::string slot_chapter(std::string_view raw) {
    const auto text = slot_text(raw);
    std::string_view subtitle = text;
    constexpr SlotLabel sections[] = {{"プロローグ", "PROLOGUE"}, {"エピローグ", "EPILOGUE"}};
    constexpr SlotLabel parts[] = {
        {"ダーク", "DARK"}, {"マニアック", "MANIAC"}, {"エクスタシー", "ECSTASY"},
        {"エンディング", "ENDING"}, {"ヘヴン", "HEAVEN"}, {"ヘブン", "HEAVEN"}
    };
    constexpr auto whitespace = " \t\r\n";
    auto take = [&]() -> std::string_view {
        const auto first = subtitle.find_first_not_of(whitespace);
        if (first == subtitle.npos) return {};
        subtitle.remove_prefix(first);
        const auto word = subtitle.substr(0, subtitle.find_first_of(whitespace));
        subtitle.remove_prefix(word.size());
        return word;
    };
    const auto name = take(), part = take();
    if (part.empty()) {
        for (const auto &s : sections) if (matches_slot_label(name, s)) return std::string(s.english);
        return {};
    }
    auto chapter = take();
    if (chapter.empty() || !take().empty()) return {};
    for (const auto &s : sections) if (matches_slot_label(chapter, s)) chapter = s.english;
    const bool numbered = chapter.size() <= 2 && chapter.find_first_not_of("0123456789") == chapter.npos;
    if (!numbered && chapter != "PROLOGUE" && chapter != "EPILOGUE") return {};
    for (const auto &route : slot_routes) if (matches_slot_label(name, route)) {
        for (const auto &label : parts) if (matches_slot_label(part, label)) {
            std::string result = std::string(route.english) + " " + std::string(label.english) + " ";
            if (chapter.size() == 1) result += '0';
            return result + std::string(chapter);
        }
    }
    return {};
}

// The detail field can contain a speaker line followed by translated dialogue.
// Fit both into the overlay's 28 columns, skipping characters the font lacks.
inline std::string slot_preview(std::string_view raw) {
    constexpr std::size_t columns = 28;
    const auto normalized = slot_text(raw);
    std::string_view detail = normalized;
    std::string text;
    bool space = false;
    if (const auto end = detail.find_first_of("\r\n"); end != detail.npos) {
        auto speaker = detail.substr(0, end);
        while (speaker.starts_with(' ')) speaker.remove_prefix(1);
        while (speaker.ends_with(' ')) speaker.remove_suffix(1);
        constexpr SlotLabel other_speakers[] = {
            {"ユイ", "YUI"}, {"コーデリア", "CORDELIA"}, {"リヒター", "RICHTER"},
            {"カールハインツ", "KARLHEINZ"}, {"父", "FATHER"}, {"母", "MOTHER"},
            {"先生", "TEACHER"}, {"声", "VOICE"}, {"少年", "BOY"}, {"少女", "GIRL"}
        };
        for (const auto &label : other_speakers)
            if (speaker == label.guest) text = label.english;
        for (const auto &route : slot_routes)
            if (speaker == route.guest) text = route.english;
        if (!text.empty()) detail.remove_prefix(end);
    }
    while (!detail.empty()) {
        char c = detail.front();
        // English scripts also use UTF-8 typographic apostrophes and dashes.
        if (detail.starts_with("’") || detail.starts_with("‘")) {
            c = '\'';
            detail.remove_prefix(3);
        } else if (detail.starts_with("—") || detail.starts_with("–")) {
            c = '-';
            detail.remove_prefix(3);
        } else {
            detail.remove_prefix(1);
        }
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (slot_glyphs.find(c) == std::string_view::npos) {
            space = !text.empty();
            continue;
        }
        if (space) text += ' ';
        space = false;
        text += c;
        if (text.size() > columns) {
            text.resize(columns - 3);
            text += "...";
            break;
        }
    }
    return text.empty() ? "SAVED" : text;
}

inline std::filesystem::path slot_path(const vitarecomp::Runtime &rt, std::uint32_t id) {
    return rt.savedata_root() / ".slots" / std::to_string(id);
}

inline bool read_slot(vitarecomp::Runtime &rt, std::uint32_t id, std::uint32_t out) {
    if (rt.savedata_root().empty() || !out || !rt.memory().is_mapped(out, slot_size)) return false;
    std::array<std::uint8_t, slot_size> metadata{};
    std::ifstream in(slot_path(rt, id), std::ios::binary);
    if (!in.read(reinterpret_cast<char *>(metadata.data()), metadata.size()) ||
        in.peek() != std::ifstream::traits_type::eof()) return false;
    rt.memory().write_bytes(out, metadata);
    return true;
}
} // namespace vitahle
