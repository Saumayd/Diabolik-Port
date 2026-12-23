#include "vitahle/hle_runtime.hpp"
#include "../hle/src/save_slot.hpp"
#include "../hle/src/playback_volume.hpp"
#include "test_audio_pacing.hpp"
#include "test_gpu_feedback.hpp"
#include "../hle/src/chapter_fade.hpp"
#include "../hle/src/chapter_atlas.hpp"
#include "../hle/src/headless_input.hpp"
#include "../hle/src/limited_english.hpp"
#include "../hle/src/monologue.hpp"
#include "vitarecomp/deferred_writes.hpp"
#include "vitarecomp/arm_decoder.hpp"
#include "vitarecomp/arm_interpreter.hpp"
#include "vitarecomp/common.hpp"
#include "vitarecomp/guest_execution.hpp"
#include "vitarecomp/guest_memory.hpp"
#include "vitarecomp/program_analysis.hpp"
#include "vitarecomp/runtime.hpp"
#include "vitarecomp/vita_elf.hpp"
#include "vitarecomp/vfp_neon.hpp"

#ifdef VITAHLE_HAS_SDL2
#define SDL_MAIN_HANDLED
#include "../hle/src/desktop_controls.hpp"
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../hle/src/gxm_gpu.hpp"
#include <d3d11.h>
#include <wrl/client.h>
#endif

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

void require(bool cond, const char *msg) {
    if (!cond) throw std::runtime_error(msg);
}

#ifdef VITAHLE_HAS_SDL2
#include "name_input_tests.hpp"

// Use SDL's dummy video backend only. Never toggle the user's real display.
void test_virtual_desktop() {
    const auto *driver = std::getenv("SDL_VIDEODRIVER");
    if (!driver || std::string_view(driver) != "dummy") return;
    SDL_SetMainReady();
    require(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) == 0, "SDL dummy init");
    auto *window = SDL_CreateWindow("test", 0, 0, 960, 544, SDL_WINDOW_HIDDEN);
    require(window != nullptr, "dummy game window");
    {
        vitahle::KeyboardInput keys;
        vitahle::DesktopControls controls;
        SDL_Event e{};
        e.type = SDL_KEYDOWN;
        e.key.windowID = SDL_GetWindowID(window);
        e.key.keysym.scancode = SDL_SCANCODE_F11;
        auto toggle = [&] { return controls.focused_event(keys, window, e); };
        require(toggle() && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN), "fullscreen entry");
        e.key.repeat = 1;
        require(!toggle() && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN), "fullscreen repeated");
        e.key.repeat = 0;
        require(toggle() && !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN), "fullscreen exit");
        std::array<std::uint8_t, SDL_NUM_SCANCODES> held{};
        held[SDL_SCANCODE_C] = 1;
        controls.reset(keys);
        require(!keys.sample(held.data()), "held confirm leaked on refocus");
        keys.sample(nullptr);
        require(keys.sample(held.data()) == 0x2000, "refocus did not restore keyboard");
#if SDL_VERSION_ATLEAST(2,0,14)
        const int index = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
                                                    SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
        require(index >= 0 && SDL_IsGameController(index), "virtual controller");
        e = {};
        e.type = SDL_CONTROLLERDEVICEADDED;
        e.cdevice.which = index;
        controls.event(keys, window, e);
        const auto id = SDL_JoystickGetDeviceInstanceID(index);
        e = {};
        e.type = SDL_CONTROLLERBUTTONDOWN;
        e.cbutton.which = id;
        e.cbutton.button = SDL_CONTROLLER_BUTTON_A;
        controls.focused_event(keys, window, e);
        require(keys.sample(nullptr) == 0x2000 && keys.sample(nullptr) == 0x2000, "virtual pad A");
        require(SDL_JoystickDetachVirtual(index) == 0, "virtual pad disconnect");
        e = {};
        e.type = SDL_CONTROLLERDEVICEREMOVED;
        e.cdevice.which = id;
        controls.event(keys, window, e);
        require(!keys.sample(nullptr), "disconnected controller held A");
#endif
    }
    SDL_DestroyWindow(window);
    SDL_Quit();
    std::cout << "SDL dummy fullscreen and focus tests passed\n";
}
#endif

void push_u16(std::vector<std::uint8_t> &buf, std::size_t off, std::uint16_t val) {
    vitarecomp::write_le16(buf.data() + off, val);
}

void push_u32(std::vector<std::uint8_t> &buf, std::size_t off, std::uint32_t val) {
    vitarecomp::write_le32(buf.data() + off, val);
}

// Builds a minimal valid ET_SCE_EXEC ARM32 ELF with SceModuleInfo + 1 import stub + 1 ARM function.
std::vector<std::uint8_t> build_synthetic_vita_elf() {
    // Layout in segment 0 (p_offset = 0x100, p_vaddr = 0x81000000, size = 0x400):
    // +0x000 (0x81000000): module_start ARM code:
    //     movw r0, #42     (0xE300002A)
    //     bl   0x81000010  (stub) -> offset +0x10 from 0x81000004: pc=0x8100000C, diff=+4 -> imm24=1 (0xEB000001)
    //     bx   lr          (0xE12FFF1E)
    // +0x010 (0x81000010): import stub placeholder (bx lr = 0xE12FFF1E)
    // +0x040 (0x81000040): SceModuleInfo (0x5C bytes)
    // +0x0A0 (0x810000A0): SceKernelLibStubTable (0x34 bytes)
    // +0x0E0 (0x810000E0): "SceLibKernel\0"
    // +0x100 (0x81000100): func_nid_table[0] = 0xB9D5EBDE (sceKernelAllocMemBlock)
    // +0x104 (0x81000104): func_entry_table[0] = 0x81000010
    constexpr std::uint32_t kSegOff = 0x100u;
    constexpr std::uint32_t kBase = 0x81000000u;
    std::vector<std::uint8_t> elf(kSegOff + 0x200u, 0u);

    // ELF Header (52 bytes)
    elf[0] = 0x7Fu; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 1u; elf[5] = 1u; elf[6] = 1u;
    push_u16(elf, 16u, vitarecomp::kElfTypeSceExec);
    push_u16(elf, 18u, vitarecomp::kElfMachineArm);
    push_u32(elf, 20u, 1u);
    push_u32(elf, 24u, 0x00000040u); // e_entry -> seg 0 + 0x40 (SceModuleInfo)
    push_u32(elf, 28u, 52u);         // e_phoff
    push_u16(elf, 40u, 52u);         // e_ehsize
    push_u16(elf, 42u, 32u);         // e_phentsize
    push_u16(elf, 44u, 1u);          // e_phnum

    // PT_LOAD program header (32 bytes at offset 52)
    push_u32(elf, 52u + 0u, vitarecomp::kPtLoad);
    push_u32(elf, 52u + 4u, kSegOff);
    push_u32(elf, 52u + 8u, kBase);
    push_u32(elf, 52u + 12u, kBase);
    push_u32(elf, 52u + 16u, 0x200u);
    push_u32(elf, 52u + 20u, 0x200u);
    push_u32(elf, 52u + 24u, 5u); // PF_R | PF_X
    push_u32(elf, 52u + 28u, 0x1000u);

    // Code
    push_u32(elf, kSegOff + 0x00u, 0xE300002Au); // movw r0, #42
    push_u32(elf, kSegOff + 0x04u, 0xEB000001u); // bl 0x81000010
    push_u32(elf, kSegOff + 0x08u, 0xE12FFF1Eu); // bx lr
    push_u32(elf, kSegOff + 0x10u, 0xE12FFF1Eu); // stub

    // SceModuleInfo at +0x40
    const std::size_t mi = kSegOff + 0x40u;
    const char modname[] = "DiabolikTest";
    std::copy(std::begin(modname), std::end(modname), elf.begin() + mi + 4u);
    push_u32(elf, mi + 0x2Cu, kBase + 0xA0u); // stub_top
    push_u32(elf, mi + 0x30u, kBase + 0xD4u); // stub_end (0xA0 + 0x34)
    push_u32(elf, mi + 0x44u, kBase + 0x00u); // module_start

    // SceKernelLibStubTable (size 0x34) at +0xA0
    const std::size_t st = kSegOff + 0xA0u;
    elf[st + 0x00u] = 0x34u;
    push_u16(elf, st + 0x06u, 1u); // n_funcs = 1
    push_u32(elf, st + 0x10u, 0xCAFEBABEu);
    push_u32(elf, st + 0x14u, kBase + 0xE0u);  // lib_name
    push_u32(elf, st + 0x1Cu, kBase + 0x100u); // func_nid_table
    push_u32(elf, st + 0x20u, kBase + 0x104u); // func_entry_table

    const char libname[] = "SceLibKernel";
    std::copy(std::begin(libname), std::end(libname), elf.begin() + kSegOff + 0xE0u);
    push_u32(elf, kSegOff + 0x100u, 0xB9D5EBDEu); // sceKernelAllocMemBlock
    push_u32(elf, kSegOff + 0x104u, kBase + 0x10u);

    return elf;
}

void test_english_ui() {
    using vitahle::LimitedEnglish;
    LimitedEnglish patch;
    constexpr char raw[] = "IDS_TITLE\0......................\0IDS_NAME_KANA_ETC\0......\0IDS_NAME_CHECK\0......................\0";
    const std::string table(raw, sizeof(raw) - 1);
    patch.read_tables(table, {});
    std::vector<std::uint8_t> output(table.begin(), table.end());
    for (std::size_t off = 0; off < output.size(); off += 5)
        patch.apply(LimitedEnglish::strings_at + off, std::span(output).subspan(off, std::min<std::size_t>(5, output.size() - off)));
    const std::string decoded(output.begin(), output.end());
    require(decoded.substr(10, 15) == "Diabolik Lovers" &&
            decoded.find("Use this name?") == table.find("IDS_NAME_CHECK") + 15,
            "English UI patch lost a partial read or shifted a record");
    std::string keyboard(1904, 0);
    for (unsigned i = 0; i < 49; ++i) {
        const unsigned base = i * 24, key = i * 10;
        keyboard[base] = static_cast<char>(key);
        keyboard[base + 1] = static_cast<char>(key >> 8);
        keyboard[base + 8] = static_cast<char>(key + 3);
        keyboard[base + 9] = static_cast<char>((key + 3) >> 8);
        keyboard[base + 12] = 3;
        keyboard[base + 16] = 1;
    }
    keyboard.replace(1216, 2, "\x82\xa0");
    patch.read_tables(table, {}, keyboard);
    std::vector<std::uint8_t> keys(keyboard.begin(), keyboard.end());
    patch.apply(2744205312ull, keys);
    require(keys[1216] == 0x82 && keys[1217] == 0x60 && keys[1220] == 0x60 &&
            keys[1222] == 0x81 && keys[1223] == 0 && keys[12] == 2 && keys[16] == 0,
            "Name entry must offer A and a without a kanji lookup");
    patch.read_tables("unrelated data", {});
    require(patch.empty(), "Unknown archive accepted");
    require(vitahle::slot_preview("Ａｌ９\r\nHello!") == "AL9 HELLO!", "Name entry preview");
    require(vitahle::slot_preview("ユイ\nHello!") == "YUI HELLO!", "Legacy name preview");

    struct Point { float x, y; };
    std::vector<Point> text;
    auto line = [&](float x, float y, int count) {
        for (int i = 0; i < count; ++i, x += 14) {
            const Point a{x,y}, b{x+14,y}, c{x+14,y+34}, d{x,y+34};
            text.insert(text.end(), {a,b,c,a,c,d});
        }
    };
    line(130,442,64);
    line(128,440,64);
    line(128,372,32);
    require(vitahle::fit_monologue_rows(std::span(text)), "Clipped monologue was not fitted");
    require(text[63*6+2].x == 938 && text[127*6+2].x == 936 &&
            text[159*6+2].x == 576, "Monologue shadow or unaffected row moved");
    require(!vitahle::fit_monologue_rows(std::span(text)), "Second layout pass changed text");
    text.clear();
    line(22,440,70);
    require(!vitahle::fit_monologue_rows(std::span(text)), "Unrelated geometry changed");
}

void test_chapter_atlas() {
    struct Point { float x, y, u, v; };
    auto sprite = [](float u, float v, float du, float dv) {
        Point a{480, 216, u / 1024, v / 872};
        Point b{528, 216, (u + du) / 1024, v / 872};
        Point c{480, 256, u / 1024, (v + dv) / 872};
        Point d{528, 256, (u + du) / 1024, (v + dv) / 872};
        return std::array{a, b, c, c, b, d};
    };
    auto status = sprite(760, 96, -1, -1);
    for (auto &point : status) point.v *= 872.f / 464.f;
    require(vitahle::restore_chapter_sprite(std::span{status}, 464.f), "recover status digit");
    require(status[1].u == 808.f/1024 && status[2].v == 136.f/464, "status digit bounds");
    auto meter = sprite(1002, 96, 4, -1);
    for (auto &point : meter) point.v *= 872.f / 464.f;
    require(vitahle::restore_chapter_sprite(std::span{meter}, 464.f) &&
            meter[1].u == 1006.f/1024 && meter[2].v == 136.f/464, "preserve stretched status meter");
    auto number = sprite(912, 96, -1, -1);
    require(vitahle::restore_chapter_sprite(std::span{number}), "recover chapter 01");
    const auto expected = sprite(912, 96, 48, 40);
    for (unsigned i = 0; i < number.size(); ++i) {
        require(number[i].u == expected[i].u && number[i].v == expected[i].v, "chapter UV bounds");
    }
    require(!vitahle::restore_chapter_sprite(std::span{number}), "valid UVs should be preserved");
    auto solid = sprite(912, 96, 0, 0);
    require(!vitahle::restore_chapter_sprite(std::span{solid}), "preserve single-point samples");
    auto outside = sprite(1000, 860, -1, -1);
    require(!vitahle::restore_chapter_sprite(std::span{outside}), "reject out-of-range sprite");
    auto rotated = sprite(912, 96, -1, -1);
    rotated[1].y += 10;
    require(!vitahle::restore_chapter_sprite(std::span{rotated}), "preserve rotated sprite");
}

void test_chapter_fade() {
    using vitahle::ChapterFade;
    ChapterFade fade;
    constexpr unsigned target = 0x80000000;
    auto frame = [&](unsigned mode) {
        fade.begin_composite(target, mode);
        require(!fade.suppress_blackout(target + 4), "offscreen blackout must render");
        return fade.suppress_blackout(target);
    };
    for (int i = 0; i < 6; ++i)
        require(!frame(ChapterFade::dialogue), "ordinary dialogue should be unaffected");
    require(!frame(ChapterFade::chapter_select), "chapter selection must render");
    for (int i = 0; i < 6; ++i)
        require(!frame(0x000F0003), "chapter transition fade must render");
    for (int i = 0; i < 3; ++i)
        require(!frame(ChapterFade::dialogue), "transient blackout must render");
    require(frame(ChapterFade::dialogue), "persistent chapter blackout should clear");
    require(!fade.suppress_blackout(target), "second overlay in the same frame must render");
    require(frame(ChapterFade::dialogue), "persistent blackout returned");
    fade.begin_composite(target, ChapterFade::dialogue);
    for (int i = 0; i < 6; ++i)
        require(!frame(ChapterFade::dialogue), "later independent fade must render");
    frame(ChapterFade::chapter_select);
    fade.begin_composite(target, ChapterFade::dialogue);
    for (int i = 0; i < 6; ++i)
        require(!frame(ChapterFade::dialogue), "clean chapter entry must not suppress later blackouts");
}

