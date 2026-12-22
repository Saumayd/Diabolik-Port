#include "vitahle/hle_runtime.hpp"

namespace vitahle {

void register_sce_fios2(vitarecomp::Runtime &runtime) {
    // SceFios2 file system overlay (rePatch support)
    runtime.register_hle("SceFios2", 0x233B070Cu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFileExistsSync
    runtime.register_hle("SceFios2", 0x27AE468Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosOverlayAdd
    runtime.register_hle("SceFios2", 0x2904B539u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosTerminate
    runtime.register_hle("SceFios2", 0x45182328u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFHCloseSync
    runtime.register_hle("SceFios2", 0x726E01BEu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosDirectoryExistsSync
    runtime.register_hle("SceFios2", 0x76945919u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFHReadSync
    runtime.register_hle("SceFios2", 0x774C2C05u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosInitialize
    runtime.register_hle("SceFios2", 0x789215C3u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFileGetSizeSync
    runtime.register_hle("SceFios2", 0x984024E5u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFHWriteSync
    runtime.register_hle("SceFios2", 0xA75F3C4Au, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFHSeek
    runtime.register_hle("SceFios2", 0xACBAF3E0u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosStatSync
    runtime.register_hle("SceFios2", 0xC3E7C3DBu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 1u; }); // sceFiosFHOpenSync -> fake handle 1
    runtime.register_hle("SceFios2", 0xE037B076u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosDirectoryCreateSync
    runtime.register_hle("SceFios2", 0xF8BEAC88u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosFHStatSync
}

} // namespace vitahle
