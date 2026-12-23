#include "save_dialog.hpp"
#include "vitahle/hle_runtime.hpp"

#include <cstdlib>
#include <iostream>

namespace vitahle {

void register_sce_commondialog(vitarecomp::Runtime &runtime, std::shared_ptr<KeyboardInput> keyboard) {
    // Trophy setup has no interactive host step. Expose its completed
    // result until the guest terminates the dialog.
    auto trophy_setup_active = std::make_shared<bool>(false);
    runtime.register_hle("SceCommonDialog", 0x9E2C02C9u, [trophy_setup_active](auto &, auto &ctx) {
        *trophy_setup_active = true;
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceCommonDialog", 0xC3A59547u, [trophy_setup_active](auto &, auto &ctx) {
        ctx.gpr[0] = *trophy_setup_active ? 2u : 0u;
    });
    runtime.register_hle("SceCommonDialog", 0xE37069D5u, [trophy_setup_active](auto &rt, auto &ctx) {
        const auto result = ctx.gpr[0];
        if (!*trophy_setup_active || !result || !rt.memory().is_mapped(result, 4u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        rt.memory().write32(result, 0u);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceCommonDialog", 0xA81082DDu, [trophy_setup_active](auto &, auto &ctx) {
        *trophy_setup_active = false;
        ctx.gpr[0] = 0;
    });

    auto message_active = std::make_shared<bool>(false);
    runtime.register_hle("SceCommonDialog", 0x755FF270u, [message_active](auto &, auto &ctx) {
        *message_active = true;
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceCommonDialog", 0x4107019Eu, [message_active](auto &, auto &ctx) {
        ctx.gpr[0] = *message_active ? 2u : 0u;
    });
    runtime.register_hle("SceCommonDialog", 0xBB3BFC89u, [message_active](auto &rt, auto &ctx) {
        const auto out = ctx.gpr[0];
        if (!*message_active || !out || !rt.memory().is_mapped(out, 8u)) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        rt.memory().write32(out, 0u);
        rt.memory().write32(out + 4u, 1u);
        ctx.gpr[0] = 0;
    });
    runtime.register_hle("SceCommonDialog", 0x81ACF695u, [message_active](auto &, auto &ctx) {
        *message_active = false;
        ctx.gpr[0] = 0;
    });
    auto dialog = std::make_shared<SaveDialog>();
    keyboard->dialog = dialog;
    auto start = [keyboard, dialog](bool continuing) {
        return [keyboard, dialog, continuing](auto &rt, auto &ctx) {
            const auto param = ctx.gpr[0];
            if (dialog->begin(rt, param, continuing)) {
                keyboard->clear();
                ctx.gpr[0] = 0;
                if (std::getenv("DIABOLIK_DIALOG_TRACE")) {
                    const auto &mem = rt.memory();
                    const auto next = mem.is_mapped(param + 80, 4) ? mem.read32(param + 80) : 0u;
                    const auto op = mem.is_mapped(param + 84, 4) ? mem.read32(param + 84) : 0u;
                    const auto data = mem.is_mapped(param + 84 + next * 4, 4) ? mem.read32(param + 84 + next * 4) : 0u;
                    const auto msg = (next == 4u && data && mem.is_mapped(data, 4)) ? mem.read32(data) : 0u;
                    std::cerr << "[SAVE DLG] " << (continuing ? "continue" : "init")
                              << " mode=" << next << " op=" << op << " msg=" << msg
                              << " status=" << dialog->status << " sub=" << dialog->substatus << '\n';
                }
            } else {
                ctx.gpr[0] = UINT32_MAX;
                if (std::getenv("DIABOLIK_DIALOG_TRACE"))
                    std::cerr << "[SAVE DLG] " << (continuing ? "continue" : "init") << " FAILED\n";
            }
        };
    };
    runtime.register_hle("SceCommonDialog", 0xBF5248FAu, start(false));
    runtime.register_hle("SceCommonDialog", 0x19192C8Bu, start(true));
    runtime.register_hle("SceCommonDialog", 0x6E258046u, [dialog](auto &, auto &ctx) {
        ctx.gpr[0] = dialog->status;
    });
    runtime.register_hle("SceCommonDialog", 0xBA0542CAu, [dialog](auto &, auto &ctx) {
        ctx.gpr[0] = dialog->substatus;
    });
    runtime.register_hle("SceCommonDialog", 0xB2FF576Eu, [dialog](auto &rt, auto &ctx) {
        const bool ok = dialog->result(rt, ctx.gpr[0]);
        ctx.gpr[0] = ok ? 0 : UINT32_MAX;
        if (std::getenv("DIABOLIK_DIALOG_TRACE"))
            std::cerr << "[SAVE DLG] result ok=" << ok << " status=" << dialog->status << " sub=" << dialog->substatus << '\n';
    });
    runtime.register_hle("SceCommonDialog", 0x415D6068u, [dialog](auto &, auto &ctx) {
        if (dialog->status != 1) { ctx.gpr[0] = UINT32_MAX; return; }
        dialog->substatus = 2;
        ctx.gpr[0] = 0;
        if (std::getenv("DIABOLIK_DIALOG_TRACE"))
            std::cerr << "[SAVE DLG] switch status=" << dialog->status << " sub=" << dialog->substatus << '\n';
    });
    runtime.register_hle("SceCommonDialog", 0x6C49924Bu, [dialog](auto &, auto &ctx) {
        if (dialog->status != 1) { ctx.gpr[0] = UINT32_MAX; return; }
        dialog->status = dialog->substatus = 2;
        ctx.gpr[0] = 0;
        if (std::getenv("DIABOLIK_DIALOG_TRACE"))
            std::cerr << "[SAVE DLG] finish status=" << dialog->status << " sub=" << dialog->substatus << '\n';
    });
    runtime.register_hle("SceCommonDialog", 0x2192A10Au, [dialog](auto &, auto &ctx) {
        *dialog = {};
        ctx.gpr[0] = 0;
        if (std::getenv("DIABOLIK_DIALOG_TRACE"))
            std::cerr << "[SAVE DLG] term\n";
    });
    // Presentation is integrated into the host scanout.
    runtime.register_hle("SceCommonDialog", 0x90530F2Fu, [](auto &, auto &ctx) { ctx.gpr[0] = 0; });
}

} // namespace vitahle