void test_gpu_framebuffer() {
#ifdef _WIN32
    using namespace vitahle::gxm;
    const auto *flag = std::getenv("DIABOLIK_GPU_GXM");
    if (flag && *flag == '0') return;
    vitarecomp::GuestMemory mem;
    auto gpu = create_gpu(false, nullptr);
    if (!gpu) return;
    auto &pending = gpu->pending;
    pending = std::make_shared<vitarecomp::DeferredWrites>(mem);
    constexpr unsigned base = vitarecomp::GuestMemory::kDefaultCdramBase;
    constexpr unsigned size = 960 * 544 * 4;
    mem.map_fixed(base, 2 * size, "D3D11 frames", vitarecomp::MemBlockType::UserCdramRw);
    const Image a{base,960,544,960}, b{base+size,960,544,960};
    Vertex quad[] = {{0,544,0,1,1,1,1,1},{960,544,1,1,1,1,1,1},
                     {960,0,1,0,1,1,1,1},{0,0,0,0,1,1,1,1}};
    auto render = [&](const Image &dst, const Image *src, float red) {
        for (auto &v : quad) v.r = red;
        require(gpu->draw(mem,dst,src,quad,false,true,{}), "draw deferred frame");
        gpu->finish(mem);
        require(pending->lookup(dst.base), "missing GPU snapshot");
    };
    constexpr float mid = 128.f / 255.f;
    render(a,nullptr,mid);
    auto *first = pending->lookup(base);
    render(a,nullptr,mid);
    require(first == pending->lookup(base), "identical frame was not reused");
    auto hint = gpu->hint_pixels(base);
    require(hint.size() == Gpu::hint_bytes && hint.front() == 128, "unexpected hint pixels");
    render(b,&a,1);
    require(first == pending->lookup(base) && mem.read32(b.base) == 0xffffff80,
            "cross-fence sampling downloaded or changed the source");
    quad[1].x = quad[2].x = 480;
    render(a,nullptr,0);
    quad[1].x = quad[2].x = 960;
    render(b,&a,1);
    require(mem.read32(b.base) == 0xffffff00 && mem.read32(b.base+size-4) == 0xffffff80,
            "partial draw did not preserve untouched pixels");
    mem.write8(base,42);
    require(!pending->lookup(base) && mem.read32(base) == 0xffffff2a, "CPU write lost GPU pixels");
    render(b,&a,1);
    require(mem.read32(b.base) == 0xffffff2a, "stale snapshot sampled after CPU write");
    // A self-sampled pass must read the prior image, including draws in
    // the current batch, without binding a target as its own input.
    for (auto &v : quad) v.r = mid;
    require(gpu->draw(mem,a,nullptr,quad,false,true,{}), "feedback producer");
    render(a,&a,mid);
    require(mem.read32(base) == 0xffffff40 && mem.read32(base+size-4) == 0xffffff40,
            "self-sampled render target lost pixels");
    auto partial = a;
    partial.base += 4;
    require(!gpu->draw(mem,a,&partial,quad,false,true,{}), "partial alias allowed on GPU");
    auto tiled = a;
    tiled.tiled = true;
    require(!gpu->draw(mem,a,&tiled,quad,false,true,{}), "tiled alias allowed on GPU");
    std::cout << "D3D11 deferred framebuffers passed\n";
#endif
}

void test_video_texture() {
#ifdef _WIN32
    using namespace vitahle::gxm;
    const auto *flag = std::getenv("DIABOLIK_GPU_GXM");
    if (flag && *flag == '0') return;
    auto gpu = create_gpu(false, nullptr);
    if (!gpu) return; // Software-only hosts also run the suite.
    auto *device = static_cast<ID3D11Device *>(gpu->decoder_device());
    constexpr unsigned plane = 960 * 544;
    std::vector<std::uint8_t> black(plane * 3/2, 128), red(plane * 3/2, 81);
    std::fill_n(black.begin(), plane, 16);
    for (unsigned i = plane; i < red.size(); i += 2) {
        red[i] = 90;
        red[i+1] = 240;
    }
    const D3D11_SUBRESOURCE_DATA slices[] = {{black.data(),960,0}, {red.data(),960,0}};
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 960;
    desc.Height = 544;
    desc.ArraySize = 2;
    desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, slices, &texture))) return;
    vitarecomp::GuestMemory mem;
    constexpr unsigned base = 0xE5000000;
    mem.map_fixed(base, 0x110000, "NV12 test", vitarecomp::MemBlockType::UserCdramRw);
    Image src{base,960,544,960,PixelSwizzle::Yvu420p3};
    Image dst{base+0x100000,8,8,8};
    constexpr Vertex quad[] = {{0,8,0,1,1,1,1,1},{8,8,1,1,1,1,1,1},
                               {8,0,1,0,1,1,1,1},{0,0,0,0,1,1,1,1}};
    auto sample = [&] {
        require(gpu->draw(mem, dst, &src, quad, false, true, {}), "NV12 draw failed");
        gpu->finish(mem);
        return mem.read32(dst.base);
    };
    auto owner = std::make_shared<int>(42);
    require(!gpu->video(base, texture.Get(), 2, owner), "invalid video slice accepted");
    if (!gpu->video(base, texture.Get(), 1, owner)) return; // No plane SRVs on this driver.
    require(sample() == 0xff0000ff && owner.use_count() == 2, "NV12 chroma, slice or lifetime");
    gpu->forget_video(base);
    require(owner.use_count() == 1 && sample() == 0xff000000, "stale frame after decoder release");
    std::cout << "NV12 direct sampling passed\n";
#endif
}

void test_gxm_textures() {
    vitarecomp::Runtime rt;
    vitahle::register_sce_gxm(rt, "PCSG00272");
    auto &mem = rt.memory();
    constexpr unsigned base = 0x81010000, context = base + 64, surface = base + 96;
    constexpr unsigned texture = base + 128, attr = base + 160, stream = base + 176;
    constexpr unsigned vp = base + 184, vertices = base + 192, indices = base + 288;
    constexpr unsigned pixels = base + 320, palette = base + 1024, end = base + 4096;
    mem.map_fixed(base, 4096, "gxm_test", vitarecomp::MemBlockType::UserRw);
    vitarecomp::ArmContext ctx{};
    ctx.set_sp(base);
    auto call = [&](unsigned nid, unsigned a, unsigned b = 0, unsigned c = 0, unsigned d = 0) {
        ctx.gpr[0] = a;
        ctx.gpr[1] = b;
        ctx.gpr[2] = c;
        ctx.gpr[3] = d;
        rt.invoke_import("SceGxm", nid, ctx);
    };

    // Draw a full-screen fan into an 8x8 surface through the guest imports.
    mem.write32(base + 4, 8);
    mem.write32(base + 8, 8);
    mem.write32(base + 12, 8);
    mem.write32(base + 16, pixels);
    call(0xED0F6E25, surface);
    mem.write16(stream, 20);
    mem.write16(attr + 2, 12); // float2 texture coordinates after float3 position
    mem.write8(attr + 4, 9);
    mem.write8(attr + 5, 2);
    mem.write32(base, stream);
    mem.write32(base + 4, 1);
    mem.write32(base + 8, vp);
    call(0xB7BBA6D5, 0, 0, attr, 1);
    call(0x31FF8ABD, context, mem.read32(vp));
    for (unsigned i = 0; i < 4; ++i) {
        const float u = i == 1 || i == 2 ? 1.f : 0.f;
        const float v = i < 2 ? 1.f : 0.f;
        const auto pos = vertices + 20 * i;
        mem.write32(pos, std::bit_cast<unsigned>(2 * u - 1));
        mem.write32(pos + 4, std::bit_cast<unsigned>(1 - 2 * v));
        mem.write32(pos + 12, std::bit_cast<unsigned>(u));
        mem.write32(pos + 16, std::bit_cast<unsigned>(v));
        mem.write16(indices + 2 * i, i);
    }
    call(0x895DF2E9, context, 0, vertices);
    auto draw = [&] {
        call(0x29C34DF5, context, 0, texture);
        mem.write32(base, 4);
        mem.write32(base + 8, surface);
        call(0x8734FF4E, context);
        call(0xBC059AFC, context, 0x10000000, 0, indices);
        call(0xFE300E2F, context);
    };
    auto pixel = [&](unsigned x, unsigned y) { return mem.read32(pixels + 4 * (8 * y + x)); };

    // Only the exact indexed footprint fits at the end of this mapping.
    mem.write32(base, 8);
    call(0x4811AECB, texture, end - 64, 0x95002000, 8);
    mem.write8(end - 1, 255);
    mem.write32(palette + 1020, 0x12345678);
    mem.write32(pixels, 0xABCDEF01);
    call(0xDD6AABFA, texture, end - 512);
    draw();
    require(pixel(0, 0) == 0xABCDEF01, "incomplete palette must reject the draw");
    call(0xDD6AABFA, texture, palette);
    draw();
    require(pixel(0, 0) == 0 && pixel(7, 7) == 0x78563412, "P8 RGBA lookup and alpha");
    mem.write32(palette + 1020, 0x11223344);
    draw();
    require(pixel(7, 7) == 0x44332211, "updated palette must be visible");

    // An 8x4 swizzled texture contains two adjacent 4x4 Morton squares.
    mem.write32(base, 4);
    call(0xD572D547, texture, end - 32, 0x95000000, 8);
    mem.write32(pixels, 0x12345678);
    draw();
    require(pixel(0, 0) == 0x12345678, "reinitializing a texture must clear its old palette");
    mem.write8(end - 31, 1);
    mem.write8(end - 30, 2);
    mem.write8(end - 16, 3);
    mem.write32(palette + 4, 0xFF0000FF);
    mem.write32(palette + 8, 0xFF00FF00);
    mem.write32(palette + 12, 0xFFFF0000);
    call(0xDD6AABFA, texture, palette);
    draw();
    require(pixel(0, 2) == 0xFF0000FF && pixel(1, 0) == 0xFF00FF00 &&
            pixel(4, 0) == 0xFFFF0000, "rectangular P8 swizzle and channel order");

    mem.write32(base, 8);
    call(0xD572D547, texture, end - 32, 0x85000000, 8);
    mem.write32(end - 32, 0x001FF800); // red and blue, four-color mode
    mem.write32(end - 28, 0xE4);
    mem.write32(end - 24, 0x000007E0); // bottom left green
    mem.write32(end - 20, 0);
    mem.write32(end - 16, 0x0000FFFF); // top right white
    mem.write32(end - 12, 0);
    mem.write32(end - 8, 0xFFFF0000); // black and white, transparent mode
    mem.write32(end - 4, 0xE4000000);
    draw();
    require(pixel(0, 0) == 0xFF0000FF && pixel(1, 0) == 0xFFFF0000 &&
            pixel(2, 0) == 0xFF5500AA && pixel(3, 0) == 0xFFAA0055, "BC1 four-color selectors");
    require(pixel(0, 4) == 0xFF00FF00 && pixel(4, 0) == 0xFFFFFFFF, "GXM block order");
    require(pixel(6, 7) == 0xFF7F7F7F && pixel(7, 7) == 0, "BC1 midpoint and transparency");
    mem.write32(base, 8);
    call(0xD572D547, texture, end - 24, 0x85000000, 8);
    mem.write32(pixels, 0x12345678);
    draw();
    require(pixel(0, 0) == 0x12345678, "incomplete BC1 data must reject the draw");

    // YUV must preserve the plane order, including when the same buffer changes.
    constexpr unsigned raw = base + 2048;
    for (unsigned i=0; i<64; ++i) mem.write8(raw + i, 81);
    for (unsigned i=0; i<16; ++i) {
        mem.write8(raw + 64 + i, 90);
        mem.write8(raw + 80 + i, 240);
    }
    mem.write32(base, 8);
    call(0x4811AECB, texture, raw, 0x90000000, 8);
    draw();
    require(pixel(3, 5) == 0xFF0000FF, "BT.601 YUV red");
    mem.write32(base, 8);
    call(0x4811AECB, texture, raw, 0x90001000, 8);
    draw();
    require(pixel(3, 5) == 0xFFFF3F0F, "YVU interchanged chroma");
    mem.zero_bytes(raw, 96);
    draw();
    require(pixel(7, 7) == 0xFF000000, "empty YUV buffer should be black");

    // Write and reuse a render target, then change its guest backing between draws.
    mem.write32(base, 8);
    call(0x4811AECB, texture, raw, 0x0C000000, 8);
    mem.write32(raw, 0xFF883311);
    draw();
    require(pixel(0, 0) == 0xFF883311, "ABGR point sampling");
    mem.write32(base + 4, 8);
    mem.write32(base + 8, 8);
    mem.write32(base + 12, 10);
    mem.write32(base + 16, raw);
    call(0xED0F6E25, surface);
    for (unsigned y=0; y<8; ++y) mem.write32(raw + y*40 + 32, 0x12345678);
    mem.write32(base, 8);
    call(0x4811AECB, texture, pixels, 0x0C000000, 8);
    draw();
    require(mem.read32(raw) == 0xFF883311, "sample preceding render target");
    mem.write32(pixels, 0xFF445522);
    draw();
    require(mem.read32(raw) == 0xFF445522, "guest changes invalidate render target");
    for (unsigned y=0; y<8; ++y)
        require(mem.read32(raw + y*40 + 32) == 0x12345678, "resolve clobbered row padding");

    // Two draws in one scene. The second has source-alpha RGB and replaces alpha.
    constexpr unsigned blend = base+40, fp = base+44;
    mem.write32(blend, 0x8454010F);
    mem.write32(base, blend);
    mem.write32(base+8, fp);
    call(0x4ED2E49D, 0);
    mem.write32(base + 8, surface);
    call(0x8734FF4E, context);
    mem.write32(base, 4);
    mem.write32(pixels, 0xFFFF0000);
    mem.write32(pixels + 4, 0xFFFF0000);
    call(0xBC059AFC, context, 0x10000000, 0, indices);
    call(0xAD2F48D9, context, mem.read32(fp));
    mem.write32(pixels, 0x800000FF);
    mem.write32(pixels + 4, 0x800000FF);
    mem.write16(indices + 4, 3);
    mem.write16(indices + 6, 2);
    call(0xBC059AFC, context, 0x0C000000, 0, indices);
    call(0xFE300E2F, context);
    require(mem.read32(raw + 40) == 0, "unmodified transparent texel");
    require(mem.read32(raw) == 0x807F0080, "shared strip edge blends only once");
    require(mem.read32(raw + 4) == 0x807F0080, "strip RGB blend with alpha replacement");

    // A frame can span several CDRAM scenes. The composite must sample the
    // pending offscreen color, and the completion fence must publish all three.
    constexpr unsigned cdram = 0xE4000000;
    mem.map_fixed(cdram, 16384, "gxm_frame", vitarecomp::MemBlockType::UserCdramRw);
    call(0xAD2F48D9, context, 0);
    mem.write16(indices + 4, 2);
    mem.write16(indices + 6, 3);
    auto scene = [&](unsigned src, unsigned dst, bool tiled) {
        mem.write32(base + 8, 8);
        mem.write32(base + 12, 8);
        mem.write32(base + 16, dst);
        call(0xED0F6E25, surface);
        mem.write32(base, 8);
        call(tiled ? 0xE6F0DB27 : 0x4811AECB, texture, src, 0x0C000000, 8);
        draw();
    };
    mem.write32(cdram + 32*4, 0xFF112233);
    scene(cdram, cdram+4096, true);
    scene(cdram+4096, cdram+8192, false);
    scene(cdram+8192, cdram+12288, false);
    call(0x0733D8AE, context);
    for (unsigned page=1; page<=3; ++page)
        require(mem.read32(cdram + page*4096 + 32) == 0xFF112233, "CDRAM scene dependency or fence");
    // Repeating a fully covered batch must republish into different guest
    // destinations, even when the CPU has changed the old display buffer.
    mem.write32(cdram + 12288 + 32, 0);
    scene(cdram, cdram+8192, true);
    scene(cdram+8192, cdram+4096, false);
    scene(cdram+4096, cdram+12288, false);
    call(0x0733D8AE, context);
    require(mem.read32(cdram+12288+32) == 0xFF112233, "rotated frame was not republished");
    mem.write32(cdram + 32*4, 0xFF445566);
    scene(cdram, cdram+8192, true);
    scene(cdram+8192, cdram+4096, false);
    scene(cdram+4096, cdram+12288, false);
    call(0x0733D8AE, context);
    require(mem.read32(cdram+12288+32) == 0xFF445566, "changed texture reused stale staging pixels");
    mem.write32(cdram + 32*4, 0xFF112233);
    mem.write32(cdram+4096+32, 0xFF774433);
    scene(cdram+4096, cdram+12288, false);
    call(0x0733D8AE, context);
    require(mem.read32(cdram+12288+32) == 0xFF774433, "guest write after GPU fence");
    scene(cdram, cdram+4096, true);
    scene(cdram+4096, cdram+8192, false);
    mem.write32(cdram+32*4, 0xFFAABBCC);
    scene(cdram, cdram+4096, true);
    call(0x0733D8AE, context);
    require(mem.read32(cdram+4096+32) == 0xFFAABBCC &&
            mem.read32(cdram+8192+32) == 0xFF112233, "a subsequent draw changed an earlier copy");

}

