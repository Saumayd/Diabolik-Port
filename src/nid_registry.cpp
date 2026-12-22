#include "vitarecomp/nid_registry.hpp"
#include "vitarecomp/common.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>

namespace vitarecomp {

std::string NidRegistry::make_key(const std::string &library, std::uint32_t nid) {
    return library + ":" + hex32(nid);
}

NidRegistry::NidRegistry() {
    // Seed essential PS Vita user-mode NIDs so triage works even without an external CSV.
    add("SceLibKernel", 0xB9D5EBDEu, "sceKernelAllocMemBlock");
    add("SceLibKernel", 0xA91E15EEu, "sceKernelFreeMemBlock");
    add("SceLibKernel", 0xB8EF5818u, "sceKernelGetMemBlockBase");
    add("SceLibKernel", 0xC5C09BBBu, "sceKernelCreateThread");
    add("SceLibKernel", 0xF08DE149u, "sceKernelStartThread");
    add("SceLibKernel", 0x1D17DECFu, "sceKernelExitDeleteThread");
    add("SceLibKernel", 0x4B675D05u, "sceKernelDelayThread");
    add("SceLibKernel", 0x6C60AC61u, "sceIoOpen");
    add("SceLibKernel", 0xC70B8886u, "sceIoClose");
    add("SceLibKernel", 0x713523E1u, "sceIoRead");
    add("SceLibKernel", 0x0130157Cu, "sceIoWrite");
    add("SceLibKernel", 0x99BA173Eu, "sceIoLseek");
    add("SceGxm", 0xB0F1E4ECu, "sceGxmInitialize");
    add("SceDisplay", 0x7A410B64u, "sceDisplaySetFrameBuf");
    add("SceDisplay", 0x5795E898u, "sceDisplayWaitVblankStart");
    add("SceCtrl", 0x67E7AB83u, "sceCtrlPeekBufferPositive");
    add("SceTouch", 0x169A1D58u, "sceTouchPeek");
}

void NidRegistry::add(std::string library, std::uint32_t nid, std::string name) {
    VitaNidSymbol sym{std::move(library), nid, std::move(name)};
    symbols_[make_key(sym.library, sym.nid)] = std::move(sym);
}

void NidRegistry::load_csv(const std::filesystem::path &path) {
    std::ifstream in(path);
    if (!in) throw Error("Cannot open Vita NID CSV: " + path.string());
    std::string line;
    std::size_t line_num = 0;
    while (std::getline(in, line)) {
        ++line_num;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.starts_with("library,")) continue;
        std::stringstream ss(line);
        std::string library, nid_str, name;
        if (!std::getline(ss, library, ',') || !std::getline(ss, nid_str, ',') || !std::getline(ss, name)) {
            throw Error("Invalid NID CSV line " + std::to_string(line_num));
        }
        if (nid_str.starts_with("0x") || nid_str.starts_with("0X")) nid_str.erase(0, 2);
        std::uint32_t nid{};
        const auto res = std::from_chars(nid_str.data(), nid_str.data() + nid_str.size(), nid, 16);
        if (res.ec != std::errc{}) {
            throw Error("Invalid NID hex on line " + std::to_string(line_num) + ": " + nid_str);
        }
        add(library, nid, name);
    }
}

std::optional<std::string> NidRegistry::resolve(const std::string &library, std::uint32_t nid) const {
    const auto it = symbols_.find(make_key(library, nid));
    if (it == symbols_.end()) return std::nullopt;
    return it->second.name;
}

std::vector<VitaNidSymbol> NidRegistry::all() const {
    std::vector<VitaNidSymbol> out;
    out.reserve(symbols_.size());
    for (const auto &[k, v] : symbols_) out.push_back(v);
    std::sort(out.begin(), out.end(), [](const VitaNidSymbol &a, const VitaNidSymbol &b) {
        if (a.library != b.library) return a.library < b.library;
        return a.nid < b.nid;
    });
    return out;
}

} // namespace vitarecomp
