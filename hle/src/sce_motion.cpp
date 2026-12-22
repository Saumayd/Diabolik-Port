#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_motion(vitarecomp::Runtime &runtime) {
    // SceMotion motion sensor stubs
    runtime.register_hle("SceMotion", 0x0FD2CDA2u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceMotionReset
    runtime.register_hle("SceMotion", 0x122A79F8u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceMotionMagnetometerOn
    runtime.register_hle("SceMotion", 0x28034AC9u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceMotionStartSampling
    runtime.register_hle("SceMotion", 0xAF32CB1Du, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceMotionStopSampling
    runtime.register_hle("SceMotion", 0xBDB32767u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceMotionGetState
    runtime.register_hle("SceMotion", 0xC1A7395Au, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceMotionMagnetometerOff
}

} // namespace vitahle
