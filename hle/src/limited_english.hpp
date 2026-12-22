#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitahle {

// Byte ranges in the English-script PCSG00272 archive. Only guest read
// buffers are changed. All string offsets and record sizes stay intact.
class LimitedEnglish {
    struct Edit {
        std::uint64_t offset;
        std::string text;
    };
    std::vector<Edit> edits;
    static constexpr std::pair<std::string_view, std::string_view> cast[] = {
        {"\x83\x86\x83\x43", "Yui"},
        {"\x83\x56\x83\x85\x83\x45", "Shu"},
        {"\x83\x8c\x83\x43\x83\x57", "Reiji"},
        {"\x83\x41\x83\x84\x83\x67", "Ayato"},
        {"\x83\x4a\x83\x69\x83\x67", "Kanato"},
        {"\x83\x89\x83\x43\x83\x67", "Laito"},
        {"\x83\x58\x83\x6f\x83\x8b", "Subaru"},
    };

    static constexpr std::uint64_t keyboard_at = 2744205312ull;
    template<class Replace>
    void keyboard(std::string table, Replace replace) {
        if (table.size() != 1904 || table.compare(1216, 2, "\x82\xa0") != 0) return;
        // 49 records of 24 bytes, followed by the Shift-JIS key/variant pool.
        // Reuse the original keys' allocations and disable kanji lookup.
        auto number = [&](unsigned pos) {
            return static_cast<unsigned char>(table[pos]) + 256u*static_cast<unsigned char>(table[pos+1]);
        };
        static constexpr std::string_view grid[] = {"ABCDE", "KLMNO", "UVWXY", "45678", "cdefg",
                                                  "FGHIJ", "PQRST", "Z0123", "9 a b", "h i j"};
        auto sjis = [](char c) -> std::string {
            if (c == ' ') return "\x81\x40";
            return {'\x82', static_cast<char>(c >= 'a' ? c - 'a' + 0x81 :
                                             c >= 'A' ? c - 'A' + 0x60 : c - '0' + 0x4f)};
        };
        unsigned record = 0;
        for (auto line : grid) for (char c : line) {
            if (c == ' ') continue;
            const auto key = 1216u + number(record), variants = 1216u + number(record+8);
            if (key + 3 != variants || variants + 5 > table.size() || number(record+12)<2) return;
            auto letters = sjis(c);
            table.replace(key,2,letters);
            if (c >= 'A' && c <= 'Z') letters += sjis(c+32);
            else if (c >= 'a' && c <= 'z') letters += sjis(c-32);
            table.replace(variants,letters.size(),letters);
            table[variants+letters.size()]=0;
            table[record+12]=static_cast<char>(letters.size()/2);
            std::fill_n(table.begin()+record+16,8,0);
            record += 24;
        }
        if (record != 46 * 24) return;
        // The last three keys open the existing alphabet, digits and symbol lists.
        constexpr std::string_view groups = "\x82\x60\x82\x50\x81\x49";
        for (unsigned i = 0; i < 3; ++i) {
            const auto key = 1216u + number(record + 24 * i);
            if (key + 2 >= table.size() || table[key + 2]) return;
            table.replace(key, 2, groups.substr(i * 2, 2));
        }
        replace("NAME_KANA_ETC", groups);
        constexpr std::string_view ids[] = {"A","KA","SA","TA","NA","HA","MA","YA","RA","WA"};
        for (unsigned i = 0; i < 10; ++i) {
            std::string glyphs;
            for (char c : grid[i]) glyphs += sjis(c);
            replace("NAME_KANA_" + std::string(ids[i]), glyphs);
        }
        edits.push_back({keyboard_at,std::move(table)});
    }

public:
    bool empty() const { return edits.empty(); }
    static constexpr std::uint64_t strings_at = 2744362384ull;
    static constexpr std::uint64_t names_at = 2983156148ull;

