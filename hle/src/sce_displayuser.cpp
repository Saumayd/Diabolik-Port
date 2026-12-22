#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_displayuser(vitarecomp::Runtime &runtime) {
    // SceDisplayUser frame buffer stub
    runtime.register_hle("SceDisplayUser", 0x7A410B64u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceDisplaySetFrameBuf
    });
}

} // namespace vitahle
