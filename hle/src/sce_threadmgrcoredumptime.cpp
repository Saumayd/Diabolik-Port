#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_threadmgrcoredumptime(vitarecomp::Runtime &runtime) {
    // SceThreadmgrCoredumpTime stubs
    runtime.register_hle("SceThreadmgrCoredumpTime", 0x0C8A38E1u,
                         [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                             exit_guest_thread(rt, static_cast<std::int32_t>(ctx.gpr[0]));
                         });
}

} // namespace vitahle