    void read_tables(std::string_view strings, std::string_view names, std::string keys = {}) {
        edits.clear();
        if (!strings.starts_with(std::string_view("IDS_TITLE\0", 10)) ||
            strings.find("IDS_NAME_KANA_ETC") == strings.npos) return;
        const auto replace = [&](std::string_view id, std::string_view text,
                                 std::string_view compact = {}) {
            std::string key = "IDS_";
            key += id;
            key += '\0';
            const auto pos = strings.find(key);
            if (pos == strings.npos || (pos && strings[pos - 1] != 0)) return;
            const auto first = pos + key.size(), end = strings.find('\0', first);
            if (end == strings.npos || strings.substr(first).starts_with("IDS_")) return;
            // Some two-byte Japanese labels leave little room for a translation.
            // Never truncate a prompt or change the following record's offset.
            if (end - first < text.size()) text = compact;
            if (text.empty() || end - first < text.size()) return;
            std::string bytes(text);
            bytes.resize(end - first, '\0');
            edits.push_back({strings_at + first, std::move(bytes)});
        };
        struct Label { std::string_view id, text, compact{}; };
        static constexpr Label labels[] = {
            {"TITLE", "Diabolik Lovers"},
            {"YES", "Yes"},
            {"NO", "No"},
            {"ON", "On"},
            {"OFF", "Off"},
            {"ENTER", "OK"},
            {"BACK", "Back"},
            {"CANCEL", "Cancel"},
            {"NONE", "None"},
            {"CHARA_NAME_SHUU", "Shu"},
            {"CHARA_NAME_REIJI", "Reiji"},
            {"CHARA_NAME_AYATO", "Ayato"},
            {"CHARA_NAME_KANATO", "Kanato"},
            {"CHARA_NAME_RAITO", "Laito"},
            {"CHARA_NAME_SUBARU", "Subaru"},
            {"CHARA_NAME_ETC", "Other", "Etc."},
            {"MC_CHECK_START", "Checking system data..."},
            {"MC_CHECK_LOAD", "System data loaded."},
            {"MC_CHECK_NODATA", "No system data found."},
            {"MC_CHECK_ERROR", "Could not load system data."},
            {"MC_AUTOSAVE_MESSAGE", "This game uses autosave.#n#nPlease do not close the game#nwhile it is saving."},
            {"MC_SAVE_SYSTEM", "Saving system data...#nPlease do not close the game."},
            {"MC_SAVE_CANCEL_CHECK", "System data has not been saved.#nContinue?"},
            {"MC_SAVE_CANCEL_TITLE", "Return to the title screen#nwithout saving system data?"},
            {"MC_SAVE_ERROR_SIZE1", "Not enough space.#nSystem data requires"},
            {"MC_SAVE_ERROR_SIZE2", " KB of free space.#nPlease free up space and try again."},
            {"MC_SAVE_ERROR_ETC", "Save error.#nPlease check your storage."},
            {"MC_SYSTEM_CREATE", "Creating system data...#nPlease do not close the game."},
            {"MC_SYSTEM_CREATED", "System data created."},
            {"MC_SYSTEM_BROKEN", "System data is damaged.#nReplace it with new system data?"},
            {"MC_TITLE_SELECT_SCENARIO", "Chapters", "Scenes"},
            {"MC_TITLE_SELECT_CHARA", "Characters", "Cast"},
            {"NAME_CHECK", "Use this name?", "Name OK?"},
            {"NAME_SAMENAME_CHECK", "Use your previous name?", "Reuse name?"},
            {"NAME_FINISH_CHECK", "Finish entering your name?", "Done typing?"},
            {"NAME_RETURN_TITLE_CHECK", "Return to the title screen?", "Back to title?"},
            {"NAME_PROLOGUE_CHECK", "Watch the prologue?", "Play intro?"},
            {"SYS_MENU_RETURN_TITLE", "Return to the title screen?", "Back to title?"},
            {"SYS_MENU_RETURN_SCENARIO", "Return to chapter selection?", "Back to chapters?"},
            {"SYS_MENU_EX_SAVE", "Save your progress", "Save"},
            {"SYS_MENU_EX_LOAD", "Load a saved game", "Load"},
            {"SYS_MENU_EX_STATUS", "View your status", "Status"},
            {"SYS_MENU_EX_OPTION", "Change game settings", "Options"},
            {"SYS_MENU_EX_CHAPTER", "Select a chapter", "Chapters"},
            {"SYS_MENU_EX_RETURN_TITLE", "Return to title", "Title"},
            {"CHARA_SELECT_CHECK", "Start this chapter?", "Start?"},
            {"EXCG_SCENEEND", "Leave the Heaven scenario?"},
            {"SUB_QUICKSAVE_CHECK", "Create a quick save?", "Quick save?"},
            {"SUB_QUICKSAVE_DONE", "Quick save complete.", "Saved."},
            {"SUB_QUICKLOAD_CHECK", "Load your quick save?", "Quick load?"},
            {"SUB_QUICKLOAD_NODATA", "No quick save found.", "No quick save."},
            {"SUB_QUICKLOAD_LOG", "#nQuick load"},
            {"SUB_REWIND_CHECK", "Rewind to this scene?"},
            {"SUB_REWIND_LOG", "#nRewind"},
            {"SUB_JUMP_CHECK", "Jump to another chapter?"},
            {"SUB_JUMP_ERROR", "Cannot jump from this point."},
            {"SP_MENU_SCENARIO", "Replay a scene"},
            {"SP_MENU_CG", "View artwork"},
            {"SP_MENU_BGM", "Listen to music"},
            {"SP_MENU_MOVIE", "Watch movies"},
            {"SP_MENU_PROFILE", "View character profiles"},
            {"NOVEL_LOG", "#nMonologue"},
            {"SELECT_TEXT", "Choice#n"},
            {"SELECT_LOG_TIMEOUT", "Time up#n"},
            {"SELECT_PREV", "Prev"},
            {"SELECT_NEXT", "Next"},
            {"OPTION_CONFIG_MESSAGE_SPEED", "Set text display speed"},
            {"OPTION_CONFIG_AUTOMODE_SPEED", "Set auto-advance speed"},
            {"OPTION_CONFIG_AUTO_AT_CHOICE", "Stop auto mode at choices"},
            {"OPTION_CONFIG_SKIPMODE", "Choose which text to skip"},
            {"OPTION_CONFIG_SKIPMODE_SPEED", "Set skip speed"},
            {"OPTION_CONFIG_SKIP_AT_CHOICE", "Stop skipping at choices"},
            {"OPTION_CONFIG_HEROINE_FACE", "Show heroine portrait"},
            {"OPTION_CONFIG_ILLUST_TOUCH", "Enable touch on artwork"},
            {"OPTION_CONFIG_VOLUME_VOICE", "Adjust character voice volume"},
            {"OPTION_CONFIG_VOLUME_SYSSE", "Adjust menu sound volume"},
            {"OPTION_CONFIG_VOICE_SWITCH", "Enable individual character voices"},
            {"OPTION_CONFIG_RESET_SYSTEM", "Reset system settings?"},
            {"OPTION_CONFIG_RESET_VOLUME", "Reset volume settings?"},
            {"OPTION_CONFIG_RESET_VOICE", "Reset voice settings?"},
            {"OPTION_INFO", "Change game settings", "Settings"},
            {"OPTION_GAME", "Game"},
            {"OPTION_SOUND", "Sound"},
            {"OPTION_SOUND_HELP", "Change audio settings"},
            {"OPTION_VOICE", "Voices"},
            {"OPTION_VOICE_HELP", "Choose which voices to play"},
            {"OPTION_CLIPPER", "Lip sync"},
            {"OPTION_CLIPPER_HELP", "Enable or disable lip sync"},
            {"OPTION_INIT", "Reset"},
            {"OPTION_INIT_HELP", "Restore the default settings"},
            {"OPTION_INIT_CHECK", "Reset all settings?", "Reset all?"},
            {"OPTION_CANCEL_CHECK", "Discard your changes?", "Discard edits?"},
            {"OPTION_SKIP", "Skip mode", "Skip"},
            {"OPTION_SKIP_HELP", "Choose which lines to skip"},
            {"OPTION_SKIP_READ", "Read"},
            {"OPTION_SKIP_ALL", "All"},
            {"OPTION_SKIP_TEXT_READ", "Skip read", "Read"},
            {"OPTION_SKIP_TEXT_ALL", "Skip all", "All"},
            {"OPTION_SKIP_TEXT_AUTOPLAY", "Auto play", "Auto"},
            {"OPTION_SKIP_TEXT_SKIP", "Skip"},
            {"OPTION_SKIP_TEXT_AUTO", "Auto"},
            {"OPTION_TEXT", "Text window", "Text"},
            {"OPTION_TEXT_SPEED", "Speed"},
            {"OPTION_SOUND_TEXT_BGM_HELP", "Music volume"},
            {"OPTION_SOUND_TEXT_SE_HELP", "Sound effects volume"},
            {"OPTION_SOUND_TEXT_VOICE_HELP", "Voice volume"},
            {"OPTION_SOUND_TEXT_CHARA", "Voices"},
            {"OPTION_SOUND_TEXT_CHARA_HELP", "Set individual voice levels"},
            {"OPTION_VOICE_TEXT_ALL", "All voices", "All"},
            {"OPTION_VOICE_TEXT_MAN", "M"},
            {"OPTION_VOICE_TEXT_WOMAN", "F"},
            {"OPTION_VOICE_TEXT_CHARA", "By character", "Cast"},
            {"OPTION_VOICE_VOL_TEXT_PREV", "Prev"},
            {"OPTION_VOICE_VOL_TEXT_NEXT", "Next"},
            {"OPTION_CLIPPER_TEXT_USE", "Enable"},
            {"SCENARIO_TYPE_DARK", "Dark"},
            {"SCENARIO_TYPE_MANIAC", "Maniac"},
            {"SCENARIO_TYPE_EXTASY", "Ecstasy"},
            {"SCENARIO_TYPE_ENDING", "Ending"},
            {"SCENARIO_TYPE_HEAVEN", "Heaven"},
            {"SCENARIO_NUM_PROLOGUE", "Prologue"},
            {"SCENARIO_NUM_EPILOGUE", "Epilogue"},
            {"SUB_LOCK", "Currently unavailable"},
            {"SELECT_LOG_TITLE", " #n  Love choices"},
            {"SOUND_NO_BGM_TITLE", "None"},
            {"OPTION_RET_HELP", "Apply changes and return"},
            {"OPTION_CANCEL_HELP", "Discard changes and return"},
            {"OPTION_SKIP_READ_HELP", "Skip lines you have already read"},
            {"OPTION_SKIP_ALL_HELP", "Skip all lines, including unread text"},
            {"OPTION_SKIP_AUTOPLAY", "Skip and auto play"},
            {"OPTION_SKIP_AUTOPLAY_HELP", "Adjust skip and auto play settings"},
            {"OPTION_SKIP_ITEM_RELEASE", " Stop"},
            {"OPTION_SKIP_TEXT_SELECT", "Choice"},
            {"OPTION_SKIP_TEXT_BACK_HELP", "Go back"},
            {"OPTION_TEXT_HELP", "Adjust the dialogue box"},
            {"OPTION_TEXT_FRAME_HELP", "Change dialogue frame opacity"},
            {"OPTION_TEXT_BACK", "Fill"},
            {"OPTION_TEXT_BACK_HELP", "Change dialogue background opacity"},
            {"OPTION_TEXT_SPEED_HELP", "Change text speed"},
            {"OPTION_VIBRATION", "Buzz"},
            {"OPTION_VIBRATION_HELP", "Toggle vibration"},
            {"OPTION_VIBRATION_ON_HELP", "Enable vibration"},
            {"OPTION_VIBRATION_OFF_HELP", "Disable vibration"},
            {"OPTION_LOVE", "Love cue"},
            {"OPTION_LOVE_HELP", "Toggle affection indicators"},
            {"OPTION_LOVE_ON_HELP", "Show affection cues"},
            {"OPTION_LOVE_OFF_HELP", "Hide affection cues"},
            {"OPTION_FACE", "Portrait"},
            {"OPTION_FACE_HELP", "Toggle the portrait window"},
            {"OPTION_FACE_ON_HELP", "Show portrait"},
            {"OPTION_FACE_OFF_HELP", "Hide portrait"},
            {"OPTION_EFFECT", "Effects"},
            {"OPTION_EFFECT_HELP", "Toggle visual effects"},
            {"OPTION_EFFECT_ON_HELP", "Show effects"},
            {"OPTION_EFFECT_OFF_HELP", "Hide effects"},
            {"OPTION_SOUND_TEXT_BGM", "Music"},
            {"OPTION_SOUND_TEXT_MOVIE", "Movies"},
            {"OPTION_SOUND_TEXT_MOVIE_HELP", "Movie volume"},
            {"OPTION_SOUND_TEXT_SE", "SFX"},
            {"OPTION_SOUND_TEXT_VOICE", "Voices"},
            {"OPTION_VOICE_TEXT_ALL_HELP", "Toggle all voices"},
            {"OPTION_VOICE_TEXT_MAN_HELP", "Toggle male voices"},
            {"OPTION_VOICE_TEXT_WOMAN_HELP", "Toggle female voices"},
            {"OPTION_VOICE_TEXT_CHARA_HELP", "Toggle voices by character"},
            {"OPTION_VOICE_VOL_TEXT_PREV_HELP", "Previous page"},
            {"OPTION_VOICE_VOL_TEXT_NEXT_HELP", "Next page"},
            {"OPTION_CLIPPER_TEXT_USE_HELP", "Toggle lip sync"},
            {"OPTION_CONFIG_VOLUME_ADVSE", "Story sound effects volume"},
        };
        for (auto [id, value, compact] : labels) replace(id, value, compact);

        keyboard(std::move(keys), replace);
        // The init script stores two default fields followed by speaker names.
        if (names.size() >= 1720 && names.starts_with("\x8f\xac\x90\x58") &&
            names.substr(84).starts_with("\x83\x86\x83\x43") &&
            names.substr(1208).starts_with("\x83\x86\x83\x43")) {
            edits.push_back({names_at, std::string("Komori\0", 7)});
            // Name entry deletes two bytes per key. Use the same full-width
            // Latin encoding as a player selecting Y, u and i from the list.
            edits.push_back({names_at+84, std::string("\x82\x78\x82\x95\x82\x89\0", 7)});
            for (unsigned i = 0; i < std::size(cast); ++i) {
                if (!names.substr(1208 + i * 84).starts_with(cast[i].first)) continue;
                auto value = std::string(cast[i].second);
                value.resize(8, '\0');
                edits.push_back({names_at+1208+i*84, std::move(value)});
            }
        }
        std::sort(edits.begin(), edits.end(), [](const Edit &a,const Edit &b){return a.offset < b.offset;});
    }