void test_audio_output() {
    vitahle::PlaybackVolume volume;
    vitahle::PlaybackGain gain(volume);
    volume.adjust(-25);
    volume.toggle_mute();
    gain.update(volume, 48000);
    require(volume.percent()==75 && volume.muted() && gain.next()>0, "mute ramp");
    for (int i=1; i<240; ++i) gain.next();
    require(gain.next()==0, "mute silence");
    volume.toggle_mute();
    gain.update(volume, 48000);
    for (int i=0; i<240; ++i) gain.next();
    require(gain.next()==24576, "volume restoration");
    volume.toggle_mute();
    volume.adjust(90);
    require(!volume.muted() && volume.percent()==100, "volume ceiling");
    volume.adjust(-120);
    require(volume.percent()==0, "volume floor");
    vitarecomp::Runtime rt;
    vitahle::register_sce_audio_av(rt, {});
    auto &mem = rt.memory();
    constexpr unsigned base = 0x81010000, pcm = base + 128, out = base + 2048;
    mem.map_fixed(base, 4096, "audio_test", vitarecomp::MemBlockType::UserRw);
    vitarecomp::ArmContext ctx{};
    ctx.set_sp(base + 4096);
    auto call = [&](unsigned nid, unsigned a, unsigned b = 0, unsigned c = 0, unsigned d = 0,
                    const char *library = "SceNgs") {
        ctx.gpr[0] = a;
        ctx.gpr[1] = b;
        ctx.gpr[2] = c;
        ctx.gpr[3] = d;
        rt.invoke_import(library, nid, ctx);
        return ctx.gpr[0];
    };
    auto init = [&](unsigned voice) {
        require(call(0xAB6BEF8F, voice, 0, 0, base) == 0, "NGS parameter allocation");
        const auto params = mem.read32(base);
        mem.write32(params, 0x1015ce6);
        mem.write32(params + 4, 84);
        for (unsigned i = 0; i < 2; ++i) {
            const auto desc = params + 8 + 12 * i;
            mem.write32(desc, pcm + i * 512);
            mem.write32(desc + 4, 512);
            mem.write16(desc + 10, 1 - i);
        }
        mem.write32(params + 56, 0x473b8000); // 48 kHz
        mem.write32(params + 60, 0x3f800000);
        mem.write32(params + 76, 0x10002);
        require(call(0x3D46D8A7, voice) == 0 && call(0xFA0A0F34, voice) == 0, "NGS play");
    };
    rt.register_function(0x81001001, [](auto &runtime, auto &context) {
        auto &memory = runtime.memory();
        auto arg = context.gpr[0];
        const auto user = memory.read32(arg + 24);
        require(memory.read32(arg + 12) == 1 && memory.read32(arg + 16) == memory.read32(user) % 2,
                "Wrong refill event or index");
        memory.write32(user, memory.read32(user) + 1);
    }, "audio_refill");
    auto mix = [&] {
        require(call(0x684F080C, 9) == 0, "NGS update failed");
        require(call(0xC9B8C0B4, 10, 1, out, 1024) == 0, "Master PCM read failed");
    };
    mem.write16(pcm, 20000);
    mem.write16(pcm + 2, static_cast<std::uint16_t>(-22000));
    mem.write16(pcm + 512, 17);
    init(1);
    call(0x24E909A8, 1, 0, 0x81001001, base + 32);
    mix();
    require(mem.read16(out) == 20000 && static_cast<std::int16_t>(mem.read16(out + 2)) == -22000 &&
            mem.read16(out + 512) == 17 && mem.read32(base + 32) == 2, "Stereo PCM or refill failed");
    require(ctx.sp() == base + 4096, "Module callback leaked stack");
    call(0xD7786E99, 1);
    mix();
    require(!mem.read32(out) && mem.read32(base + 32) == 2, "Paused voice advanced");
    call(0x54CFB981, 1);
    init(2);
    mix();
    require(mem.read32(out) == 0x80007fff && mem.read16(out + 512) == 34, "Mix clipping failed");
    call(0xBB13373D, 1);
    call(0x0E291AAD, 2);
    mix();
    require(!mem.read32(out), "Key-off or kill left stale samples");
    // A mono source at half rate should duplicate channels, advance
    // by 128 source samples, then retire at the end of its final buffer.
    init(3);
    const auto mono = mem.read32(base);
    mem.write32(mono + 56, 0x46bb8000); // 24 kHz
    mem.write32(mono + 76, 1);
    mem.write16(mono + 18, 0xffff);
    mix();
    require(mem.read32(out) == 0x4e204e20 && mem.read32(out + 4) == mem.read32(out),
            "Mono expansion or half-rate playback failed");
    call(0xC9B8C0B4, 3, 0, base + 48, 24);
    require(mem.read32(base + 48) == 256 && mem.read32(base + 56) == 256, "NGS position mismatch");
    mix();
    call(0x5551410D, 3, base + 48);
    require(!mem.read32(base + 48), "Finished one-shot voice stayed active");
    require(call(0x12FB1767, 1, 0, 0, 0, "SceAudio") == 1, "BGM port not adopted");
    const auto port = call(0x5BC341E4, 0, 256, 48000, 1, "SceAudio");
    require(port != UINT32_MAX && call(0x02DB3F5F, port, out, 0, 0, "SceAudio") == 0, "PCM output failed");
    mem.write32(base + 48, 16384);
    mem.write32(base + 52, 32768);
    require(call(0x64167F11, port, 3, base + 48, 0, "SceAudio") == 0, "Volume update failed");
    mem.write32(out, 0x20004000);
    for (unsigned i = 0; i < 16; ++i)
        require(call(0x02DB3F5F, port, out, 0, 0, "SceAudio") == 0, "Queued PCM output failed");
    require(mem.read32(out) == 0x20004000, "Output volume mutated guest PCM");
    require(call(0x02DB3F5F, port, base + 4092, 0, 0, "SceAudio") != 0, "Invalid PCM range accepted");
    require(call(0x69E2E6B5, port, 0, 0, 0, "SceAudio") == 0 &&
            call(0x02DB3F5F, port, out, 0, 0, "SceAudio") != 0, "Closed port accepted audio");
}

void test_save_dialog() {
    require(vitahle::slot_chapter("Ayato ダーク 09") == "AYATO DARK 09", "English speaker lost chapter");
    require(vitahle::slot_chapter("Laito Maniac 04") == "LAITO MANIAC 04", "English chapter");
    require(vitahle::slot_preview("スバル\r\nWhat?") == "SUBARU WHAT?", "Legacy speaker");
    require(vitahle::slot_chapter("アヤト ダーク 02") == "AYATO DARK 02", "Missing numbered chapter");
    require(vitahle::slot_chapter("アヤト ダーク 03") == "AYATO DARK 03", "Wrong chapter number");
    require(vitahle::slot_chapter("レイジ ダーク プロローグ") == "REIJI DARK PROLOGUE", "Missing prologue");
    require(vitahle::slot_chapter("other ダーク 03").empty() &&
            vitahle::slot_chapter("アヤト ダーク").empty(), "Unknown subtitle produced a chapter");
    require(vitahle::slot_preview("ユイ\nThere’s a door—wait!") == "YUI THERE'S A DOOR-WAIT!",
            "UTF-8 punctuation lost in save preview");
    require(vitahle::slot_preview("Father\r\nMhm...\n") == "FATHER MHM...", "include dialogue after speaker");
    require(vitahle::slot_preview("\xE3\x83\xA6\xE3\x82\xA4\n(Wha!? H-He pushed me down!?)") ==
            "YUI WHA!? H-HE PUSHED ME ...", "translate the default speaker");
    require(vitahle::slot_preview("   \n") == "SAVED", "empty preview fallback");
    require(vitahle::slot_preview(std::string(29, 'a')) == std::string(25, 'A') + "...",
            "slot text must fit the overlay");
#ifdef VITAHLE_HAS_SDL2
    const auto dir = std::filesystem::temp_directory_path() /
                     ("diabolik_slot_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    require(std::filesystem::create_directory(dir), "Failed to isolate test saves");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{dir};
    {
        std::vector<std::uint8_t> slot(7408);
        constexpr std::string_view ayato = "\x83\x41\x83\x84\x83\x67";
        std::copy(ayato.begin(), ayato.end(), slot.begin() + 2903);
        for (bool custom : {false, true}) {
            if (custom) std::copy(ayato.begin(), ayato.end(), slot.begin() + 7211);
            const auto path = dir / "legacy.bin";
            std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(slot.data()), slot.size());
            vitahle::LimitedEnglish patch;
            patch.load_story_names(path);
            auto result = slot;
            patch.apply(0, result);
            if (custom) require(result == slot, "Custom player name was replaced");
            else require(std::string(reinterpret_cast<const char *>(result.data() + 2903)) == "Ayato",
                         "Legacy cast member not translated");
            std::filesystem::remove(path);
        }
    }
    constexpr unsigned base = 0x81010000, list = base + 160, entries = base + 256;
    constexpr unsigned out = base + 512, info = out + 64, metadata = info + 64;
    constexpr unsigned file = base + 2048, name = file + 64, payload = name + 128;
    constexpr unsigned init = 0xBF5248FA, next = 0x19192C8B, result = 0xB2FF576E;
    constexpr unsigned status = 0x6E258046, substatus = 0xBA0542CA;
    for (const bool load : {false, true}) {
        vitarecomp::Runtime rt;
        rt.set_savedata_root(dir);
        auto keys = std::make_shared<vitahle::KeyboardInput>();
        vitahle::register_sce_commondialog(rt, keys);
        vitahle::register_sce_apputil(rt);
        vitahle::register_sce_iofilemgr(rt);
        auto &mem = rt.memory();
        mem.map_fixed(base, 4096, "save_dialog", vitarecomp::MemBlockType::UserRw);
        vitarecomp::ArmContext ctx{};
        auto call = [&](unsigned nid, unsigned arg = 0) {
            ctx.gpr[0] = arg;
            rt.invoke_import("SceCommonDialog", nid, ctx);
            return ctx.gpr[0];
        };
        mem.write32(base + 80, 2);
        mem.write32(base + 84, load ? 2 : 1);
        mem.write32(base + 92, list);
        mem.write32(base + 120, 0xabc);
        mem.write32(list, entries);
        mem.write32(list + 4, 3);
        mem.write32(entries, UINT32_MAX);
        mem.write32(entries + 16, 1);
        mem.write32(entries + 32, 7);
        mem.write32(out + 16, info);
        mem.write32(info + 4, metadata);
        require(call(status) == 0 && call(init, base) == 0 && call(init, base) != 0, "Invalid dialog init state");
        require(call(status) == 1 && call(substatus) == 1 && call(result, out) != 0, "Premature save selection");
        if (!load) keys->press(SDL_SCANCODE_DOWN);
        keys->press(SDL_SCANCODE_C);
        require(keys->consume() == 0 && call(substatus) == 2 && call(result, out) == 0, "Dialog input leaked");
        require(mem.read32(out + 12) == 7 && mem.read32(info) == load && mem.read32(out + 20) == 0xabc,
                "Wrong selected slot or metadata state");
        mem.write32(base + 80, 4);
        mem.write32(base + 84, 0);
        mem.write32(base + 100, list);
        mem.write32(list, 2);
        mem.write32(list + 8, 7);
        require(call(next, base) == 0, "Confirmation failed");
        keys->press(SDL_SCANCODE_C);
        require(call(result, out) == 0 && mem.read32(out + 8) == 1, "Missing Yes result");
        mem.write32(list, 5);
        require(call(next, base) == 0, "Progress failed");
        keys->press(SDL_SCANCODE_C);
        require(call(substatus) == 1, "Progress ended before guest write");
        auto path = [&](const std::string &value) {
            mem.write_bytes(name, std::span(reinterpret_cast<const std::uint8_t *>(value.c_str()), value.size() + 1));
        };
        if (!load) {
            path("story.sav");
            mem.write32(payload, 0x10203040);
            mem.write32(metadata + 32, 0x12345678);
            mem.write32(entries, 7);
            mem.write32(entries + 4, metadata);
            mem.write32(file, name);
            mem.write32(file + 4, payload);
            mem.write32(file + 8, 4);
            ctx.gpr[0] = entries;
            ctx.gpr[1] = file;
            ctx.gpr[2] = 1;
            rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
            require(ctx.gpr[0] == 0, "Failed to write save");
            mem.write32(payload, 0x11223344);
            mem.write32(file + 8, 2);
            mem.write32(file + 24, 1);
            ctx.gpr[0] = entries;
            rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
            require(ctx.gpr[0] == 0, "Failed to replace existing save");
            mem.write32(file + 4, 0);
            ctx.gpr[0] = entries;
            rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
            require(ctx.gpr[0] != 0, "Accepted invalid overwrite");
            constexpr auto batch = base + 2528;
            mem.write32(batch, name);
            mem.write32(batch + 4, payload);
            mem.write32(batch + 8, 4);
            // A later write to the same destination must use the first
            // staged contents, including bytes outside its own range.
            mem.write32(payload + 4, 0x1020);
            mem.write32(batch + 64, name);
            mem.write32(batch + 68, payload + 4);
            mem.write32(batch + 72, 2);
            mem.write64(batch + 80, 2);
            mem.write32(batch + 88, 1);
            mem.write32(payload, 0xabcd9988);
            ctx.gpr[0] = 0;
            ctx.gpr[1] = batch;
            ctx.gpr[2] = 2;
            rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
            require(ctx.gpr[0] == 0, "Failed to combine two writes to one save");
            // The first write is valid, but the second entry is empty. Neither
            // the story nor its metadata may change on a failed batch.
            mem.write32(metadata + 32, 0xdeadbeef);
            mem.zero_bytes(batch + 64, 64);
            mem.write32(payload, 0xaabbccdd);
            ctx.gpr[0] = entries;
            ctx.gpr[1] = batch;
            ctx.gpr[2] = 2;
            rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
            require(ctx.gpr[0] != 0, "Accepted broken save batch");
            // Simulate an unavailable metadata destination after staging the story.
            std::filesystem::create_directory(dir / ".slots" / "8");
            mem.write32(entries, 8);
            ctx.gpr[0] = entries;
            ctx.gpr[1] = batch;
            ctx.gpr[2] = 1;
            rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
            require(ctx.gpr[0] != 0, "Accepted unwritable metadata");
            std::filesystem::remove(dir / ".slots" / "8");
            mem.write32(entries, 7);
#ifdef _WIN32
            // Windows prevents replacing an open file without delete sharing.
            // This fails the final rename after the story has been replaced.
            {
                std::ifstream lock(dir / ".slots" / "7", std::ios::binary);
                require(lock.is_open(), "Could not lock metadata");
                ctx.gpr[0] = entries;
                ctx.gpr[1] = batch;
                ctx.gpr[2] = 1;
                rt.invoke_import("SceAppUtil", 0x607647BA, ctx);
                require(ctx.gpr[0] != 0, "Ignored locked slot metadata");
            }
#endif
            for (const auto &entry : std::filesystem::directory_iterator(dir))
                require(entry.path().filename() == ".slots" || entry.path().filename() == "story.sav",
                        "Leaked staged save files");
        } else {
            require(mem.read32(metadata + 32) == 0x12345678, "Slot metadata did not survive restart");
            path("savedata0:story.sav");
            ctx.gpr[0] = name;
            ctx.gpr[1] = 1;
            rt.invoke_import("SceLibKernel", 0x6C60AC61, ctx);
            const auto fd = ctx.gpr[0];
            ctx.gpr[1] = payload;
            ctx.gpr[2] = 4;
            rt.invoke_import("SceLibKernel", 0x713523E1, ctx);
            require(ctx.gpr[0] == 4 && mem.read32(payload) == 0x10209988, "Save did not survive restart");
            ctx.gpr[0] = fd;
            rt.invoke_import("SceLibKernel", 0xC70B8886, ctx);
        }
        require(call(0x415D6068) == 0 && call(substatus) == 2, "Guest could not close progress");
        mem.write32(list, 6);
        require(call(next, base) == 0, "Missing completion message");
        keys->press(SDL_SCANCODE_C);
        if (!load) {
            // The guest returns to the previous list with a zeroed list param.
            mem.write32(base + 80, 2);
            mem.zero_bytes(list, 16);
            require(call(next, base) == 0, "Could not restore saved slot list");
            keys->press(SDL_SCANCODE_C);
            require(call(result, out) == 0 && mem.read32(out + 12) == 7 && mem.read32(info) == 1,
                    "Saved slot did not refresh in place");
            mem.write32(base + 80, 4);
            mem.write32(list, 3);
            require(call(next, base) == 0, "Missing overwrite confirmation");
            keys->press(SDL_SCANCODE_V);
            require(call(result, out) == 0 && mem.read32(out + 8) == 2, "Overwrite refusal was ignored");
        }
        require(call(0x6C49924B) == 0 && call(status) == 2 && call(result, out) == 0, "Dialog did not finish");
        require(call(0x2192A10A) == 0 && call(status) == 0, "Dialog did not reset");
        mem.write32(base + 80, 2);
        mem.write32(base + 84, 2);
        mem.write32(list, entries);
        mem.write32(list + 4, 3);
        require(call(init, base) == 0, "Failed to reopen dialog");
        keys->press(SDL_SCANCODE_V);
        require(call(result, out) == 0 && mem.read32(out + 4) == 1 && !mem.read32(info), "Cancel returned a slot");
        require(call(0x6C49924B) == 0 && call(0x2192A10A) == 0, "Cancel did not close");
        std::array<std::uint8_t, SDL_NUM_SCANCODES> held{};
        held[SDL_SCANCODE_V] = 1;
        require(!keys->sample(held.data()) && !keys->sample(held.data()), "Held cancel escaped save dialog");
        require(!keys->sample(nullptr), "Cancel repeated on release");
        require(keys->sample(held.data()) == 0x4000u, "Cancel stayed blocked after release");
    }
#endif
}

