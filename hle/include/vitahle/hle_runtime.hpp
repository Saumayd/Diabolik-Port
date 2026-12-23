#pragma once

#include "vitarecomp/runtime.hpp"

#include <filesystem>
#include <memory>
#include <string>

namespace vitahle {

struct HleConfig {
    std::string title_id;
    std::filesystem::path app_root;
    std::filesystem::path patch_root;    // Baked-in fan-translation / rePatch override directory
    std::filesystem::path savedata_root;
    bool headless = false;
};

// Registers all shared PS Vita HLE modules onto a vitarecomp::Runtime instance.
class GuestThreads;
std::shared_ptr<GuestThreads> register_all_hle_modules(vitarecomp::Runtime &runtime, const HleConfig &config);

std::shared_ptr<GuestThreads> register_sce_kernel(vitarecomp::Runtime &runtime);
void run_with_guest_threads(GuestThreads &threads, vitarecomp::Runtime &runtime,
                            std::uint32_t entry, vitarecomp::ArmContext &ctx,
                            std::uint64_t max_dispatches);
void exit_guest_thread(vitarecomp::Runtime &runtime, std::int32_t status,
                       bool delete_thread = false);
void register_sce_libc_and_libm(vitarecomp::Runtime &runtime);
class LimitedEnglish;
void register_sce_iofilemgr(vitarecomp::Runtime &runtime, std::shared_ptr<const LimitedEnglish> english = {});
namespace gxm { struct SharedGpu; }
void register_sce_gxm(vitarecomp::Runtime &runtime, const std::string &title_id = {},
                      std::shared_ptr<gxm::SharedGpu> shared = {});
// Display events and controller polls run under the guest scheduler lock.
class SaveDialog;
class KeyboardInput {
public:
    std::shared_ptr<SaveDialog> dialog;
    bool headless = false;
    void press(int scancode);
    void set_capture(bool enabled) {
        captured = enabled;
        clear();
        suppress_held = true;
    }
    std::uint32_t sample(const std::uint8_t *keys);
    std::uint32_t pad_held = 0;
    void clear() { pending = 0; }
    std::uint32_t consume() {
        const auto mask = pending;
        clear();
        return mask;
    }

private:
    bool captured = false, suppress_held = false;
    std::uint32_t pending{}, blocked{};
};

void register_sce_display(vitarecomp::Runtime &runtime, std::shared_ptr<GuestThreads> threads,
                          std::shared_ptr<KeyboardInput> keyboard = std::make_shared<KeyboardInput>(),
                          bool english = false, std::shared_ptr<gxm::SharedGpu> shared = {});
void register_sce_ctrl_touch(vitarecomp::Runtime &runtime,
                             std::shared_ptr<KeyboardInput> keyboard = std::make_shared<KeyboardInput>());
void delay_guest_thread(GuestThreads &threads, std::uint32_t microseconds);
void register_sce_audio_av(vitarecomp::Runtime &runtime, std::shared_ptr<GuestThreads> threads);
void register_sce_power(vitarecomp::Runtime &runtime);
void register_sce_apputil(vitarecomp::Runtime &runtime);
void register_sce_sysmodule(vitarecomp::Runtime &runtime);
void register_sce_systemgesture(vitarecomp::Runtime &runtime);
void register_sce_commondialog(vitarecomp::Runtime &runtime,
                               std::shared_ptr<KeyboardInput> keyboard = std::make_shared<KeyboardInput>());
void register_sce_fios2(vitarecomp::Runtime &runtime);
void register_sce_motion(vitarecomp::Runtime &runtime);
void register_sce_nptrophy(vitarecomp::Runtime &runtime);
void register_sce_rtcuser(vitarecomp::Runtime &runtime);
void register_sce_screenshot(vitarecomp::Runtime &runtime);
void register_sce_videodecuser(vitarecomp::Runtime &runtime, std::shared_ptr<gxm::SharedGpu> shared = {});
void register_sce_displayuser(vitarecomp::Runtime &runtime);
void register_sce_threadmgrcoredumptime(vitarecomp::Runtime &runtime);

// Resolves a Vita virtual path (e.g. "app0:data/script.cpk") to a host path,
// checking patch_root first so fan-translation overrides supersede base assets.
[[nodiscard]] std::filesystem::path resolve_vita_path(
    const vitarecomp::Runtime &runtime, const std::string &vita_path, bool for_write = false);

} // namespace vitahle
