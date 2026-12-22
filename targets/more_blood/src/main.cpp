#include "vitahle/hle_runtime.hpp"
#include "vitarecomp/vita_elf.hpp"

#include <filesystem>
#include <iostream>

#if defined(DIABOLIK_HAS_GENERATED_CODE)
void vitarecomp_register_all(vitarecomp::Runtime &rt);
#endif

int main(int argc, char **argv) {
    vitahle::HleConfig cfg;
    cfg.title_id = "PCSG00509"; // Diabolik Lovers: More,Blood
    cfg.app_root = std::filesystem::current_path() / "data" / "more_blood" / "app0";
    cfg.patch_root = std::filesystem::current_path() / "data" / "more_blood" / "patch";
    cfg.savedata_root = std::filesystem::current_path() / "data" / "more_blood" / "savedata0";

    vitarecomp::Runtime runtime;
    vitahle::register_all_hle_modules(runtime, cfg);
#if defined(DIABOLIK_HAS_GENERATED_CODE)
    vitarecomp_register_all(runtime);
#endif
    (void)argc;
    (void)argv;
    std::cout << "More,Blood runner scaffold initialized.\n";
    return 0;
}