static_assert(vitahle::menu_scene(0x00140005) == 5);
static_assert(vitahle::menu_scene(0x00140000) == 0x00140000);
static_assert(vitahle::menu_scene(0x06101e06) == 0x060d1e06);
static_assert(vitahle::menu_scene(0x08101e06) == 0x080d1e06);
static_assert(vitahle::menu_scene(0x00101e06) == 0x00101e06);
static_assert(vitahle::menu_scene(0x00090006) == 0x00090006);

void test_keyboard_input() {
#ifdef VITAHLE_HAS_SDL2
    vitahle::KeyboardInput keyboard;
    keyboard.press(SDL_SCANCODE_C);
    keyboard.press(SDL_SCANCODE_LEFT);
    require(keyboard.consume() == 0x2080u, "confirmation and arrow tap lost");
    require(keyboard.consume() == 0u, "tap repeated on next poll");
    keyboard.press(SDL_SCANCODE_ESCAPE);
    require(keyboard.consume() == 0x2000u, "Escape mapping changed");
    keyboard.press(SDL_SCANCODE_V);
    require(keyboard.consume() == 0x4000u, "cancel mapping missing");
    keyboard.press(SDL_SCANCODE_RETURN);
    keyboard.clear();
    require(keyboard.consume() == 0u, "pending tap survived focus loss");
    vitahle::DesktopControls controls;
    controls.pad_button(keyboard, SDL_CONTROLLER_BUTTON_A, true);
    require(keyboard.sample(nullptr)==0x2000u && keyboard.sample(nullptr)==0x2000u, "controller hold");
    controls.pad_button(keyboard, SDL_CONTROLLER_BUTTON_A, false);
    controls.pad_button(keyboard, SDL_CONTROLLER_BUTTON_B, true);
    controls.pad_button(keyboard, SDL_CONTROLLER_BUTTON_B, false);
    require(keyboard.sample(nullptr)==0x4000u && !keyboard.sample(nullptr), "short controller tap");
    controls.axis(keyboard, SDL_CONTROLLER_AXIS_LEFTX, -17000);
    controls.axis(keyboard, SDL_CONTROLLER_AXIS_LEFTX, -12000);
    require(keyboard.sample(nullptr)==128 && keyboard.sample(nullptr)==128, "stick hysteresis");
    controls.axis(keyboard, SDL_CONTROLLER_AXIS_LEFTX, -5000);
    require(!keyboard.sample(nullptr), "stick dead zone");
    controls.axis(keyboard, SDL_CONTROLLER_AXIS_LEFTY, 20000);
    controls.reset(keyboard);
    require(!keyboard.sample(nullptr), "lost focus left a pad direction active");
    controls.key(keyboard, SDL_SCANCODE_F1, false, 100);
    controls.key(keyboard, SDL_SCANCODE_C, false, 105);
    std::array<std::uint8_t, SDL_NUM_SCANCODES> keys{};
    keys[SDL_SCANCODE_ESCAPE] = 1;
    controls.key(keyboard, SDL_SCANCODE_ESCAPE, false, 110);
    require(!keyboard.sample(keys.data()) && !keyboard.sample(keys.data()), "help close leaked confirm");
    keys[SDL_SCANCODE_ESCAPE] = 0;
    keyboard.sample(keys.data());
    keys[SDL_SCANCODE_C] = 1;
    require(keyboard.sample(keys.data())==0x2000u, "capture failed to release");
    controls.key(keyboard, SDL_SCANCODE_F8, false, 120);
    require(vitahle::playback_volume.muted(), "mute hotkey");
    controls.key(keyboard, SDL_SCANCODE_F9, false, 140);
    require(vitahle::playback_volume.effective_percent()==95, "adjust should unmute");
    controls.key(keyboard, SDL_SCANCODE_F10, false, 160);
    require(vitahle::playback_volume.effective_percent()==100 && controls.needs_redraw(1661), "volume notice");
    controls.key(keyboard, SDL_SCANCODE_F1, false, 1700);
    controls.key(keyboard, SDL_SCANCODE_F3, false, 1800);
    controls.submitted(2800);
    auto *surface = SDL_CreateRGBSurfaceWithFormat(0,960,544,32,SDL_PIXELFORMAT_ARGB8888);
    require(surface!=nullptr, "overlay surface");
    auto *renderer = SDL_CreateSoftwareRenderer(surface);
    require(renderer!=nullptr, "overlay renderer");
    SDL_SetRenderDrawColor(renderer, 0,0,0,255);
    SDL_RenderClear(renderer);
    controls.draw(renderer, SDL_Rect{0,0,960,544});
    SDL_RenderPresent(renderer);
    require(static_cast<unsigned *>(surface->pixels)[68*960+124]==0xffedc38e, "controls border");
    SDL_DestroyRenderer(renderer);
    SDL_FreeSurface(surface);
#endif
}

void test_deferred_framebuffer() {
    using namespace vitarecomp;
    struct Fill final : DeferredImage {
        unsigned calls{};
        bool download(std::span<std::uint8_t> output) noexcept override {
            ++calls;
            std::fill(output.begin(), output.end(), 0x5a);
            return true;
        }
    };
    GuestMemory mem;
    DeferredWrites writes(mem);
    auto fast = mem.aot_fast_view();
    constexpr auto base = GuestMemory::kDefaultCdramBase;
    const auto id = mem.map_fixed(base, 12288, "deferred", MemBlockType::UserCdramRw);
    auto frame = std::make_shared<Fill>();
    auto publish = [&] { require(writes.publish(base, 8192, frame), "GPU publish"); };
    publish();
    require(!writes.publish(base + 1, 4096, frame) && !writes.publish(base + 4096, 8192, frame),
            "partial alias accepted");
    const auto other = mem.alloc_memblock("other", MemBlockType::UserCdramRw, 4096);
    require(mem.find_memblock(other)->base == base + 12288 && mem.is_mapped(base, 12288) &&
            frame->calls == 0, "deferred mapping was lost or read early");
    publish();
    require(fast.load32(base+4094) == 0x5a5a5a5au && frame->calls == 1, "cached AOT view read stale data");
    publish();
    fast.store16(base+4095, 0x1234);
    require(mem.read32(base+4094) == 0x5a12345a && frame->calls == 2, "partial AOT write lost pixels");
    publish();
    mem.zero_bytes(base+8, 12);
    require(mem.read8(base+7) == 0x5a && !mem.read32(base+16) && mem.read8(base+20) == 0x5a,
            "partial zero lost surrounding pixels");
    publish();
    std::array<std::uint8_t, 4> bytes{1,2,3,4};
    mem.write_bytes(base + 4094, bytes);
    require(mem.read32(base+4094) == 0x04030201 && mem.read8(base+4098)==0x5a, "partial bulk store");
    publish();
    mem.read_bytes(base + 4094, bytes);
    require(bytes[0]==0x5a && bytes[3]==0x5a && frame->calls==5, "cross-page bulk read");
    publish();
    require(*mem.host_ptr(base + 12) == 0x5a && frame->calls == 6, "direct pointer sync");
    publish();
    mem.zero_bytes(base, 8192);
    require(!mem.read8(base + 8191) && frame->calls == 6, "full clear downloaded obsolete pixels");
    publish();
    mem.free_memblock(id);
    mem.map_fixed(base, 12288, "reused", MemBlockType::UserCdramRw);
    require(!writes.lookup(base) && frame->calls == 6 && !fast.load32(base), "stale GPU mapping survived free");
    struct Unavailable final : DeferredImage {
        bool download(std::span<std::uint8_t>) noexcept override { return false; }
    };
    require(writes.publish(base,8192,std::make_shared<Unavailable>()), "publish unavailable frame");
    bool fault = false;
    try { fast.store8(base,1); } catch (const Error &) { fault = true; }
    require(fault && writes.lookup(base) && !mem.host_ptr(base), "failed download exposed stale pixels");
    std::array<std::uint8_t,8192> replacement{};
    replacement.back() = 7;
    mem.write_bytes(base,replacement);
    require(!writes.lookup(base) && fast.load8(base+8191) == 7, "full overwrite required an obsolete frame");
}

void test_guest_memory() {
    vitarecomp::GuestMemory mem;
    const std::int32_t uid = mem.alloc_memblock("test_blk", vitarecomp::MemBlockType::UserRw, 8192u);
    const auto *blk = mem.find_memblock(uid);
    require(blk != nullptr && blk->base >= 0x82000000u, "alloc_memblock failed");

    // Test page-straddling 32-bit write/read
    const std::uint32_t boundary = blk->base + 4094u;
    mem.write32(boundary, 0xDEADBEEFu);
    require(mem.read32(boundary) == 0xDEADBEEFu, "cross-page read32 mismatch");

    auto view = mem.aot_fast_view();
    view.store32(blk->base + 16u, 0x12345678u);
    require(view.load32(blk->base + 16u) == 0x12345678u, "AotFastView load/store mismatch");
    const auto next = blk->base + 8192u;
    mem.map_fixed(next, 4096, "adjacent", vitarecomp::MemBlockType::UserRw, true, false);
    std::vector<std::uint8_t> payload(4100, 0xBC), result(payload.size());
    payload.front() = 1;
    payload.back() = 2;
    mem.write_bytes(boundary, payload);
    mem.read_bytes(boundary, result);
    require(result == payload && mem.read8(next + 1) == 2, "bulk copy across allocations");
    mem.zero_bytes(boundary + 1, payload.size() - 2);
    mem.read_bytes(boundary, result);
    require(result.front() == 1 && result.back() == 2, "zero_bytes overran range");
    for (std::size_t i = 1; i + 1 < result.size(); ++i) require(result[i] == 0, "zero_bytes missed byte");
    mem.map_fixed(next + 4096, 4096, "protected", vitarecomp::MemBlockType::UserRw, false, false);
    bool fault = false;
    try { mem.write_bytes(next + 4095, payload); } catch (const vitarecomp::Error &) { fault = true; }
    require(fault && mem.read8(next + 4096) == 0, "bulk write ignored read-only page");
    fault = false;
    try { mem.zero_bytes(next + 4095, 2); } catch (const vitarecomp::Error &) { fault = true; }
    require(fault, "bulk clear ignored read-only page");
    fault = false;
    try { mem.read_bytes(next + 8191, result); } catch (const vitarecomp::Error &) { fault = true; }
    require(fault, "bulk read ignored missing page");
    require(mem.free_memblock(uid), "free_memblock failed");
}

