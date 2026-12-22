#include "vitahle/hle_runtime.hpp"
#include "limited_english.hpp"

#include <algorithm>
#include <fstream>
#include <cstdlib>
#include <iostream>
#include <unordered_set>
#include <memory>
#include <unordered_map>
#include <vector>

namespace vitahle {

namespace {
struct OpenFile {
    std::fstream stream;
    std::filesystem::path host_path;
    std::shared_ptr<const LimitedEnglish> english;
};

std::unordered_map<std::int32_t, std::unique_ptr<OpenFile>> g_open_files;
std::int32_t g_next_fd = 10;

std::string strip_device_prefix(const std::string &path, std::string &device_out) {
    const std::size_t colon = path.find(':');
    if (colon == std::string::npos) {
        device_out = "app0";
        return path.substr(std::min(path.find_first_not_of("/\\"), path.size()));
    }
    device_out = path.substr(0, colon);
    std::string rel = path.substr(colon + 1u);
    while (!rel.empty() && (rel.front() == '/' || rel.front() == '\\')) {
        rel.erase(0, 1);
    }
    return rel;
}
} // namespace

std::filesystem::path resolve_vita_path(
    const vitarecomp::Runtime &runtime, const std::string &vita_path, bool for_write) {
    std::string device;
    const std::string rel = strip_device_prefix(vita_path, device);
    const std::filesystem::path rel_path = std::filesystem::path(rel).lexically_normal();

    if (device == "savedata0" || device == "savedata1") {
        return runtime.savedata_root() / rel_path;
    }

    // Priority override: baked-in fan-translation patch_root supersedes app0: reads.
    if (!for_write && !runtime.patch_root().empty()) {
        const auto patched = runtime.patch_root() / rel_path;
        if (std::filesystem::exists(patched)) {
            return patched;
        }
    }
    return runtime.app_root() / rel_path;
}

void register_sce_iofilemgr(vitarecomp::Runtime &runtime, std::shared_ptr<const LimitedEnglish> english) {
    auto open_fn = [english](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t path_ptr = ctx.gpr[0];
        const std::uint32_t flags = ctx.gpr[1];
        if (!rt.memory().is_mapped(path_ptr)) {
            ctx.gpr[0] = 0x80010016u; // SCE_ERROR_ERRNO_EINVAL
            return;
        }
        const std::string vita_path = rt.memory().read_c_string(path_ptr);
        const bool write_mode = (flags & 0x0002u) != 0u || (flags & 0x0200u) != 0u;
        const auto host = resolve_vita_path(rt, vita_path, write_mode);

        std::ios::openmode mode = std::ios::binary | std::ios::in;
        if (write_mode) {
            std::filesystem::create_directories(host.parent_path());
            mode = std::ios::binary | std::ios::in | std::ios::out;
            if ((flags & 0x0200u) != 0u) mode |= std::ios::trunc;
        }
        auto file = std::make_unique<OpenFile>();
        file->host_path = host;
        file->stream.open(host, mode);
        if (!file->stream.is_open() && write_mode) {
            file->stream.open(host, std::ios::binary | std::ios::out | std::ios::trunc);
        }
        if (!file->stream.is_open()) {
            ctx.gpr[0] = 0x80010002u; // SCE_ERROR_ERRNO_ENOENT
            return;
        }
        if (english && !write_mode) {
            if (host == resolve_vita_path(rt, "app0:data/GAME.cpk")) file->english = english;
            else if (host.parent_path() == rt.savedata_root() &&
                     host.filename().string().starts_with("SaveData_") && host.extension() == ".sav") {
                auto names = std::make_shared<LimitedEnglish>();
                names->load_story_names(host);
                if (!names->empty()) file->english = std::move(names);
            }
        }
        const std::int32_t fd = g_next_fd++;
        g_open_files.emplace(fd, std::move(file));
        ctx.gpr[0] = static_cast<std::uint32_t>(fd);
    };

    auto close_fn = [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        const auto fd = static_cast<std::int32_t>(ctx.gpr[0]);
        ctx.gpr[0] = g_open_files.erase(fd) > 0 ? 0u : 0x80010009u;
    };

    auto read_fn = [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto fd = static_cast<std::int32_t>(ctx.gpr[0]);
        const std::uint32_t buf_ptr = ctx.gpr[1];
        const std::uint32_t size = ctx.gpr[2];
        const auto it = g_open_files.find(fd);
        if (it == g_open_files.end()) {
            ctx.gpr[0] = 0x80010009u;
            return;
        }
        static const bool trace_movie = std::getenv("DIABOLIK_MOVIE_TRACE") != nullptr;
        const bool movie = trace_movie && it->second->host_path.filename() == "MOVIE.cpk";
        const auto position = (movie || it->second->english) ? it->second->stream.tellg() : std::streampos(-1);
        std::vector<std::uint8_t> tmp(size);
        it->second->stream.read(reinterpret_cast<char *>(tmp.data()), static_cast<std::streamsize>(size));
        const auto got = static_cast<std::uint32_t>(it->second->stream.gcount());
        if (it->second->english && position >= std::streampos(0))
            it->second->english->apply(static_cast<std::streamoff>(position), std::span(tmp).first(got));
        if (movie && got >= 4 && std::equal(tmp.begin(), tmp.begin() + 4, "CRID")) {
            static std::unordered_set<std::streamoff> offsets;
            const auto offset = static_cast<std::streamoff>(position);
            if (offsets.insert(offset).second)
                std::cerr << "[CLIP CPK] offset=" << offset << '\n';
        }
        rt.memory().write_bytes(buf_ptr, std::span<const std::uint8_t>(tmp.data(), got));
        ctx.gpr[0] = got;
    };

    runtime.register_hle("SceLibKernel", 0x52315AD7u, [read_fn](auto &rt, auto &ctx) {
        const auto file = g_open_files.find(static_cast<std::int32_t>(ctx.gpr[0]));
        if (file == g_open_files.end()) { ctx.gpr[0] = 0x80010009u; return; }
        const auto offset = rt.memory().read64(ctx.sp());
        if (offset > INT64_MAX) { ctx.gpr[0] = 0x80010016u; return; }
        auto &stream = file->second->stream;
        stream.clear();
        const auto saved = stream.tellg();
        stream.seekg(static_cast<std::int64_t>(offset));
        if (saved < 0 || !stream) { ctx.gpr[0] = 0x80010016u; return; }
        read_fn(rt, ctx);
        stream.clear();
        stream.seekg(saved);
    });
    auto directories = std::make_shared<std::unordered_map<std::uint32_t, std::filesystem::directory_iterator>>();
    runtime.register_hle("SceLibKernel", 0xA9283DD0u, [directories](auto &rt, auto &ctx) {
        const auto vita_path = rt.memory().read_c_string(ctx.gpr[0]);
        // The app mount and optional add-on content mount are distinct Vita devices.
        if (vita_path.starts_with("addcont0:")) { ctx.gpr[0] = 0x80010002u; return; }
        std::error_code error;
        std::filesystem::directory_iterator iterator(resolve_vita_path(rt, vita_path), error);
        if (error) { ctx.gpr[0] = 0x80010002u; return; }
        const auto uid = static_cast<std::uint32_t>(g_next_fd++);
        directories->emplace(uid, std::move(iterator));
        ctx.gpr[0] = uid;
    });
    runtime.register_hle("SceLibKernel", 0x9C8B6624u, [directories](auto &rt, auto &ctx) {
        const auto found = directories->find(ctx.gpr[0]);
        if (found == directories->end()) { ctx.gpr[0] = 0x80010009u; return; }
        auto &iterator = found->second;
        if (iterator == std::filesystem::directory_iterator{}) { ctx.gpr[0] = 0; return; }
        const auto dest = ctx.gpr[1];
        if (!dest || !rt.memory().is_mapped(dest, 0x160u)) { ctx.gpr[0] = 0x80010016u; return; }
        const auto entry = *iterator;
        const auto name = entry.path().filename().u8string();
        std::error_code error;
        iterator.increment(error);
        if (error) { ctx.gpr[0] = 0x80010005u; return; }
        const bool directory = entry.is_directory(error);
        const auto size = directory ? 0u : entry.file_size(error);
        auto &mem = rt.memory();
        const std::vector<std::uint8_t> empty(0x160u);
        mem.write_bytes(dest, empty);
        mem.write32(dest, directory ? 004700u : 010600u);
        mem.write32(dest + 4u, directory ? 0x10u : 0x20u);
        mem.write64(dest + 8u, error ? 0u : size);
        mem.write_bytes(dest + 0x58u, std::span(reinterpret_cast<const std::uint8_t *>(name.data()),
                          std::min<std::size_t>(name.size(), 255u)));
        ctx.gpr[0] = 1u;
    });
    runtime.register_hle("SceIofilemgr", 0x422A221Au, [directories](auto &, auto &ctx) {
        ctx.gpr[0] = directories->erase(ctx.gpr[0]) ? 0u : 0x80010009u;
    });
    runtime.register_hle("SceLibKernel", 0x99BA173Eu, [](auto &rt, auto &ctx) {
        const auto file = g_open_files.find(static_cast<std::int32_t>(ctx.gpr[0]));
        const auto whence = rt.memory().read32(ctx.sp());
        if (file == g_open_files.end() || whence > 2) {
            ctx.gpr[0] = file == g_open_files.end() ? 0x80010009u : 0x80010016u;
            ctx.gpr[1] = UINT32_MAX;
            return;
        }
        const auto offset = static_cast<std::int64_t>((std::uint64_t{ctx.gpr[3]} << 32u) | ctx.gpr[2]);
        constexpr std::ios::seekdir directions[]{std::ios::beg, std::ios::cur, std::ios::end};
        auto &stream = file->second->stream;
        stream.clear();
        stream.seekg(offset, directions[whence]);
        const auto position = stream.tellg();
        if (position < 0) { ctx.gpr[0] = 0x80010016u; ctx.gpr[1] = UINT32_MAX; return; }
        const auto result = static_cast<std::uint64_t>(position);
        ctx.gpr[0] = static_cast<std::uint32_t>(result);
        ctx.gpr[1] = static_cast<std::uint32_t>(result >> 32u);
    });

    // Register on both SceLibKernel and SceIofilemgr
    runtime.register_hle("SceLibKernel", 0x6C60AC61u, open_fn);
    runtime.register_hle("SceIofilemgr", 0x6C60AC61u, open_fn);
    runtime.register_hle("SceLibKernel", 0xC70B8886u, close_fn);
    runtime.register_hle("SceIofilemgr", 0xC70B8886u, close_fn);
    runtime.register_hle("SceLibKernel", 0x713523E1u, read_fn);
    runtime.register_hle("SceIofilemgr", 0xF5C6F695u, read_fn);
    runtime.register_hle("SceIofilemgr", 0xFDB32293u, read_fn);

    // sceIoGetstat(path, stat) - stat a file
    runtime.register_hle("SceLibKernel", 0xBCA5B623u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t path_ptr = ctx.gpr[0];
        const std::uint32_t stat_ptr = ctx.gpr[1];
        if (!rt.memory().is_mapped(path_ptr) || !stat_ptr || !rt.memory().is_mapped(stat_ptr, 0x160u)) {
            ctx.gpr[0] = 0x80010016u;
            return;
        }
        const std::string vita_path = rt.memory().read_c_string(path_ptr);
        const auto host = resolve_vita_path(rt, vita_path, false);
        std::error_code ec;
        if (!std::filesystem::exists(host, ec)) {
            ctx.gpr[0] = 0x80010002u;
            return;
        }
        const bool directory = std::filesystem::is_directory(host, ec);
        const auto size = directory ? 0u : std::filesystem::file_size(host, ec);
        auto &mem = rt.memory();
        const std::vector<std::uint8_t> empty(0x160u);
        mem.write_bytes(stat_ptr, empty);
        mem.write32(stat_ptr, directory ? 004700u : 010600u);
        mem.write32(stat_ptr + 4u, directory ? 0x10u : 0x20u);
        mem.write64(stat_ptr + 8u, size);
        const std::string name = std::filesystem::path(host).filename().string();
        mem.write_bytes(stat_ptr + 0x58u, std::span(reinterpret_cast<const std::uint8_t *>(name.data()),
                          std::min<std::size_t>(name.size(), 255u)));
        ctx.gpr[0] = 0u;
    });

