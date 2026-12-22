#include "vitahle/hle_runtime.hpp"

#include <chrono>

namespace vitahle {

void register_sce_rtcuser(vitarecomp::Runtime &runtime) {
    // SceRtcUser real-time clock implementations (tick is microseconds since 0001-01-01)
    static const auto kStartTime = std::chrono::steady_clock::now();
    constexpr std::uint64_t kRtcBaseTickUs = 63550000000000000ull;

    runtime.register_hle("SceRtcUser", 0x0572EDDCu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t out = ctx.gpr[0];
        if (out != 0u && rt.memory().is_mapped(out, 16u)) {
            rt.memory().write16(out + 0u, 2026u);
            rt.memory().write16(out + 2u, 12u);
            rt.memory().write16(out + 4u, 8u);
            rt.memory().write16(out + 6u, 12u);
            rt.memory().write16(out + 8u, 0u);
            rt.memory().write16(out + 10u, 0u);
            rt.memory().write32(out + 12u, 0u);
        }
        ctx.gpr[0] = 0u; // sceRtcGetCurrentClockLocalTime
    });
    runtime.register_hle("SceRtcUser", 0x23F79274u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceRtcGetCurrentTick(SceRtcTick *tick)
        const std::uint32_t out = ctx.gpr[0];
        if (out != 0u && rt.memory().is_mapped(out, 8u)) {
            const auto elapsed_us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - kStartTime).count());
            rt.memory().write64(out, kRtcBaseTickUs + elapsed_us);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceRtcUser", 0x2F3531EBu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 2u; }); // sceRtcGetDayOfWeek
}

} // namespace vitahle