void test_arm_and_thumb_decoder() {
    const auto movw = vitarecomp::decode_arm32(0x81000000u, 0xE3012345u);
    require(movw.kind == vitarecomp::ArmOpcodeKind::Movw && movw.rd == 2u && movw.imm == 0x1345u, "ARM MOVW decode failed");

    const auto mrc = vitarecomp::decode_arm32(0x81000004u, 0xEE1D3F50u); // mrc p15, 0, r3, c13, c0, 2
    require(mrc.kind == vitarecomp::ArmOpcodeKind::Mrc && mrc.rd == 3u && mrc.crn == 13u && mrc.opc2 == 2u, "ARM MRC TLS decode failed");

    // Thumb-2 BL: 0xF000 0xF802 -> target = pc + 4 + 4 = addr + 8
    const auto bl = vitarecomp::decode_thumb(0x81000100u, 0xF000u, 0xF802u);
    require(bl.kind == vitarecomp::ArmOpcodeKind::Bl && bl.is_call && bl.target_address == 0x81000108u, "Thumb-2 BL decode failed");

    const auto pld = vitarecomp::decode_thumb(0x811443F4u, 0xF891u, 0xF000u);
    require(pld.kind == vitarecomp::ArmOpcodeKind::Nop, "PLD must fall through without loading PC");
    require(vitarecomp::decode_thumb(0x811443F4u, 0xF891u, 0x2000u).kind == vitarecomp::ArmOpcodeKind::Ldrb,
            "PLD decoding must preserve ordinary byte loads");

    const auto strex = vitarecomp::decode_thumb(0x81000104u, 0xE840u, 0x4203u);
    require(strex.kind == vitarecomp::ArmOpcodeKind::Strex && strex.rn == 0 && strex.rd == 2 &&
            strex.rm == 4 && strex.imm == 12, "Thumb STREX value, status, or offset incorrect");

    const auto frame_counter_cvt = vitarecomp::decode_thumb(0x810CCAB4u, 0xEEB8u, 0x0B60u);
    require(frame_counter_cvt.kind == vitarecomp::ArmOpcodeKind::Vcvt && frame_counter_cvt.is_double &&
            frame_counter_cvt.rd == 0 && frame_counter_cvt.rm == 1,
            "VCVT.F64.U32 must decode its input as an S register");

    const auto store_lane = vitarecomp::decode_thumb(0x810CC9ECu, 0xF983u, 0x180Fu);
    require(store_lane.kind == vitarecomp::ArmOpcodeKind::Neon, "VST1.32 scalar lane decoding failed");
    vitarecomp::GuestMemory mem;
    constexpr std::uint32_t dest = 0x82000000u;
    mem.map_fixed(dest, 4096, "frame_clock", vitarecomp::MemBlockType::UserRw);
    auto fast = mem.aot_fast_view();
    vitarecomp::ArmContext ctx;
    ctx.gpr[3] = dest;
    for (const float rate : {60.0f, -1.0f}) {
        ctx.vfp.s[0] = rate;
        for (const auto opcode : {0xFFB41C00u, 0xFFB92401u, 0xEF011112u, 0xF983180Fu})
            vitarecomp::exec_neon(ctx, fast, opcode);
        require(std::bit_cast<float>(mem.read32(dest)) == std::max(rate, 0.0f),
                "Frame clock failed to store the positive frame rate");
    }

    // Thumb-16 PUSH {r4, lr} = 0xB510
    const auto push = vitarecomp::decode_thumb(0x81000108u, 0xB510u);
    require(push.kind == vitarecomp::ArmOpcodeKind::Stm && push.reg_list == ((1u << 4u) | (1u << 14u)), "Thumb PUSH decode failed");

    // Thumb-16 ADDS r4, #4 (0x3404), MOVS r0, #1 (0x2001), CMP r0, #0 (0x2800)
    const auto adds4 = vitarecomp::decode_thumb(0x8100010Au, 0x3404u);
    require(adds4.kind == vitarecomp::ArmOpcodeKind::Add && adds4.rd == 4u && adds4.rn == 4u && adds4.uses_imm && adds4.imm == 4u,
        "Thumb-16 ADDS #imm8 decode failed");
    const auto movs1 = vitarecomp::decode_thumb(0x8100010Cu, 0x2001u);
    require(movs1.kind == vitarecomp::ArmOpcodeKind::Mov && movs1.rd == 0u && movs1.uses_imm && movs1.imm == 1u,
        "Thumb-16 MOVS #imm8 decode failed");
    const auto cmp0 = vitarecomp::decode_thumb(0x8100010Eu, 0x2800u);
    require(cmp0.kind == vitarecomp::ArmOpcodeKind::Cmp && cmp0.rn == 0u && cmp0.uses_imm && cmp0.imm == 0u,
        "Thumb-16 CMP #imm8 decode failed");

    // Thumb-2 LDRSB.W r2, [r10, #0] = 0xF99A 0x2000
    const auto ldrsb = vitarecomp::decode_thumb(0x81000110u, 0xF99Au, 0x2000u);
    require(ldrsb.kind == vitarecomp::ArmOpcodeKind::Ldrsb && ldrsb.rd == 2u && ldrsb.rn == 10u && ldrsb.imm == 0u,
        "Thumb-2 LDRSB.W decode failed");

    // Thumb-2 VMOV d2, r2, r3 = 0xEC43 0x2B12
    const auto vmov64 = vitarecomp::decode_thumb(0x81000114u, 0xEC43u, 0x2B12u);
    require(vmov64.kind == vitarecomp::ArmOpcodeKind::VmovCore && vmov64.is_double && vmov64.vfp_scalar_lane &&
            !vmov64.vfp_to_arm && vmov64.rd == 2u && vmov64.rm == 2u && vmov64.rt2 == 3u,
        "Thumb-2 VMOV Dm, Rt, Rt2 decode failed");

    // Thumb-2 SSAT Rd, #16, Rn (the 5 Limited V encodings) + ASR shift + USAT + ARM32 SSAT/reg-shift
    for (const std::uint32_t raw : {0xF301010Fu, 0xF302010Fu, 0xF303010Fu, 0xF302020Fu, 0xF303020Fu}) {
        const auto ssat = vitarecomp::decode_thumb(0x81000120u, static_cast<std::uint16_t>(raw >> 16u),
                                                   static_cast<std::uint16_t>(raw & 0xFFFFu));
        require(ssat.kind == vitarecomp::ArmOpcodeKind::Ssat && ssat.imm == 16u &&
                ssat.shift_type == vitarecomp::ShiftType::Lsl && ssat.shift_amount == 0u,
                "Thumb-2 SSAT #16 decode failed");
    }
    const auto ssat_asr = vitarecomp::decode_thumb(0x81000124u, 0xF321u, 0x024Fu); // SSAT r2, #16, r1, ASR #1
    require(ssat_asr.kind == vitarecomp::ArmOpcodeKind::Ssat && ssat_asr.rd == 2u && ssat_asr.rm == 1u &&
            ssat_asr.imm == 16u && ssat_asr.shift_type == vitarecomp::ShiftType::Asr && ssat_asr.shift_amount == 1u,
            "Thumb-2 SSAT ASR decode failed");
    const auto usat_t = vitarecomp::decode_thumb(0x81000128u, 0xF380u, 0x0308u); // USAT r3, #8, r0
    require(usat_t.kind == vitarecomp::ArmOpcodeKind::Usat && usat_t.rd == 3u && usat_t.rm == 0u &&
            usat_t.imm == 8u, "Thumb-2 USAT decode failed");
    const auto ssat_arm = vitarecomp::decode_arm32(0x8100012Cu, 0xE6AF1012u); // SSAT r1, #16, r2
    require(ssat_arm.kind == vitarecomp::ArmOpcodeKind::Ssat && ssat_arm.rd == 1u && ssat_arm.rm == 2u &&
            ssat_arm.imm == 16u, "ARM32 SSAT decode failed");
    const auto add_reg_shift = vitarecomp::decode_arm32(0x81000130u, 0xE0810312u); // ADD r0, r1, r2, LSL r3
    require(add_reg_shift.kind == vitarecomp::ArmOpcodeKind::Add && add_reg_shift.uses_reg_shift &&
            add_reg_shift.rn == 1u && add_reg_shift.rm == 2u && add_reg_shift.rs == 3u,
            "ARM32 register-shifted ADD decode failed");
}

void test_vita_elf_and_tools() {
    const auto elf_bytes = build_synthetic_vita_elf();
    const auto elf = vitarecomp::VitaElfImage::from_bytes(elf_bytes, "synthetic_eboot.elf");
    vitarecomp::GuestMemory mem;
    elf.load_into(mem);
    const auto mod = elf.find_module_info(mem);
    require(mod.has_value() && mod->name == "DiabolikTest", "SceModuleInfo parse failed");

    const auto imports = elf.scan_imports(mem, *mod);
    require(imports.size() == 1u && imports[0].library == "SceLibKernel" && imports[0].nid == 0xB9D5EBDEu,
        "SceKernelLibStubTable import scan failed");

    const auto analysis = vitarecomp::analyze_program(elf, mem);
    require(analysis.functions.size() == 1u && analysis.functions[0].instructions.size() == 3u,
        "ProgramAnalysis failed to lift synthetic function");

    // Test CLI tools on disk in temp dir
    const auto tmp = std::filesystem::temp_directory_path() / "diabolik_test_cli";
    std::filesystem::create_directories(tmp);
    const auto elf_path = tmp / "test_eboot.elf";
    {
        std::ofstream out(elf_path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(elf_bytes.data()), static_cast<std::streamsize>(elf_bytes.size()));
    }
    const auto report_path = tmp / "report.json";
    const auto recomp_dir = tmp / "recomp_out";

    auto run_cmd = [](const std::string &cmd) -> int {
#if defined(_WIN32)
        return std::system(("\"" + cmd + "\"").c_str());
#else
        return std::system(cmd.c_str());
#endif
    };

    const std::string analyze_cmd = "\"" + std::string(VITARECOMP_ANALYZE_PATH) + "\" \"" + elf_path.string() +
                                    "\" \"" + report_path.string() + "\"";
    require(run_cmd(analyze_cmd) == 0, "vita_analyze CLI failed");
    require(std::filesystem::exists(tmp / "report_imports.csv"), "report_imports.csv missing");

    const std::string recomp_cmd = "\"" + std::string(VITARECOMP_RECOMP_PATH) + "\" \"" + elf_path.string() +
                                   "\" \"" + recomp_dir.string() + "\"";
    require(run_cmd(recomp_cmd) == 0, "vita_recomp CLI failed");
    require(std::filesystem::exists(recomp_dir / "unit_0000.cpp"), "unit_0000.cpp missing");
    require(std::filesystem::exists(recomp_dir / "recomp_manifest.cmake"), "recomp_manifest.cmake missing");

    std::filesystem::remove_all(tmp);
}

void test_guest_thread_startup() {
    constexpr std::uint32_t kParent = 0x81000001u;
    constexpr std::uint32_t kWorker = 0x81000021u;
    constexpr std::uint32_t kData = 0x81010000u;
    constexpr std::uint32_t kPayload = 0x12345678u;

    vitarecomp::Runtime rt;
    const auto threads = vitahle::register_all_hle_modules(rt, {});
    rt.memory().map_fixed(kData, 4096u, "thread_test", vitarecomp::MemBlockType::UserRw);
    rt.memory().write32(kData, kPayload);

    rt.register_function(kWorker, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        require(ctx.gpr[0] == 4u && ctx.gpr[1] != kData, "Thread argument was not copied");
        require(ctx.sp() % 8u == 0u && ctx.tpidrurw != 0u && ctx.tpidrurw != kData,
                "Thread context did not have its own aligned stack and TLS");
        require(rt.memory().read32(ctx.gpr[1]) == kPayload, "Thread argument bytes changed");
        rt.memory().write32(kData + 4u, ctx.gpr[1]);
        rt.memory().write32(kData + 8u, ctx.tpidrurw);
        const auto copied_arg = ctx.gpr[1];
        ctx.set_sp(ctx.sp() - 8u);
        rt.memory().write32(ctx.sp(), 0u);
        ctx.gpr[0] = rt.memory().read32(kData + 20u);
        ctx.gpr[1] = 1u;
        ctx.gpr[2] = 5u;
        ctx.gpr[3] = kData + 24u;
        rt.invoke_import("SceLibKernel", 0xE737B1DFu, ctx);
        require(ctx.gpr[0] == 0u && rt.memory().read32(kData + 24u) == 1u,
                "Worker did not receive the event pattern");
        ctx.gpr[1] = copied_arg;
        rt.memory().write32(kData + 12u, rt.memory().read32(ctx.gpr[1]));
        ctx.gpr[0] = 0u;
        rt.invoke_import("SceThreadmgrCoredumpTime", 0x0C8A38E1u, ctx);
    }, "thread_test_worker");

    rt.register_function(kParent, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        rt.invoke_import("SceSysmodule", 0x79A0160Au, ctx);
        require(ctx.gpr[0] == 0u, "Module load did not return SCE_OK");
        ctx.gpr[1] = kData + 28u;
        rt.invoke_import("SceNgs", 0x6CE8B36Fu, ctx);
        const auto bytes = rt.memory().read32(kData + 28u);
        require(ctx.gpr[0] == 0u && bytes > 0u && bytes + 16u <= 8192u,
                "NGS system workspace exceeds the audio initialization arena");
        ctx.gpr[2] = 0u;
        rt.invoke_import("SceLibKernel", 0x8516D040u, ctx);
        rt.memory().write32(kData + 20u, ctx.gpr[0]);
        ctx.gpr[1] = kWorker;
        ctx.gpr[3] = 4096u;
        rt.invoke_import("SceLibKernel", 0xC5C11EE7u, ctx);
        require(ctx.gpr[0] > 1u && ctx.gpr[0] < 0x80000000u, "Thread creation failed");
        require(rt.memory().read32(kData + 4u) == 0u, "Thread ran before StartThread");
        ctx.gpr[1] = 4u;
        ctx.gpr[2] = kData;
        ctx.gpr[4] = kPayload;
        rt.invoke_import("SceLibKernel", 0xF08DE149u, ctx);
        require(!rt.stopped() && ctx.gpr[0] == 0u && ctx.gpr[4] == kPayload,
                "Thread start changed the parent context");
        require(rt.memory().read32(kData + 4u) != 0u, "Thread callback did not run");
        rt.memory().write32(kData, 0u);
        ctx.gpr[0] = rt.memory().read32(kData + 20u);
        ctx.gpr[1] = 1u;
        rt.invoke_import("SceThreadmgr", 0xEC94DFF7u, ctx);
        for (int attempt = 0; attempt < 100 && rt.memory().read32(kData + 12u) == 0u; ++attempt) {
            ctx.gpr[0] = 1'000u;
            rt.invoke_import("SceLibKernel", 0x4B675D05u, ctx);
        }
        require(rt.memory().read32(kData + 12u) == kPayload, "Copied argument did not survive yielding");
        require(!rt.stopped(), "Guest thread exit stopped the parent");
        ctx.branch_exchange(ctx.lr());
    }, "thread_test_parent");

    vitarecomp::ArmContext ctx;
    ctx.tpidrurw = kData;
    vitahle::run_with_guest_threads(*threads, rt, kParent, ctx, 20u);
    require(rt.stop_reason() == "Guest returned to host sentinel", "Guest parent did not return normally");
    require(!rt.memory().is_mapped(rt.memory().read32(kData + 4u)), "Guest thread stack leaked");
    require(!rt.memory().is_mapped(rt.memory().read32(kData + 8u)), "Guest thread TLS leaked");
}

