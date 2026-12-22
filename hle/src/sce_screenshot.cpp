#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_screenshot(vitarecomp::Runtime &runtime) {
    // SceScreenShot screenshot stubs
    runtime.register_hle("SceScreenShot", 0x05DB59C7u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceScreenShotSetParam
    runtime.register_hle("SceScreenShot", 0x50AE9FF9u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceScreenShotDisable
    runtime.register_hle("SceScreenShot", 0x7061665Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceScreenShotSetOverlayImage
    runtime.register_hle("SceScreenShot", 0x76E674D1u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceScreenShotEnable
}

} // namespace vitahle
