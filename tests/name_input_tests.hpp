#pragma once

void test_name_input() {
    using vitahle::slot_chapter;
    using vitahle::slot_preview;
    require(slot_chapter("Prologue") == "PROLOGUE" &&
            slot_chapter("Kanato Dark epilogue") == "KANATO DARK EPILOGUE",
            "English prologue or epilogue disappeared");
    require(slot_chapter("  Ａｙａｔｏ\u3000エクスタシー  ０７\r\n") == "AYATO ECSTASY 07" &&
            slot_chapter("レイジ エンディング 1") == "REIJI ENDING 01" &&
            slot_chapter("Shu Heaven 03") == "SHU HEAVEN 03",
            "mixed-width or late-game chapter missing");
    require(slot_chapter("Ayato ヘヴン 1") == "AYATO HEAVEN 01", "native Heaven subtitle");
    require(slot_chapter("Ayato Dark 01 extra").empty() &&
            slot_chapter("Kanato Dark 1X").empty() &&
            slot_chapter("Kanato Dark 123").empty(), "invalid chapter mislabelled");
    require(slot_preview(" コーデリア \r\nWait…") == "CORDELIA WAIT..." &&
            slot_preview("リヒター\n…") == "RICHTER ..." &&
            slot_preview("Ａｌ９\r\n…？") == "AL9 ...?", "lost speaker or ellipsis");
    constexpr char padded[] = "Ｙｕｉ\nHi!\0リヒター\n...";
    require(slot_preview(std::string_view(padded, sizeof(padded))) == "YUI HI!",
            "slot preview used stale metadata beyond the terminator");

    constexpr char labels[] =
        "IDS_TITLE\0....\0IDS_NAME_KANA_ETC\0......\0IDS_NAME_CHECK\0........\0"
        "IDS_SYS_MENU_EX_STATUS\0.....\0IDS_SYS_MENU_EX_LOAD\0.....\0";
    const std::string_view table(labels, sizeof(labels) - 1);
    vitahle::LimitedEnglish patch;
    patch.read_tables(table, {});
    std::vector<std::uint8_t> translated(table.begin(), table.end());
    patch.apply(vitahle::LimitedEnglish::strings_at, translated);
    const std::string result(translated.begin(), translated.end());
    require(result.substr(table.find("........"), 8) == "Name OK?" &&
            result.substr(table.find("STATUS") + 7, 5) == "....." &&
            result.substr(table.find("LOAD") + 5, 5) == std::string("Load\0", 5),
            "short labels must fit whole prompts without shifting neighboring records");

    vitarecomp::Runtime rt;
    vitarecomp::ArmContext ctx{};
    auto &mem = rt.memory();
    constexpr std::uint32_t base = 0x82010000;
    mem.map_fixed(base, 4096, "test name fields", vitarecomp::MemBlockType::UserRw);
    rt.register_function(0x81067277, [](auto &, auto &c) {
        c.gpr[0] = base + 11 * c.gpr[0];
    }, "name field");
    mem.write32(base, 0x12345678);
    mem.write8(base + 22, 0xab);

    vitahle::KeyboardInput keys;
    vitahle::DesktopControls controls;
    auto &names = controls.name_input;
    auto key = [&](int code) { return controls.key(keys, code, false, SDL_GetTicks64()); };
    names.scene(keys, true);
    names.update(rt, ctx, keys, false);
    require(!key(SDL_SCANCODE_TAB) && !names.active(), "typing without an English grid");
    names.update(rt, ctx, keys, true);
    require(!names.key(keys, SDL_SCANCODE_TAB, false, SDL_GetTicks64() + 1000),
            "stale grid poll opened the editor");
    require(key(SDL_SCANCODE_TAB) && names.active(), "open direct name input");
    key(SDL_SCANCODE_C);
    key(SDL_SCANCODE_V);
    require(!keys.sample(nullptr), "typing triggered a game button");
    names.text("Al$!5xyZ");
    require(names.key(keys, SDL_SCANCODE_BACKSPACE, false, SDL_GetTicks64() + 1000),
            "slow frame lost editor capture");
    names.text("9");
    key(SDL_SCANCODE_RETURN);
    require(!mem.read8(base + 11), "edit applied outside guest poll");
    names.update(rt, ctx, keys, true);
    require(ctx.gpr[0] == 1 && !names.active() && mem.read32(base) == 0x12345678,
            "blank family name overwrote the default");
    constexpr std::array<std::uint8_t, 11> expected{0x82,0x60,0x82,0x8c,0x82,0x54,0x82,0x98,0x82,0x58,0};
    std::array<std::uint8_t, 11> actual{};
    mem.read_bytes(base + 11, actual);
    require(actual == expected && mem.read8(base + 22) == 0xab, "five-cell Shift-JIS name");
    std::array<std::uint8_t, SDL_NUM_SCANCODES> held{};
    held[SDL_SCANCODE_RETURN] = 1;
    require(!keys.sample(held.data()) && !keys.sample(held.data()), "held Enter escaped editor");
    keys.sample(nullptr);

    key(SDL_SCANCODE_TAB);
    key(SDL_SCANCODE_TAB);
    names.text("Q");
    key(SDL_SCANCODE_RIGHT);
    names.text("v");
    key(SDL_SCANCODE_RETURN);
    names.update(rt, ctx, keys, true);
    require(mem.read32(base) == 0x7082 && mem.read32(base + 11) == 0x9682,
            "field switching and shorter replacement");
    key(SDL_SCANCODE_TAB);
    names.text("X");
    key(SDL_SCANCODE_ESCAPE);
    names.update(rt, ctx, keys, true);
    require(!names.active() && !ctx.gpr[0] && !keys.sample(nullptr), "Escape leaked from editor");
    key(SDL_SCANCODE_TAB);
    names.text("Z");
    key(SDL_SCANCODE_RETURN);
    controls.reset(keys);
    names.update(rt, ctx, keys, true);
    require(!names.active() && !ctx.gpr[0] && mem.read32(base + 11) == 0x9682,
            "focus loss did not cancel the pending replacement");
    names.scene(keys, true);
    names.update(rt, ctx, keys, true);
    key(SDL_SCANCODE_TAB);
    names.text("Z");
    key(SDL_SCANCODE_RETURN);
    names.scene(keys, false);
    names.scene(keys, true);
    names.update(rt, ctx, keys, true);
    require(!names.active() && !ctx.gpr[0] && mem.read32(base + 11) == 0x9682,
            "scene transition applied stale name input");
    key(SDL_SCANCODE_C);
    require(keys.sample(nullptr) == 0x2000, "normal bindings did not resume");
}