void test_vfs_fan_translation_override() {
    const auto tmp = std::filesystem::temp_directory_path() / "diabolik_test_vfs";
    const auto app = tmp / "app0";
    const auto patch = tmp / "patch";
    std::filesystem::create_directories(app / "data");
    std::filesystem::create_directories(patch / "data");
    {
        std::ofstream(app / "data" / "script.cpk") << "JP";
        std::ofstream(app / "data" / "movie.mp4") << "MOVIE";
        std::ofstream(patch / "data" / "script.cpk") << "EN";
    }
    vitarecomp::Runtime rt;
    rt.set_app_root(app);
    rt.set_patch_root(patch);

    vitahle::register_sce_iofilemgr(rt);
    constexpr std::uint32_t base = 0x81010000u;
    rt.memory().map_fixed(base, 4096u, "file_test", vitarecomp::MemBlockType::UserRw);
    const std::string path = "/data/movie.mp4";
    rt.memory().write_bytes(base, std::span(reinterpret_cast<const std::uint8_t *>(path.c_str()), path.size() + 1));
    vitarecomp::ArmContext io;
    io.set_sp(base + 256u);
    io.gpr[0] = base;
    io.gpr[1] = 1u;
    rt.invoke_import("SceLibKernel", 0x6C60AC61u, io);
    const auto file = io.gpr[0];
    require(file < 0x80000000u, "Device-less path did not resolve against app0");
    io.gpr[1] = base + 512u;
    io.gpr[2] = 2u;
    rt.memory().write64(io.sp(), 2u);
    rt.invoke_import("SceLibKernel", 0x52315AD7u, io);
    require(io.gpr[0] == 2u && rt.memory().read16(base + 512u) == 0x4956u,
            "Positioned read returned the wrong bytes");
    io.gpr[0] = file;
    rt.invoke_import("SceLibKernel", 0x713523E1u, io);
    require(io.gpr[0] == 2u && rt.memory().read16(base + 512u) == 0x4F4Du,
            "Positioned read changed the sequential file position");
    io.gpr[0] = file;
    rt.invoke_import("SceLibKernel", 0xC70B8886u, io);
    require(vitahle::resolve_vita_path(rt, "app0:data/script.cpk") == (patch / "data" / "script.cpk"),
        "Patch override did not supersede app0:");
    require(vitahle::resolve_vita_path(rt, "app0:data/movie.mp4") == (app / "data" / "movie.mp4"),
        "Unpatched file did not fall back to app0:");

    std::filesystem::remove_all(tmp);
}

void test_neon_matrix_and_misc() {
    vitarecomp::GuestMemory mem;
    constexpr std::uint32_t kBuf = 0x83000000u;
    mem.map_fixed(kBuf, 4096u, "neon_test", vitarecomp::MemBlockType::UserRw);
    auto fast = mem.aot_fast_view();
    vitarecomp::ArmContext ctx;

    // The HCA transform loads two interleaved streams and rewinds by
    // exactly 512 bytes after eight pairs of 32-byte loads.
    for (unsigned i = 0; i < 128; ++i) mem.write32(kBuf + i * 4, i + 1);
    ctx.gpr[1] = kBuf;
    for (unsigned n = 0; n < 8; ++n) {
        vitarecomp::exec_neon(ctx, fast, 0xF921838Du);
        vitarecomp::exec_neon(ctx, fast, 0xF921C38Du);
        for (unsigned i = 0; i < 4; ++i) {
            require(ctx.vfp.u32[16 + i] == 16 * n + 2 * i + 1 && ctx.vfp.u32[20 + i] == 16 * n + 2 * i + 2 &&
                    ctx.vfp.u32[24 + i] == 16 * n + 2 * i + 9 && ctx.vfp.u32[28 + i] == 16 * n + 2 * i + 10,
                    "VLD2.32 deinterleaving failed");
        }
    }
    require(ctx.gpr[1] == kBuf + 512, "VLD2.32 lost writeback");
    ctx.gpr[2] = kBuf + 512;
    vitarecomp::exec_neon(ctx, fast, 0xF902838Du);
    require(ctx.gpr[2] == kBuf + 544 && mem.read32(kBuf + 512) == 113 && mem.read32(kBuf + 540) == 120,
            "VST2.32 interleaving failed");

    // 1. VADD.F32 vs VSUB.F32 vs VMUL.F32 + D>=16 bitwise/float + MOD_IMM sign bit
    vitarecomp::exec_neon(ctx, fast, 0xEF874F10u); // VMOV.F32 D4, #1.0f
    require(std::fabs(ctx.vfp.s[8] - 1.0f) < 1e-6f && std::fabs(ctx.vfp.s[9] - 1.0f) < 1e-6f,
            "VMOV.F32 #1.0f expanded incorrectly");
    vitarecomp::exec_neon(ctx, fast, 0xFF875F10u); // VMOV.F32 D5, #-1.0f
    require(std::fabs(ctx.vfp.s[10] + 1.0f) < 1e-6f && std::fabs(ctx.vfp.s[11] + 1.0f) < 1e-6f,
            "VMOV.F32 #-1.0f expanded incorrectly");
    vitarecomp::exec_neon(ctx, fast, 0xFF803610u); // VMOV.I32 D3, #0x80000000
    require(ctx.vfp.u32[6] == 0x80000000u && ctx.vfp.u32[7] == 0x80000000u,
            "VMOV.I32 #0x80000000 failed");
    ctx.vfp.s[2] = 3.0f; ctx.vfp.s[3] = 5.0f; // D1
    ctx.vfp.s[4] = 2.0f; ctx.vfp.s[5] = 1.5f; // D2
    vitarecomp::exec_neon(ctx, fast, 0xEF010D02u); // VADD.F32 D0, D1, D2
    require(std::fabs(ctx.vfp.s[0] - 5.0f) < 1e-6f && std::fabs(ctx.vfp.s[1] - 6.5f) < 1e-6f,
            "VADD.F32 computed wrong sum");
    vitarecomp::exec_neon(ctx, fast, 0xEF210D02u); // VSUB.F32 D0, D1, D2
    require(std::fabs(ctx.vfp.s[0] - 1.0f) < 1e-6f && std::fabs(ctx.vfp.s[1] - 3.5f) < 1e-6f,
            "VSUB.F32 computed wrong difference");

    // 2. Matrix 4-row-dot sequence used in sub_810B5C52 (scalar VMUL/VMLA.F32 into Q8/Q9 + VADD.F32 into Q0)
    // Mat B col 0 = {2, 3, 4, 5} in D0,D1; rows in Q2,Q5,Q6,Q7
    ctx.vfp.s[0] = 2.0f; ctx.vfp.s[1] = 3.0f; ctx.vfp.s[2] = 4.0f; ctx.vfp.s[3] = 5.0f;
    for (int i = 0; i < 4; ++i) {
        ctx.vfp.s[8 + i] = static_cast<float>(i + 1);       // Q2 = {1,2,3,4}
        ctx.vfp.s[20 + i] = static_cast<float>(i + 1) * 10; // Q5 = {10,20,30,40}
        ctx.vfp.s[24 + i] = 100.0f;                         // Q6 = {100,...}
        ctx.vfp.s[28 + i] = 1.0f;                           // Q7 = {1,...}
    }
    vitarecomp::exec_neon(ctx, fast, 0xFFE40940u); // VMUL.F32 Q8, Q2, D0[0]
    vitarecomp::exec_neon(ctx, fast, 0xFFEA2960u); // VMUL.F32 Q9, Q5, D0[1]
    vitarecomp::exec_neon(ctx, fast, 0xFFEC0141u); // VMLA.F32 Q8, Q6, D1[0]
    vitarecomp::exec_neon(ctx, fast, 0xFFEE2161u); // VMLA.F32 Q9, Q7, D1[1]
    vitarecomp::exec_neon(ctx, fast, 0xEF000DE2u); // VADD.F32 Q0, Q8, Q9
    // Expected lane i: 2*(i+1) + 400 + 30*(i+1) + 5 = 405 + 32*(i+1)
    require(std::fabs(ctx.vfp.s[0] - 437.0f) < 1e-4f && std::fabs(ctx.vfp.s[3] - 533.0f) < 1e-4f,
            "Scalar NEON 4x4 matrix sequence failed");

    // 3. VLD1.32 {D21[]}, [R2], VBIT/VBIF with D=1, VCVT.S32.F32 -> VCVT.F32.S32, VTRN.32
    mem.write32(kBuf + 16u, 0x42280000u); // 42.0f
    ctx.gpr[2] = kBuf + 16u;
    vitarecomp::exec_neon(ctx, fast, 0xF9E25C8Fu); // VLD1.32 {D21[]}, [R2]
    require(std::fabs(ctx.vfp.s[42] - 42.0f) < 1e-6f && std::fabs(ctx.vfp.s[43] - 42.0f) < 1e-6f,
            "VLD1.32 replicate failed");
    ctx.vfp.s[2] = -3.7f; ctx.vfp.s[3] = 7.9f;
    vitarecomp::exec_neon(ctx, fast, 0xFFBB1701u); // VCVT.S32.F32 D1, D1
    require(static_cast<std::int32_t>(ctx.vfp.u32[2]) == -3 && static_cast<std::int32_t>(ctx.vfp.u32[3]) == 7,
            "VCVT.S32.F32 failed");
    vitarecomp::exec_neon(ctx, fast, 0xFFBB5601u); // VCVT.F32.S32 D5, D1
    require(std::fabs(ctx.vfp.s[10] + 3.0f) < 1e-6f && std::fabs(ctx.vfp.s[11] - 7.0f) < 1e-6f,
            "VCVT.F32.S32 failed");
    ctx.vfp.u32[4] = 0x11111111u; ctx.vfp.u32[5] = 0x22222222u; // D2
    ctx.vfp.u32[6] = 0x33333333u; ctx.vfp.u32[7] = 0x44444444u; // D3
    vitarecomp::exec_neon(ctx, fast, 0xFFBA2083u); // VTRN.32 D2, D3
    require(ctx.vfp.u32[4] == 0x11111111u && ctx.vfp.u32[5] == 0x33333333u &&
            ctx.vfp.u32[6] == 0x22222222u && ctx.vfp.u32[7] == 0x44444444u,
            "VTRN.32 D2, D3 failed");
    ctx.vfp.d[17] = 0xAAAAAAAA00000000ull; // Vd=17 (D17)
    ctx.vfp.d[5] = 0x123456789ABCDEF0ull;  // Vn=5
    ctx.vfp.d[6] = 0xFFFF0000FFFF0000ull;  // Vm=6 (mask)
    vitarecomp::exec_neon(ctx, fast, 0xFF751116u); // VBIF D17, D5, D6
    require(ctx.vfp.d[17] == 0xAAAA56780000DEF0ull, "VBIF with D=1 failed");

    // 4. VRECPS.F32 / VRSQRTS.F32 (U=0, opc=0xF, bit4=1) vs VMAX.F32 / VMIN.F32 (bit4=0)
    ctx.vfp.s[2] = 0.25f; ctx.vfp.s[3] = 2.0f; // D1
    ctx.vfp.s[4] = 4.0f;  ctx.vfp.s[5] = 1.0f; // D2
    vitarecomp::exec_neon(ctx, fast, 0xEF010F12u); // VRECPS.F32 D0, D1, D2 -> 2 - a*b = 1.0, 0.0
    require(std::fabs(ctx.vfp.s[0] - 1.0f) < 1e-6f && std::fabs(ctx.vfp.s[1] - 0.0f) < 1e-6f,
            "VRECPS.F32 failed");
    vitarecomp::exec_neon(ctx, fast, 0xEF210F12u); // VRSQRTS.F32 D0, D1, D2 -> (3 - a*b)*0.5 = 1.0, 0.5
    require(std::fabs(ctx.vfp.s[0] - 1.0f) < 1e-6f && std::fabs(ctx.vfp.s[1] - 0.5f) < 1e-6f,
            "VRSQRTS.F32 failed");
    vitarecomp::exec_neon(ctx, fast, 0xEF010F02u); // VMAX.F32 D0, D1, D2
    require(std::fabs(ctx.vfp.s[0] - 4.0f) < 1e-6f && std::fabs(ctx.vfp.s[1] - 2.0f) < 1e-6f,
            "VMAX.F32 failed");
    vitarecomp::exec_neon(ctx, fast, 0xEF210F02u); // VMIN.F32 D0, D1, D2
    require(std::fabs(ctx.vfp.s[0] - 0.25f) < 1e-6f && std::fabs(ctx.vfp.s[1] - 1.0f) < 1e-6f,
            "VMIN.F32 failed");

    // 5. VEXT.8 (U=0, b23=1, sz=3, bit4=0)
    ctx.vfp.u32[24] = 10u; ctx.vfp.u32[25] = 20u; ctx.vfp.u32[26] = 30u; ctx.vfp.u32[27] = 40u; // Q6 (D12,D13)
    vitarecomp::exec_neon(ctx, fast, 0xEFFCE84Cu); // VEXT.8 Q15, Q6, Q6, #8 -> {30, 40, 10, 20}
    require(ctx.vfp.u32[60] == 30u && ctx.vfp.u32[61] == 40u && ctx.vfp.u32[62] == 10u && ctx.vfp.u32[63] == 20u,
            "VEXT.8 Q15, Q6, Q6, #8 failed");
}

