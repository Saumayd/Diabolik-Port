#include "save_slot.hpp"
#include "vitahle/hle_runtime.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <chrono>
#include <iostream>
#include <vector>

namespace vitahle {

namespace {
constexpr std::uint32_t invalid_parameter = 0x80100600u;
constexpr std::uint32_t missing_slot = 0x80100641u;
namespace fs = std::filesystem;

// A single guest request can contain several writes to the same file plus
// slot metadata. Prepare every replacement before publishing any of them.
class SaveBatch {
    struct File {
        fs::path path, staged, backup;
        bool existed;
    };
    fs::path staging;
    std::vector<File> files;
public:
    ~SaveBatch() {
        std::error_code ignored;
        if (!staging.empty()) fs::remove_all(staging, ignored);
    }

    bool write(vitarecomp::Runtime &rt, const fs::path &path,
               std::uint32_t buffer, std::uint32_t size,
               std::uint64_t offset = 0, bool truncate = true);

    bool commit() {
        std::error_code ec;
        for (std::size_t i = 0; i < files.size(); ++i) {
            auto &file = files[i];
            // Keep the live file readable until its replacement is ready.
            if (file.existed && i + 1 < files.size())
                fs::copy_file(file.path, file.backup, ec);
            if (!ec) fs::rename(file.staged, file.path, ec);
            if (!ec) continue;
            bool recovered = true;
            while (i) {
                auto &prior = files[--i];
                if (prior.existed) fs::rename(prior.backup, prior.path, ec);
                else fs::remove(prior.path, ec);
                if (ec) recovered = false;
            }
            if (!recovered) {
                std::cerr << "Save rollback failed. Recovery files retained in " << staging << '\n';
                staging.clear();
            }
            return false;
        }
        return true;
    }
};

bool SaveBatch::write(vitarecomp::Runtime &rt, const fs::path &path,
                      std::uint32_t buffer, std::uint32_t size,
                      std::uint64_t offset, bool truncate) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec || offset > INT64_MAX - std::uint64_t{size}) return false;
    if (staging.empty()) {
        auto dir = rt.savedata_root() / (".save-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!fs::create_directory(dir, ec)) return false;
        staging = std::move(dir);
    }
    auto entry = std::find_if(files.begin(), files.end(), [&](const File &f) { return f.path == path; });
    if (entry == files.end()) {
        const bool exists = fs::exists(path, ec);
        if (ec || (exists && !fs::is_regular_file(path, ec))) return false;
        const auto index = std::to_string(files.size());
        files.push_back({path, staging / (index + ".new"), staging / (index + ".old"), exists});
        entry = files.end() - 1;
        if ((offset || !truncate) && exists) {
            if (!fs::copy_file(path, entry->staged, ec)) return false;
        } else if (!std::ofstream(entry->staged, std::ios::binary)) return false;
    }
    std::fstream out(entry->staged, std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(static_cast<std::streamoff>(offset));
    std::array<std::uint8_t, 16384> chunk{};
    for (unsigned pos = 0; pos < size && out;) {
        const auto bytes = std::min<std::size_t>(size - pos, chunk.size());
        rt.memory().read_bytes(buffer + pos, std::span(chunk).first(bytes));
        out.write(reinterpret_cast<const char *>(chunk.data()), bytes);
        pos += static_cast<unsigned>(bytes);
    }
    out.close();
    if (!out) return false;
    if (truncate) fs::resize_file(entry->staged, offset + size, ec);
    return !ec;
}
} // namespace

void register_sce_apputil(vitarecomp::Runtime &runtime) {
    // sceAppUtilDrmOpen(path)
    runtime.register_hle("SceAppUtil", 0x2DB7BE3Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // SCE_OK
    });
    runtime.register_hle("SceAppUtil", 0x607647BAu, [](auto &rt, auto &ctx) {
        auto &mem = rt.memory();
        const auto slot = ctx.gpr[0], files = ctx.gpr[1], count = ctx.gpr[2];
        ctx.gpr[0] = invalid_parameter;
        if (rt.savedata_root().empty() || (slot && !mem.is_mapped(slot, 8)) ||
            count > 1024 || (count && (!files || !mem.is_mapped(files, count * 64u)))) return;
        const auto param = slot ? mem.read32(slot + 4) : 0u;
        if (param && !mem.is_mapped(param, slot_size)) return;
        std::error_code ec;
        SaveBatch batch;
        for (unsigned i = 0; i < count; ++i) {
            const auto item = files + i * 64;
            const auto name = mem.read32(item), buf = mem.read32(item + 4), size = mem.read32(item + 8);
            const auto offset = mem.read64(item + 16);
            if (!name || !mem.is_mapped(name) || offset > INT64_MAX ||
                (size && (!buf || !mem.is_mapped(buf, size)))) return;
            const std::filesystem::path rel(mem.read_c_string(name));
            if (rel.empty() || rel.has_root_path() ||
                std::find(rel.begin(), rel.end(), "..") != rel.end()) return;
            const auto normalized = rel.lexically_normal();
            auto first = normalized.begin()->string();
            for (auto &ch : first) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (first == ".slots" || first.starts_with(".save-")) return;
            const auto path = rt.savedata_root() / normalized;
            const auto mode = mem.read32(item + 24);
            if (mode == 2) {
                std::filesystem::create_directories(path, ec);
                if (ec) return;
                continue;
            }
            if (mode != 0 && mode != 1) return;
            if (!batch.write(rt, path, buf, size, offset, mode == 0)) return;
        }
        if (param && !batch.write(rt, slot_path(rt, mem.read32(slot)), param, slot_size)) return;
        if (!batch.commit()) return;
        ctx.gpr[0] = 0;
    });
    // sceAppUtilDrmClose(handle)
    runtime.register_hle("SceAppUtil", 0x6A140498u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // SCE_OK
    });
    runtime.register_hle("SceAppUtil", 0x93F0D89Fu, [](auto &rt, auto &ctx) {
        const auto id = ctx.gpr[0], out = ctx.gpr[1];
        if (!out || !rt.memory().is_mapped(out, slot_size)) { ctx.gpr[0] = invalid_parameter; return; }
        ctx.gpr[0] = read_slot(rt, id, out) ? 0u : missing_slot;
    });
    // sceAppUtilShutdown()
    runtime.register_hle("SceAppUtil", 0xB220B00Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // SCE_OK
    });
    // sceAppUtilSaveDataDataRemove(slot)
    runtime.register_hle("SceAppUtil", 0xD1C6AB8Eu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // SCE_OK
    });
    // sceAppUtilInit(init_param)
    runtime.register_hle("SceAppUtil", 0xDAFFE671u,
                         [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
                             const std::uint32_t param = ctx.gpr[0];
                             if (param != 0u && rt.memory().is_mapped(param, 4u)) {
                                 rt.memory().write32(param, 0u);
                             }
                             ctx.gpr[0] = 0u; // SCE_OK
                         });
}

} // namespace vitahle