    // sceIoMkdir(dir, mode)
    auto mkdir_fn = [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t path_ptr = ctx.gpr[0];
        if (path_ptr == 0u || !rt.memory().is_mapped(path_ptr)) {
            ctx.gpr[0] = 0x80010016u; // SCE_ERROR_ERRNO_EINVAL
            return;
        }
        const std::string vita_path = rt.memory().read_c_string(path_ptr);
        if (vita_path.empty()) {
            ctx.gpr[0] = 0x80010016u; // SCE_ERROR_ERRNO_EINVAL
            return;
        }
        const auto host = resolve_vita_path(rt, vita_path, true);
        std::error_code ec;
        std::filesystem::create_directories(host, ec);
        if (ec) {
            std::error_code ec2;
            ctx.gpr[0] = std::filesystem::exists(host, ec2) ? 0x80010011u : 0x80010005u;
            return;
        }
        ctx.gpr[0] = 0u;
    };
    runtime.register_hle("SceLibKernel", 0x9670D39Fu, mkdir_fn);
    runtime.register_hle("SceIofilemgr", 0x9670D39Fu, mkdir_fn);

    // SceFios2 minimal sync IO HLE routed through resolve_vita_path()
    runtime.register_hle("SceFios2", 0x774C2C05u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosInitialize
    runtime.register_hle("SceFios2", 0x2904B539u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosTerminate
    runtime.register_hle("SceFios2", 0x27AE468Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceFiosOverlayAdd
    runtime.register_hle("SceFios2", 0x233B070Cu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceFiosFileExistsSync(attr, path)
        const std::string p = rt.memory().is_mapped(ctx.gpr[1]) ? rt.memory().read_c_string(ctx.gpr[1]) : "";
        ctx.gpr[0] = std::filesystem::is_regular_file(resolve_vita_path(rt, p)) ? 1u : 0u;
    });
    runtime.register_hle("SceFios2", 0x726E01BEu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceFiosDirectoryExistsSync(attr, path)
        const std::string p = rt.memory().is_mapped(ctx.gpr[1]) ? rt.memory().read_c_string(ctx.gpr[1]) : "";
        ctx.gpr[0] = std::filesystem::is_directory(resolve_vita_path(rt, p)) ? 1u : 0u;
    });
    runtime.register_hle("SceFios2", 0x789215C3u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceFiosFileGetSizeSync(attr, path) -> int64_t in r0:r1
        const std::string p = rt.memory().is_mapped(ctx.gpr[1]) ? rt.memory().read_c_string(ctx.gpr[1]) : "";
        const auto host = resolve_vita_path(rt, p);
        std::error_code ec;
        const auto sz = std::filesystem::file_size(host, ec);
        if (ec) {
            ctx.gpr[0] = 0x807B0002u;
            ctx.gpr[1] = 0xFFFFFFFFu;
        } else {
            ctx.gpr[0] = static_cast<std::uint32_t>(sz & 0xFFFFFFFFull);
            ctx.gpr[1] = static_cast<std::uint32_t>(sz >> 32u);
        }
    });
}

} // namespace vitahle
