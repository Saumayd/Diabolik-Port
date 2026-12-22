#pragma once

#include "../hle/src/audio_queue.hpp"
#include "vitahle/hle_runtime.hpp"
#include "vitarecomp/runtime.hpp"

#include <bit>
#include <stdexcept>

inline void test_audio_pacing() {
    const auto check = [](bool ok, const char *message) {
        if (!ok) throw std::runtime_error(message);
    };
    vitahle::AudioQueue queue;
    queue.configure(48000, 256, 512);
    check(queue.target == 11 && queue.delay(9 * 1024, 1024, 5333) == 0 &&
          queue.delay(10 * 1024, 1024, 5333) == 5333 &&
          queue.delay(11 * 1024, 1024, 5333) == 10666, "audio refill or backlog pacing");
    queue.observe(48000, 256, true);
    check(queue.empty == 1 && queue.target == 15, "audio starvation adaptation");
    for (unsigned i = 0; i < 5 * 48000 / 256; ++i) queue.observe(48000, 256, false);
    check(queue.target == 14, "stable audio queue did not reduce latency");
    vitahle::AudioQueue small;
    small.configure(48000, 8, 512);
    check(small.target >= 128 && small.delay(127 * 32, 32, 166) > 500,
          "short PCM blocks cannot prefill the device or pace the guest");

    vitarecomp::Runtime rt;
    vitahle::register_sce_audio_av(rt, {});
    auto &mem = rt.memory();
    constexpr unsigned base = 0x81010000, pcm = base + 128, out = base + 2048;
    mem.map_fixed(base, 4096, "audio_step", vitarecomp::MemBlockType::UserRw);
    vitarecomp::ArmContext ctx{};
    ctx.set_sp(base + 4096);
    auto call = [&](unsigned nid, unsigned b = 0, unsigned c = 0, unsigned d = 0) {
        ctx.gpr[0] = 1;
        ctx.gpr[1] = b;
        ctx.gpr[2] = c;
        ctx.gpr[3] = d;
        rt.invoke_import("SceNgs", nid, ctx);
        check(ctx.gpr[0] == 0, "audio step import failed");
    };
    call(0xAB6BEF8F, 0, 0, base);
    const auto p = mem.read32(base);
    mem.write32(p, 0x1015ce6);
    mem.write32(p + 4, 84);
    mem.write32(p + 56, std::bit_cast<unsigned>(48000.f));
    mem.write32(p + 60, std::bit_cast<unsigned>(3.f));
    mem.write32(p + 76, 1); // mono
    // The first 3x step consumes both one-frame descriptors plus the
    // first frame of the third. The last step stops at the end of PCM.
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned desc = p + 8 + 12 * i;
        mem.write32(desc, pcm + 2 * i);
        mem.write32(desc + 4, i == 2 ? 6 : 2);
        mem.write16(desc + 10, i == 2 ? 0xffff : i + 1);
    }
    for (unsigned i = 0; i < 5; ++i) mem.write16(pcm + 2 * i, 100 + i);
    rt.register_function(0x81001001, [](auto &runtime, auto &context) {
        auto &m = runtime.memory();
        const auto arg = context.gpr[0], user = m.read32(arg + 24);
        m.write32(user, m.read32(user) * 10 + m.read32(arg + 16) + 1);
    }, "audio_step_refill");
    call(0x3D46D8A7);
    call(0x24E909A8, 0, 0x81001001, base + 32);
    call(0xFA0A0F34);
    call(0x684F080C);
    call(0xC9B8C0B4, 1, out, 1024);
    check(mem.read32(out) == 0x00640064 && mem.read32(out + 4) == 0x00670067 &&
          !mem.read32(out + 8), "fast PCM skipped a valid sample");
    check(mem.read32(base + 32) == 123, "missing or out-of-order PCM refill");
    call(0xC9B8C0B4, 0, base + 48, 24);
    check(mem.read32(base + 56) == 2 && mem.read32(base + 60) == 10,
          "fast PCM position advanced past the last sample");

    // Pause from the refill itself, after one of three source frames.
    // Resuming has to finish the same step before playing the next sample.
    rt.register_function(0x81001005, [](auto &runtime, auto &context) {
        auto &m = runtime.memory();
        const auto arg = context.gpr[0];
        if (!m.read32(arg + 16)) {
            context.gpr[0] = m.read32(arg + 4);
            runtime.invoke_import("SceNgs", 0xD7786E99, context);
        }
    }, "audio_pause_refill");
    call(0x24E909A8, 0, 0x81001005);
    call(0xFA0A0F34);
    call(0x684F080C);
    call(0xC9B8C0B4, 1, out, 1024);
    check(mem.read32(out) == 0x00640064 && !mem.read32(out + 4), "refill pause was ignored");
    call(0x54CFB981);
    call(0x684F080C);
    call(0xC9B8C0B4, 1, out, 1024);
    check(mem.read32(out) == 0x00670067 && !mem.read32(out + 4), "resume lost a partial PCM step");

    // Keep the last complete stereo pair before an unmapped page. Map the
    // adjacent page separately and verify an unaligned pair spanning both.
    call(0x24E909A8);
    constexpr unsigned boundary = base + 4096;
    mem.write32(p + 8, boundary - 5);
    mem.write32(p + 12, 8);
    mem.write16(p + 18, 0xffff);
    mem.write32(p + 60, std::bit_cast<unsigned>(1.f));
    mem.write32(p + 76, 2);
    mem.write32(boundary - 5, 0x12345678);
    call(0xFA0A0F34);
    call(0x684F080C);
    call(0xC9B8C0B4, 1, out, 1024);
    check(mem.read32(out) == 0x12345678 && !mem.read32(out + 4), "lost valid PCM prefix");
    mem.map_fixed(boundary, 4096, "pcm_next_page", vitarecomp::MemBlockType::UserRw);
    mem.write32(boundary - 1, 0x87654321);
    call(0xFA0A0F34);
    call(0x684F080C);
    call(0xC9B8C0B4, 1, out, 1024);
    check(mem.read32(out + 4) == 0x87654321 && !mem.read32(out + 8), "cross-page PCM sample");

    auto remove_patch = [&](unsigned handle) {
        ctx.gpr[0] = handle;
        rt.invoke_import("SceNgs", 0xD0C9AE5A, ctx);
    };
    for (unsigned i = 0; i < 32; ++i) {
        call(0xD668B49C, base + 80);
        const auto handle = mem.read32(base + 80);
        check(mem.is_mapped(handle, 128), "missing routing patch");
        remove_patch(handle);
        check(!mem.is_mapped(handle, 128), "removed routing patch leaked a guest page");
    }
    call(0xD668B49C, base + 80);
    const auto handle = mem.read32(base + 80);
    const auto uid = mem.find_memblock_by_addr(handle)->uid;
    check(mem.free_memblock(uid), "patch fixture free failed");
    mem.map_fixed(handle, 4096, "other", vitarecomp::MemBlockType::UserRw);
    remove_patch(handle);
    remove_patch(p);
    check(mem.is_mapped(handle, 4096) && mem.is_mapped(p, 84), "route removal freed unrelated memory");
}
