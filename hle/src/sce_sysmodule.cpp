#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_sysmodule(vitarecomp::Runtime &runtime) {
    // sceSysmoduleUnloadModule(handle)
    runtime.register_hle("SceSysmodule", 0x31D87805u,
                         [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSysmoduleIsLoaded(module_id) -> 0 (not loaded)
    runtime.register_hle("SceSysmodule", 0x53099B7Au,
                         [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
                             ctx.gpr[0] = 0u;
                         });
    // sceSysmoduleLoadModule(module_id) returns a status code
    runtime.register_hle("SceSysmodule", 0x79A0160Au,
                         [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
}

} // namespace vitahle