std::vector<std::uint8_t> build_synthetic_arm_thumb_elf() {
    constexpr std::uint32_t kSegOff = 0x100u;
    constexpr std::uint32_t kBase = 0x81000000u;
    constexpr std::uint32_t kSegSize = 0x200u;
    std::vector<std::uint8_t> elf(kSegOff + kSegSize, 0u);

    elf[0] = 0x7Fu; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 1u; elf[5] = 1u; elf[6] = 1u;
    push_u16(elf, 16u, vitarecomp::kElfTypeSceExec);
    push_u16(elf, 18u, vitarecomp::kElfMachineArm);
    push_u32(elf, 20u, 1u);
    push_u32(elf, 24u, 0x000000A0u); // e_entry -> seg 0 + 0xA0 (SceModuleInfo)
    push_u32(elf, 28u, 52u);
    push_u16(elf, 40u, 52u);
    push_u16(elf, 42u, 32u);
    push_u16(elf, 44u, 1u);

    push_u32(elf, 52u + 0u, vitarecomp::kPtLoad);
    push_u32(elf, 52u + 4u, kSegOff);
    push_u32(elf, 52u + 8u, kBase);
    push_u32(elf, 52u + 12u, kBase);
    push_u32(elf, 52u + 16u, kSegSize);
    push_u32(elf, 52u + 20u, kSegSize);
    push_u32(elf, 52u + 24u, 7u); // PF_R | PF_W | PF_X
    push_u32(elf, 52u + 28u, 0x1000u);

    // Thumb module_start @ 0x81000001:
    //   0x81000000: PUSH {r4, lr}
    //   0x81000002: MOVS r0, #7
    //   0x81000004: BL   0x81000040 (thumb_helper)
    //   0x81000008: MOV  r4, r0
    //   0x8100000A: MOVW r0, #0x0180 ; "synth_blk"
    //   0x8100000E: MOVT r0, #0x8100
    //   0x81000012: MOVW r1, #0xD060 ; MemBlockType::UserRw
    //   0x81000016: MOVT r1, #0x0C20
    //   0x8100001A: MOVW r2, #0x1000 ; 4096 bytes
    //   0x8100001E: MOVS r3, #0
    //   0x81000020: BL   0x81000080 (SceLibKernel::sceKernelAllocMemBlock stub)
    //   0x81000024: MOVW r1, #0x0190 ; result buffer
    //   0x81000028: MOVT r1, #0x8100
    //   0x8100002C: STR  r0, [r1, #0]
    //   0x8100002E: STR  r4, [r1, #4]
    //   0x81000030: MOV  r0, r4
    //   0x81000032: BL   0x81000090 (hookable Thumb leaf)
    //   0x81000036: POP  {r4, pc}
    push_u16(elf, kSegOff + 0x00u, 0xB510u);
    push_u16(elf, kSegOff + 0x02u, 0x2007u);
    push_u16(elf, kSegOff + 0x04u, 0xF000u);
    push_u16(elf, kSegOff + 0x06u, 0xF81Cu);
    push_u16(elf, kSegOff + 0x08u, 0x4604u);
    push_u16(elf, kSegOff + 0x0Au, 0xF240u);
    push_u16(elf, kSegOff + 0x0Cu, 0x1080u);
    push_u16(elf, kSegOff + 0x0Eu, 0xF2C8u);
    push_u16(elf, kSegOff + 0x10u, 0x1000u);
    push_u16(elf, kSegOff + 0x12u, 0xF24Du);
    push_u16(elf, kSegOff + 0x14u, 0x0160u);
    push_u16(elf, kSegOff + 0x16u, 0xF6C0u);
    push_u16(elf, kSegOff + 0x18u, 0x4120u);
    push_u16(elf, kSegOff + 0x1Au, 0xF241u);
    push_u16(elf, kSegOff + 0x1Cu, 0x0200u);
    push_u16(elf, kSegOff + 0x1Eu, 0x2300u);
    push_u16(elf, kSegOff + 0x20u, 0xF000u);
    push_u16(elf, kSegOff + 0x22u, 0xF82Eu);
    push_u16(elf, kSegOff + 0x24u, 0xF240u);
    push_u16(elf, kSegOff + 0x26u, 0x1190u);
    push_u16(elf, kSegOff + 0x28u, 0xF2C8u);
    push_u16(elf, kSegOff + 0x2Au, 0x1100u);
    push_u16(elf, kSegOff + 0x2Cu, 0x6008u);
    push_u16(elf, kSegOff + 0x2Eu, 0x604Cu);
    push_u16(elf, kSegOff + 0x30u, 0x4620u);
    push_u16(elf, kSegOff + 0x32u, 0xF000u);
    push_u16(elf, kSegOff + 0x34u, 0xF82Du);
    push_u16(elf, kSegOff + 0x36u, 0xBD10u);

    // Thumb thumb_helper @ 0x81000040:
    //   0x81000040: PUSH {r4, lr}
    //   0x81000042: CMP  r0, #7
    //   0x81000044: ITE  EQ
    //   0x81000046: ADDEQ r0, #3
    //   0x81000048: MOVNE r0, #99 (skipped)
    //   0x8100004A: BLX  0x81000060 (arm_helper)
    //   0x8100004E: POP  {r4, pc}
    push_u16(elf, kSegOff + 0x40u, 0xB510u);
    push_u16(elf, kSegOff + 0x42u, 0x2807u);
    push_u16(elf, kSegOff + 0x44u, 0xBF0Cu);
    push_u16(elf, kSegOff + 0x46u, 0x3003u);
    push_u16(elf, kSegOff + 0x48u, 0x2063u);
    push_u16(elf, kSegOff + 0x4Au, 0xF000u);
    push_u16(elf, kSegOff + 0x4Cu, 0xE80Au);
    push_u16(elf, kSegOff + 0x4Eu, 0xBD10u);

    // ARM32 arm_helper @ 0x81000060:
    //   0x81000060: MOV r1, #4
    //   0x81000064: MUL r2, r0, r1   (10 * 4 = 40)
    //   0x81000068: ADD r0, r2, #2   (42)
    //   0x8100006C: BX  lr
    push_u32(elf, kSegOff + 0x60u, 0xE3A01004u);
    push_u32(elf, kSegOff + 0x64u, 0xE0020190u);
    push_u32(elf, kSegOff + 0x68u, 0xE2820002u);
    push_u32(elf, kSegOff + 0x6Cu, 0xE12FFF1Eu);

    // Import stub @ 0x81000080
    push_u32(elf, kSegOff + 0x80u, 0xE12FFF1Eu);

    // Hookable Thumb leaf @ 0x81000090: BX lr
    push_u16(elf, kSegOff + 0x90u, 0x4770u);

    // SceModuleInfo @ 0x810000A0
    const std::size_t mi = kSegOff + 0xA0u;
    const char modname[] = "SynthHostProof";
    std::copy(std::begin(modname), std::end(modname), elf.begin() + mi + 4u);
    push_u32(elf, mi + 0x2Cu, kBase + 0x100u); // stub_top
    push_u32(elf, mi + 0x30u, kBase + 0x134u); // stub_end
    push_u32(elf, mi + 0x44u, kBase + 0x01u);  // module_start (Thumb)

    // SceKernelLibStubTable @ 0x81000100
    const std::size_t st = kSegOff + 0x100u;
    elf[st + 0x00u] = 0x34u;
    push_u16(elf, st + 0x06u, 1u);
    push_u32(elf, st + 0x10u, 0xCAFEBABEu);
    push_u32(elf, st + 0x14u, kBase + 0x140u);
    push_u32(elf, st + 0x1Cu, kBase + 0x150u);
    push_u32(elf, st + 0x20u, kBase + 0x154u);

    const char libname[] = "SceLibKernel";
    std::copy(std::begin(libname), std::end(libname), elf.begin() + kSegOff + 0x140u);
    push_u32(elf, kSegOff + 0x150u, 0xB9D5EBDEu); // sceKernelAllocMemBlock
    push_u32(elf, kSegOff + 0x154u, kBase + 0x80u);

    const char blkname[] = "synth_blk";
    std::copy(std::begin(blkname), std::end(blkname), elf.begin() + kSegOff + 0x180u);

    return elf;
}

void test_host_only_arm_thumb_execution() {
    const auto elf_bytes = build_synthetic_arm_thumb_elf();
    const auto elf = vitarecomp::VitaElfImage::from_bytes(elf_bytes, "synthetic_host_proof.elf");

    vitarecomp::Runtime rt;
    (void)vitahle::register_all_hle_modules(rt, {});
    elf.load_into(rt.memory());
    (void)elf.apply_relocations(rt.memory());
    (void)rt.bind_hle_variables(elf);

    require(rt.function_count() == 0u, "Host-only proof must start with zero registered guest functions");

    vitarecomp::ArmInterpreter interpreter;
    interpreter.register_import_stubs(elf, rt.memory());
    require(interpreter.has_import_stub(0x81000080u), "Import stub registration failed");

    const std::int32_t stack_uid = rt.memory().alloc_memblock(
        "synth_stack", vitarecomp::MemBlockType::UserRw, 64u * 1024u);
    const auto *stack_blk = rt.memory().find_memblock(stack_uid);
    require(stack_blk != nullptr, "Failed to allocate synthetic stack");

    vitarecomp::ArmContext ctx;
    ctx.set_sp(stack_blk->base + stack_blk->size - 16u);
    const std::uint32_t entry = elf.effective_entry(rt.memory());
    require(entry == 0x81000001u, "Effective entry did not preserve Thumb bit");

    // 1. Pure host-only execution with zero registered C++ functions.
    const auto res = interpreter.run(rt, ctx, entry);
    require(res.returned_to_sentinel && !rt.stopped(), "Host-only synthetic execution did not return cleanly");
    require(res.steps > 10u && res.steps < 1000u, "Unexpected interpreter step count");
    require(ctx.gpr[0] == 42u, "Thumb -> IT -> BLX ARM -> BX Thumb return value mismatch");
    require(rt.last_import() == "SceLibKernel:0xB9D5EBDE", "HLE import dispatch did not record SceLibKernel");

    const auto allocated_uid = static_cast<std::int32_t>(rt.memory().read32(0x81000190u));
    const auto helper_result = rt.memory().read32(0x81000194u);
    const auto *allocated_blk = rt.memory().find_memblock(allocated_uid);
    require(allocated_uid > 0 && allocated_blk != nullptr && allocated_blk->name == "synth_blk",
            "Interpreted guest call to sceKernelAllocMemBlock did not allocate memblock");
    require(helper_result == 42u, "Interpreted guest store to memory mismatch");

    // 2. Host-registered function override interoperates with interpreted Thumb code.
    rt.register_function(0x81000091u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &fn_ctx) {
        fn_ctx.gpr[0] += 100u;
        fn_ctx.branch_exchange(fn_ctx.lr());
    }, "synth_host_hook");

    vitarecomp::ArmContext ctx2;
    ctx2.set_sp(stack_blk->base + stack_blk->size - 16u);
    const auto res2 = interpreter.run(rt, ctx2, entry);
    require(res2.returned_to_sentinel && !rt.stopped() && ctx2.gpr[0] == 142u,
            "Host-registered function interop inside interpreted guest failed");

    // 3. Unmapped instruction fetch stops cleanly with diagnostic reason.
    vitarecomp::ArmContext bad_ctx;
    const auto bad_res = interpreter.run(rt, bad_ctx, 0x90000001u);
    require(!bad_res.returned_to_sentinel && rt.stopped(), "Unmapped fetch should stop runtime");
    require(rt.stop_reason().find("Unmapped instruction fetch") != std::string::npos,
            "Unexpected stop reason for unmapped fetch");
}

