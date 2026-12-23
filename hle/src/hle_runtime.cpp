#include "vitahle/hle_runtime.hpp"
#include "limited_english.hpp"
#include "gxm_gpu.hpp"
#include <cstdlib>

namespace vitahle {

std::shared_ptr<GuestThreads> register_all_hle_modules(vitarecomp::Runtime &runtime, const HleConfig &config) {
    if (!config.app_root.empty()) runtime.set_app_root(config.app_root);
    if (!config.patch_root.empty()) runtime.set_patch_root(config.patch_root);
    if (!config.savedata_root.empty()) runtime.set_savedata_root(config.savedata_root);

    auto threads = register_sce_kernel(runtime);
    register_sce_libc_and_libm(runtime);
    std::shared_ptr<LimitedEnglish> english;
    const auto *language = std::getenv("DIABOLIK_ENGLISH");
    if (config.title_id == "PCSG00272" && (!language || std::string_view(language) != "0")) {
        english = std::make_shared<LimitedEnglish>();
        english->load(resolve_vita_path(runtime, "app0:data/GAME.cpk"));
        if (english->empty()) english.reset();
    }
    register_sce_iofilemgr(runtime, english);
    auto shared = config.title_id == "PCSG00272" ? std::make_shared<gxm::SharedGpu>() : nullptr;
    register_sce_gxm(runtime, config.title_id, shared);
    auto keyboard = std::make_shared<KeyboardInput>();
    keyboard->headless = config.headless;
    register_sce_display(runtime, threads, keyboard, english != nullptr, shared);
    register_sce_ctrl_touch(runtime, keyboard);
    register_sce_audio_av(runtime, threads);
    register_sce_power(runtime);
    register_sce_apputil(runtime);
    register_sce_sysmodule(runtime);
    register_sce_systemgesture(runtime);
    register_sce_commondialog(runtime, keyboard);
    register_sce_fios2(runtime);
    register_sce_motion(runtime);
    register_sce_nptrophy(runtime);
    register_sce_rtcuser(runtime);
    register_sce_screenshot(runtime);
    register_sce_videodecuser(runtime, shared);
    register_sce_threadmgrcoredumptime(runtime);
    return threads;
}

} // namespace vitahle
