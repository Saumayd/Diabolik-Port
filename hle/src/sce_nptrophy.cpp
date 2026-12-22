#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_nptrophy(vitarecomp::Runtime &runtime) {
    // SceNpTrophy trophy system stubs
    runtime.register_hle("SceNpTrophy", 0x34516838u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceNpTrophyInit
    runtime.register_hle("SceNpTrophy", 0x4EBC6977u, [](auto &rt, auto &ctx) {
        const auto out = ctx.gpr[0];
        if (!out || !rt.memory().is_mapped(out, 4u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        rt.memory().write32(out, 1u);
        ctx.gpr[0] = 0;
    }); // sceNpTrophyCreateHandle
    runtime.register_hle("SceNpTrophy", 0x56F5CBA5u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceNpTrophyDestroyContext
    runtime.register_hle("SceNpTrophy", 0xB397AA24u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceNpTrophyUnlockTrophy
    runtime.register_hle("SceNpTrophy", 0xBFE0F28Fu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceNpTrophyTerm
    runtime.register_hle("SceNpTrophy", 0xC49FD33Fu, [](auto &rt, auto &ctx) {
        const auto out = ctx.gpr[0];
        if (!out || !rt.memory().is_mapped(out, 4u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        rt.memory().write32(out, 1u);
        ctx.gpr[0] = 0;
    }); // sceNpTrophyCreateContext
    runtime.register_hle("SceNpTrophy", 0xFF142071u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceNpTrophyDestroyHandle
}

} // namespace vitahle