void test_runtime_interpreter_fallback_and_ssat() {
    // 1. Default Runtime (no fallback) retains AOT missing-function behavior and rejects uncompiled callbacks.
    {
        vitarecomp::Runtime aot_rt;
        require(!aot_rt.can_dispatch(0x81000001u), "Default runtime should not advertise uncompiled code");
        vitarecomp::ArmContext aot_ctx;
        aot_ctx.set_pc(0x81000000u);
        aot_ctx.thumb = true;
        aot_rt.dispatch_call(0x81000001u, aot_ctx);
        require(!aot_rt.stopped() && aot_ctx.pc() == 0x81000002u && aot_ctx.gpr[0] == 1u,
                "Default runtime did not retain AOT missing-fn fallback");
    }

    // 2. Opt-in Runtime fallback executes uncompiled calls, Thumb-2 SSAT/USAT, callbacks (qsort), and threads.
    const auto elf_bytes = build_synthetic_arm_thumb_elf();
    const auto elf = vitarecomp::VitaElfImage::from_bytes(elf_bytes, "synthetic_fallback.elf");

    vitarecomp::Runtime rt;
    const auto threads = vitahle::register_all_hle_modules(rt, {});
    elf.load_into(rt.memory());
    (void)elf.apply_relocations(rt.memory());
    (void)rt.bind_hle_variables(elf);

    // Map extra code page @ 0x81002000 for SSAT, USAT, wrapper->dispatch_fallback, thread, and qsort compar.
    rt.memory().map_fixed(0x81002000u, 4096u, "interp_extra", vitarecomp::MemBlockType::UserRw, true, true);
    auto &mem = rt.memory();

    // Thumb function @ 0x81002001: SSAT r0, #16, r0; BX lr
    mem.write16(0x81002000u, 0xF300u);
    mem.write16(0x81002002u, 0x000Fu);
    mem.write16(0x81002004u, 0x4770u);

    // Thumb function @ 0x81002011: USAT r0, #8, r0, ASR #1; BX lr
    mem.write16(0x81002010u, 0xF3A0u);
    mem.write16(0x81002012u, 0x0048u);
    mem.write16(0x81002014u, 0x4770u);

    // Thumb thread entry @ 0x81002021:
    //   0x81002020: LDR r1, [r1] (reads arg0 word)
    //   0x81002022: ADD r1, r1, #5
    //   0x81002024: LDR r2, =0x81002200
    //   0x81002026: STR r1, [r2]
    //   0x81002028: MOV r0, r1
    //   0x8100202A: BX  lr
    //   0x8100202C: .word 0x81002200
    mem.write16(0x81002020u, 0x6809u); // ldr r1, [r1]
    mem.write16(0x81002022u, 0x3105u); // adds r1, #5
    mem.write16(0x81002024u, 0x4A01u); // ldr r2, [pc, #4] -> 0x8100202C
    mem.write16(0x81002026u, 0x6011u); // str r1, [r2]
    mem.write16(0x81002028u, 0x4608u); // mov r0, r1
    mem.write16(0x8100202Au, 0x4770u); // bx lr
    mem.write32(0x8100202Cu, 0x81002200u);

    // Thumb qsort comparator @ 0x81002041: return *a - *b
    mem.write16(0x81002040u, 0x6800u); // ldr r0, [r0]
    mem.write16(0x81002042u, 0x6809u); // ldr r1, [r1]
    mem.write16(0x81002044u, 0x1A40u); // subs r0, r0, r1
    mem.write16(0x81002046u, 0x4770u); // bx lr

    // Thumb-2 TBB [pc, r0] at a 2-mod-4 address (0x81002052) so Align(PC,4) != PC+4!
    //   0x81002052: TBB [pc, r0] (0xE8DF 0xF000) -> table starts at 0x81002056
    //   0x81002056: .byte 2, 4 -> case 0 -> 0x8100205A, case 1 -> 0x8100205E
    //   0x81002058: NOP (padding)
    // Thumb mid-function redirect & fallback-through hook @ 0x81002052:
    //   0x81002052: TBB [pc, r0] -> 0x02, 0x04
    //   0x81002058: NOP
    //   0x8100205A: MOVS r0, #11; BX lr
    //   0x8100205E: MOVS r0, #22; BX lr
    mem.write16(0x81002052u, 0xE8DFu);
    mem.write16(0x81002054u, 0xF000u);
    mem.write16(0x81002056u, 0x0402u);
    mem.write16(0x81002058u, 0xBF00u);
    mem.write16(0x8100205Au, 0x200Bu);
    mem.write16(0x8100205Cu, 0x4770u);
    mem.write16(0x8100205Eu, 0x2016u);
    mem.write16(0x81002060u, 0x4770u);
    //   0x81002070: PUSH {r4, lr}; MOV r4, r0; CMP r4, #1; BNE 0x8100207E
    //   0x81002078: MOVS r0, #77; POP {r4, pc}   (hooked at 0x81002079)
    //   0x8100207E: MOVS r0, #99; POP {r4, pc}
    mem.write16(0x81002070u, 0xB510u);
    mem.write16(0x81002072u, 0x4604u);
    mem.write16(0x81002074u, 0x2C01u);
    mem.write16(0x81002076u, 0xD102u);
    mem.write16(0x81002078u, 0x204Du);
    mem.write16(0x8100207Au, 0xBD10u);
    mem.write16(0x8100207Cu, 0xBF00u);
    mem.write16(0x8100207Eu, 0x2063u);
    mem.write16(0x81002080u, 0xBD10u);

    // Thumb main driver @ 0x81002061:
    //   Calls 0x81002001 (wrapped by host -> dispatch_fallback), then creates/starts/waits thread @ 0x81002021,
    //   and returns thread result.
    vitarecomp::ArmInterpreter interpreter;
    interpreter.register_import_stubs(elf, mem);
    rt.set_fallback_interpreter(&interpreter, 0u);

    require(!rt.can_dispatch(0u) && !rt.can_dispatch(0xFFFFFFFEu) && !rt.can_dispatch(0x90000001u),
            "Invalid addresses must not be dispatchable");
    require(rt.can_dispatch(0x81002001u) && rt.can_dispatch(0x81000080u),
            "Fallback runtime should dispatch mapped guest code and import stubs");

    // Host wrapper calling original uncompiled SSAT function via dispatch_fallback.
    rt.register_function(0x81002001u, [](vitarecomp::Runtime &cb_rt, vitarecomp::ArmContext &cb_ctx) {
        cb_rt.dispatch_fallback(0x81002001u, cb_ctx);
        cb_ctx.gpr[0] += 1u;
    }, "ssat_plus_one_wrapper");

    const std::int32_t stack_uid = mem.alloc_memblock("fb_stack", vitarecomp::MemBlockType::UserRw, 64u * 1024u);
    const auto *stack_blk = mem.find_memblock(stack_uid);

    auto run_ssat = [&](std::int32_t input) -> std::int32_t {
        vitarecomp::ArmContext c;
        c.set_sp(stack_blk->base + stack_blk->size - 16u);
        c.gpr[0] = static_cast<std::uint32_t>(input);
        vitarecomp::run_guest_context(rt, 0x81002001u, c, 1000u);
        require(!rt.stopped(), "SSAT fallback run stopped unexpectedly");
        return static_cast<std::int32_t>(c.gpr[0]);
    };
    require(run_ssat(50000) == 32768, "SSAT positive clamp + wrapper failed");
    require(run_ssat(-50000) == -32767, "SSAT negative clamp + wrapper failed");
    require(run_ssat(123) == 124, "SSAT pass-through + wrapper failed");

    {
        vitarecomp::ArmContext tbb_ctx;
        tbb_ctx.set_sp(stack_blk->base + stack_blk->size - 16u);
        tbb_ctx.gpr[0] = 0u;
        vitarecomp::run_guest_context(rt, 0x81002053u, tbb_ctx, 1000u);
        require(!rt.stopped() && tbb_ctx.gpr[0] == 11u, "TBB 2-mod-4 case 0 failed");
        tbb_ctx.gpr[0] = 1u;
        vitarecomp::run_guest_context(rt, 0x81002053u, tbb_ctx, 1000u);
        require(!rt.stopped() && tbb_ctx.gpr[0] == 22u, "TBB 2-mod-4 case 1 failed");
    }

    {
        mem.write32(0x81002230u, 0u);
        rt.register_function(0x81002079u, [](vitarecomp::Runtime &h_rt, vitarecomp::ArmContext &h_ctx) {
            if (h_rt.memory().read32(0x81002230u) != 0u) {
                h_ctx.branch_exchange(0x8100207Fu);
                return;
            }
            h_rt.dispatch_fallback(0x81002079u, h_ctx);
        }, "mid_fn_redirect_hook");

        vitarecomp::ArmContext mctx;
        mctx.set_sp(stack_blk->base + stack_blk->size - 16u);
        mctx.gpr[0] = 1u;
        vitarecomp::run_guest_context(rt, 0x81002071u, mctx, 1000u);
        require(!rt.stopped() && mctx.gpr[0] == 77u, "Mid-function fallback-through failed");

        mem.write32(0x81002230u, 1u);
        mctx.set_sp(stack_blk->base + stack_blk->size - 16u);
        mctx.gpr[0] = 1u;
        vitarecomp::run_guest_context(rt, 0x81002071u, mctx, 1000u);
        require(!rt.stopped() && mctx.gpr[0] == 99u, "Mid-function redirect failed");
    }

    {
        vitarecomp::ArmContext c;
        c.set_sp(stack_blk->base + stack_blk->size - 16u);
        c.gpr[0] = 1000u; // 1000 >> 1 = 500 -> USAT #8 = 255
        vitarecomp::run_guest_context(rt, 0x81002011u, c, 1000u);
        require(!rt.stopped() && c.gpr[0] == 255u, "USAT ASR positive clamp failed");

        c.gpr[0] = static_cast<std::uint32_t>(-10);
        vitarecomp::run_guest_context(rt, 0x81002011u, c, 1000u);
        require(!rt.stopped() && c.gpr[0] == 0u, "USAT negative clamp failed");
    }

    // Callback via HLE SceLibc::qsort
    {
        constexpr std::uint32_t kArr = 0x81002300u;
        mem.write32(kArr + 0u, 30u);
        mem.write32(kArr + 4u, 10u);
        mem.write32(kArr + 8u, 20u);
        vitarecomp::ArmContext qctx;
        qctx.set_sp(stack_blk->base + stack_blk->size - 16u);
        qctx.gpr[0] = kArr;
        qctx.gpr[1] = 3u;
        qctx.gpr[2] = 4u;
        qctx.gpr[3] = 0x81002041u;
        rt.invoke_import("SceLibc", 0xA7CBE4A6u, qctx); // qsort
        require(!rt.stopped() && mem.read32(kArr) == 10u && mem.read32(kArr + 4u) == 20u &&
                mem.read32(kArr + 8u) == 30u, "HLE qsort callback via interpreter fallback failed");
    }

    // Cooperative guest thread via run_with_guest_threads + SceThreadmgr
    mem.write32(0x81002210u, 37u); // thread arg
    mem.write32(0x81002220u, 'T'); // thread name "T"
    rt.register_function(0x81002101u, [](vitarecomp::Runtime &t_rt, vitarecomp::ArmContext &t_ctx) {
        // Create and start guest thread @ 0x81002021, then wait for it and exit cleanly.
        vitarecomp::ArmContext kctx;
        kctx.set_sp(t_ctx.sp() - 32u);
        kctx.gpr[0] = 0x81002220u; // name
        kctx.gpr[1] = 0x81002021u; // entry (uncompiled Thumb!)
        kctx.gpr[2] = 0x100000A0u; // priority
        kctx.gpr[3] = 0x4000u;     // stack_size
        t_rt.memory().write32(kctx.sp(), 0u);
        t_rt.memory().write32(kctx.sp() + 4u, 0u);
        t_rt.memory().write32(kctx.sp() + 8u, 0u);
        t_rt.invoke_import("SceLibKernel", 0xC5C11EE7u, kctx); // sceKernelCreateThread
        const std::uint32_t thid = kctx.gpr[0];
        require(static_cast<std::int32_t>(thid) > 0, "sceKernelCreateThread failed in fallback test");

        kctx.gpr[0] = thid;
        kctx.gpr[1] = 4u;
        kctx.gpr[2] = 0x81002210u;
        t_rt.invoke_import("SceLibKernel", 0xF08DE149u, kctx); // sceKernelStartThread
        require(kctx.gpr[0] == 0u, "sceKernelStartThread failed in fallback test");

        kctx.gpr[0] = thid;
        kctx.gpr[1] = 0x81002214u;
        kctx.gpr[2] = 0u;
        t_rt.invoke_import("SceThreadmgr", 0xDDB395A9u, kctx); // sceKernelWaitThreadEnd
        require(kctx.gpr[0] == 0u, "sceKernelWaitThreadEnd failed in fallback test");

        t_ctx.gpr[0] = t_rt.memory().read32(0x81002200u);
        t_ctx.branch_exchange(t_ctx.lr());
    }, "fallback_thread_driver");

    vitarecomp::ArmContext main_ctx;
    main_ctx.set_sp(stack_blk->base + stack_blk->size - 16u);
    vitahle::run_with_guest_threads(*threads, rt, 0x81002101u, main_ctx, 10000u);
    require(main_ctx.gpr[0] == 42u && mem.read32(0x81002214u) == 42u,
            "Guest thread execution via interpreter fallback failed");
}

void test_lw_mutex_and_headless_script() {
    vitarecomp::Runtime rt;
    vitahle::HleConfig cfg;
    cfg.headless = true;
    auto threads = vitahle::register_all_hle_modules(rt, cfg);
    auto &mem = rt.memory();
    const std::int32_t code_uid = mem.alloc_memblock("lwm_code", vitarecomp::MemBlockType::UserRw, 64u * 1024u);
    const std::int32_t stack_uid = mem.alloc_memblock("lwm_stack", vitarecomp::MemBlockType::UserRw, 64u * 1024u);
    const auto *code_blk = mem.find_memblock(code_uid);
    const auto *stack_blk = mem.find_memblock(stack_uid);
    const std::uint32_t work = code_blk->base + 0x100u;
    const std::uint32_t trace = code_blk->base + 0x200u;
    mem.write32(trace, 0u);

    // Driver locks LwMutex on main thread, starts worker thread that tries to lock same LwMutex,
    // yields via sceKernelDelayThread, writes trace=1 BEFORE unlocking, then unlocks.
    // Worker must only observe trace==1 after main thread unlocks.
    rt.register_function(code_blk->base + 0x1001u, [](vitarecomp::Runtime &w_rt, vitarecomp::ArmContext &w_ctx) {
        const std::uint32_t w = w_rt.memory().read32(w_ctx.gpr[1]);
        vitarecomp::ArmContext lctx;
        lctx.gpr[0] = w;
        lctx.gpr[1] = 1u;
        w_rt.invoke_import("SceLibKernel", 0xA6A2C915u, lctx); // TryLock -> must fail while held
        require(lctx.gpr[0] == 0x80028185u, "TryLockLwMutex should fail while another thread holds it");
        lctx.gpr[0] = w;
        lctx.gpr[1] = 1u;
        lctx.gpr[2] = 0u;
        w_rt.invoke_import("SceLibKernel", 0x46E7BE7Bu, lctx); // LockLwMutex -> blocks until unlocked
        require(lctx.gpr[0] == 0u, "LockLwMutex failed");
        const std::uint32_t observed = w_rt.memory().read32(w + 0x100u);
        w_rt.memory().write32(w + 0x104u, observed);
        lctx.gpr[0] = w;
        lctx.gpr[1] = 1u;
        w_rt.invoke_import("SceLibKernel", 0x120AFC8Cu, lctx); // UnlockLwMutex2
        w_ctx.gpr[0] = observed;
        w_ctx.branch_exchange(w_ctx.lr());
    }, "lw_mutex_worker");

    rt.register_function(code_blk->base + 0x1101u, [](vitarecomp::Runtime &m_rt, vitarecomp::ArmContext &m_ctx) {
        const std::uint32_t w = m_ctx.gpr[0];
        vitarecomp::ArmContext kctx;
        kctx.gpr[0] = w;
        kctx.gpr[1] = 0u;
        kctx.gpr[2] = 2u; // recursive
        kctx.gpr[3] = 0u;
        m_rt.invoke_import("SceLibKernel", 0xDA6EC8EFu, kctx); // CreateLwMutex
        require(kctx.gpr[0] == 0u, "CreateLwMutex failed");

        kctx.gpr[0] = w;
        kctx.gpr[1] = 1u;
        kctx.gpr[2] = 0u;
        m_rt.invoke_import("SceLibKernel", 0x46E7BE7Bu, kctx); // Lock
        require(kctx.gpr[0] == 0u, "Main LockLwMutex failed");

        kctx.set_sp(m_ctx.sp() - 32u);
        kctx.gpr[0] = w + 0x80u;
        m_rt.memory().write32(w + 0x80u, 'L');
        kctx.gpr[1] = w + 0xF01u; // worker entry (work = base + 0x100 -> entry = base + 0x1001)
        kctx.gpr[2] = 0x100000A0u;
        kctx.gpr[3] = 0x4000u;
        m_rt.memory().write32(kctx.sp(), 0u);
        m_rt.memory().write32(kctx.sp() + 4u, 0u);
        m_rt.memory().write32(kctx.sp() + 8u, 0u);
        m_rt.invoke_import("SceLibKernel", 0xC5C11EE7u, kctx);
        const std::uint32_t thid = kctx.gpr[0];
        kctx.gpr[0] = thid;
        kctx.gpr[1] = 4u;
        m_rt.memory().write32(w + 0x90u, w);
        kctx.gpr[2] = w + 0x90u;
        m_rt.invoke_import("SceLibKernel", 0xF08DE149u, kctx);

        // Yield while holding LwMutex; worker must wait until we publish trace=1 and unlock.
        kctx.gpr[0] = 2000u;
        m_rt.invoke_import("SceLibKernel", 0x4B675D05u, kctx);
        m_rt.memory().write32(w + 0x100u, 1u);

        kctx.gpr[0] = w;
        kctx.gpr[1] = 1u;
        m_rt.invoke_import("SceLibKernel", 0x120AFC8Cu, kctx); // Unlock

        kctx.gpr[0] = thid;
        kctx.gpr[1] = 0u;
        kctx.gpr[2] = 0u;
        m_rt.invoke_import("SceThreadmgr", 0xDDB395A9u, kctx);
        m_rt.invoke_import("SceLibKernel", 0x244E76D2u, kctx); // DeleteLwMutex
        m_ctx.gpr[0] = m_rt.memory().read32(w + 0x104u);
        m_ctx.branch_exchange(m_ctx.lr());
    }, "lw_mutex_main");

    vitarecomp::ArmContext mctx;
    mctx.set_sp(stack_blk->base + stack_blk->size - 16u);
    mctx.gpr[0] = work;
    vitahle::run_with_guest_threads(*threads, rt, code_blk->base + 0x1101u, mctx, 1000u);
    require(mctx.gpr[0] == 1u, "Cooperative LwMutex failed to serialize threads");

    // Verify HeadlessScript parsing & conditional stepping
    const std::int32_t sc_uid = mem.map_fixed(0x8140E000u, 4096u, "scene_mem", vitarecomp::MemBlockType::UserRw, true, false);
    (void)sc_uid;
    mem.write32(vitahle::ChapterFade::scene_address, 0x00000A02u);
    auto script = vitahle::HeadlessScript::from_env("mode=0A02:1:C,scene=5:0:SNAP=snap.bmp,!dlg:0:EXIT");
    require(script.has_value() && script->size() == 3u, "HeadlessScript parse failed");
    vitahle::KeyboardInput kbd;
    kbd.headless = true;
    require(!script->tick(rt, kbd, 0u), "Step 0 should wait 1 frame");
    require(script->tick(rt, kbd, 0u) && kbd.sample(nullptr) == 0x2000u, "Step 0 should press C");
    bool snapped = false;
    require(script->tick(rt, kbd, 5u, [&](const std::filesystem::path &p) { snapped = (p == "snap.bmp"); }) && snapped,
            "Step 1 should trigger SNAP");
    require(script->tick(rt, kbd, 5u) && rt.stopped(), "Step 2 should stop runtime on EXIT");
}

} // namespace

int main() {
    try {
        test_guest_memory();
        test_deferred_framebuffer();
        test_keyboard_input();
#ifdef VITAHLE_HAS_SDL2
        test_name_input();
        test_virtual_desktop();
#endif
        test_save_dialog();
        test_chapter_atlas();
        test_english_ui();
        test_chapter_fade();
        test_gxm_textures();
        test_gpu_framebuffer();
        test_gpu_feedback();
        test_video_texture();
        test_audio_pacing();
        test_audio_output();
        test_arm_and_thumb_decoder();
        test_vita_elf_and_tools();
        test_guest_thread_startup();
        test_vfs_fan_translation_override();
        test_neon_matrix_and_misc();
        test_host_only_arm_thumb_execution();
        test_runtime_interpreter_fallback_and_ssat();
        test_lw_mutex_and_headless_script();
        std::cout << "All VitaRecomp tests passed!\n";
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << "Test failed: " << ex.what() << "\n";
        return 1;
    }
}
