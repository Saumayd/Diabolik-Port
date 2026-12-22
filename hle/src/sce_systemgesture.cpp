#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_systemgesture(vitarecomp::Runtime &runtime) {
    // sceSystemGestureGetTouchEventsCount(recognizer, *count)
    runtime.register_hle("SceSystemGesture", 0x13AD2218u,
                         [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                             const std::uint32_t out = ctx.gpr[1];
                             if (out != 0u && rt.memory().is_mapped(out, 4u)) {
                                 rt.memory().write32(out, 0u);
                             }
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSystemGestureGetPrimitiveTouchEventByPrimitiveID(recognizer, id, *event)
    runtime.register_hle("SceSystemGesture", 0x480564C9u,
                         [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                             const std::uint32_t out = ctx.gpr[2];
                             if (out != 0u && rt.memory().is_mapped(out, 4u)) {
                                 rt.memory().write32(out, 0u);
                             }
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSystemGestureInitializePrimitiveTouchRecognizer(recognizer, type, param)
    runtime.register_hle("SceSystemGesture", 0x6078A08Bu,
                         [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSystemGestureGetTouchEventByIndex(recognizer, index, *event)
    runtime.register_hle("SceSystemGesture", 0x74724147u,
                         [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                             const std::uint32_t out = ctx.gpr[2];
                             if (out != 0u && rt.memory().is_mapped(out, 4u)) {
                                 rt.memory().write32(out, 0u);
                             }
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSystemGestureUpdateTouchRecognizer(recognizer, touches, count)
    runtime.register_hle("SceSystemGesture", 0x851FB144u,
                         [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSystemGestureCreateTouchRecognizer(type, *recognizer)
    runtime.register_hle("SceSystemGesture", 0xC3367370u,
                         [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                             const std::uint32_t out = ctx.gpr[1];
                             if (out != 0u && rt.memory().is_mapped(out, 4u)) {
                                 rt.memory().write32(out, 1u); // fake recognizer handle
                             }
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
    // sceSystemGestureUpdatePrimitiveTouchRecognizer(recognizer, touches, count)
    runtime.register_hle("SceSystemGesture", 0xDF4C665Au,
                         [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
}

} // namespace vitahle