    void load(const std::filesystem::path &path) {
        edits.clear();
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in || in.tellg() != std::streampos(3015241808ull)) return;
        std::string strings(12432, '\0'), names(1720, '\0');
        if (!in.seekg(strings_at).read(strings.data(), strings.size()) ||
            !in.seekg(names_at).read(names.data(), names.size())) return;
        std::string keys(1904, '\0');
        if (!in.seekg(keyboard_at).read(keys.data(), keys.size())) return;
        read_tables(strings, names, std::move(keys));
    }

    // Older slots store both the current speaker and the player's name.
    // Only translate exact stock names in the guest's copy of a story save.
    void load_story_names(const std::filesystem::path &path) {
        edits.clear();
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in || in.tellg() != std::streampos(7408)) return;
        std::string data(7408, '\0');
        if (!in.seekg(0).read(data.data(), data.size())) return;
        const auto field = [&](unsigned offset, std::string_view expected, std::string replacement) {
            if (data.compare(offset, expected.size(), expected) || data[offset + expected.size()]) return;
            replacement.resize(std::max(replacement.size(), expected.size()) + 1, '\0');
            edits.push_back({offset, std::move(replacement)});
        };
        for (const auto &[original, translated] : cast) {
            // A custom player name can be identical to a cast member's name.
            if (original != cast[0].first && data.compare(7211, original.size(), original) == 0 &&
                data[7211 + original.size()] == 0) continue;
            field(2903, original, std::string(translated));
        }
        field(7200, "\x8f\xac\x90\x58", "Komori");
        field(7211, "\x83\x86\x83\x43", "Yui");
    }

    void apply(std::uint64_t start, std::span<std::uint8_t> output) const {
        if (edits.empty() || output.empty() || start >= edits.back().offset + edits.back().text.size() ||
            start + output.size() <= edits.front().offset) return;
        for (const auto &edit : edits) {
            if (edit.offset >= start + output.size()) break;
            if (edit.offset + edit.text.size() <= start) continue;
            const auto first = std::max(start, edit.offset);
            const auto last = std::min(start + output.size(), edit.offset + edit.text.size());
            std::copy_n(edit.text.begin() + (first - edit.offset), last-first, output.begin() + (first - start));
        }
    }
};

} // namespace vitahle
