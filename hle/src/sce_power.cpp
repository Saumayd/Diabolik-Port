#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_power(vitarecomp::Runtime &runtime) {
    // scePowerSetConfigurationMode(mode)
    runtime.register_hle("ScePower", 0x3CE187B6u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // SCE_OK
    });
}

} // namespace vitahle
