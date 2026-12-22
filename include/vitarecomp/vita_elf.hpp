#pragma once

#include "vitarecomp/guest_memory.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitarecomp {

inline constexpr std::uint16_t kElfMachineArm = 40u;        // EM_ARM
inline constexpr std::uint16_t kElfTypeExec = 2u;           // ET_EXEC
inline constexpr std::uint16_t kElfTypeDyn = 3u;            // ET_DYN
inline constexpr std::uint16_t kElfTypeSceExec = 0xFE00u;   // ET_SCE_EXEC
inline constexpr std::uint16_t kElfTypeSceRelexec = 0xFE04u;// ET_SCE_RELEXEC
inline constexpr std::uint32_t kPtLoad = 1u;
inline constexpr std::uint32_t kPtArmExidx = 0x70000001u;
inline constexpr std::uint32_t kPtSceRela = 0x60000000u;
inline constexpr std::uint32_t kShtSceRela = 0x60000000u;
inline constexpr std::uint32_t kDefaultVitaLoadBase = 0x81000000u;

struct VitaElfSegment {
    std::uint32_t type{};
    std::uint32_t offset{};
    std::uint32_t vaddr{};
    std::uint32_t paddr{};
    std::uint32_t file_size{};
    std::uint32_t memory_size{};
    std::uint32_t flags{};
    std::uint32_t alignment{};
};

struct VitaElfSection {
    std::string name;
    std::uint32_t type{};
    std::uint32_t flags{};
    std::uint32_t address{};
    std::uint32_t offset{};
    std::uint32_t size{};
    std::uint32_t link{};
    std::uint32_t info{};
    std::uint32_t alignment{};
    std::uint32_t entry_size{};
};

struct VitaModuleInfo {
    std::uint16_t attributes{};
    std::uint8_t minor_version{};
    std::uint8_t major_version{};
    std::string name;
    std::uint8_t type{};
    std::uint32_t gp{};
    std::uint32_t ent_top{};
    std::uint32_t ent_end{};
    std::uint32_t stub_top{};
    std::uint32_t stub_end{};
    std::uint32_t module_nid{};
    std::uint32_t module_start{};
    std::uint32_t module_stop{};
    std::uint32_t exidx_start{};
    std::uint32_t exidx_end{};
    std::uint32_t extab_start{};
    std::uint32_t extab_end{};
    std::uint32_t info_vaddr{};
};

struct VitaImport {
    std::string library;
    std::uint32_t module_nid{};
    std::uint32_t nid{};
    std::uint32_t stub_address{};
};

struct VitaRelocationStats {
    std::uint32_t total{};
    std::uint32_t applied{};
    std::uint32_t unsupported{};
    std::uint32_t invalid{};
};

class VitaElfImage {
public:
    static VitaElfImage from_file(const std::filesystem::path &path);
    static VitaElfImage from_bytes(std::vector<std::uint8_t> bytes, std::string source_name = "<memory>");

    [[nodiscard]] std::uint16_t type() const noexcept { return type_; }
    [[nodiscard]] std::uint16_t machine() const noexcept { return machine_; }
    [[nodiscard]] std::uint32_t flags() const noexcept { return flags_; }
    [[nodiscard]] std::uint32_t raw_entry() const noexcept { return entry_; }
    [[nodiscard]] bool is_sce_elf() const noexcept {
        return type_ == kElfTypeSceExec || type_ == kElfTypeSceRelexec;
    }
    [[nodiscard]] const std::vector<std::uint8_t> &bytes() const noexcept { return bytes_; }
    [[nodiscard]] const std::vector<VitaElfSegment> &segments() const noexcept { return segments_; }
    [[nodiscard]] const std::vector<VitaElfSection> &sections() const noexcept { return sections_; }
    [[nodiscard]] const std::string &source_name() const noexcept { return source_name_; }

    // Computes runtime base address for PT_LOAD segment index.
    [[nodiscard]] std::uint32_t segment_runtime_address(
        std::size_t segment_index, std::uint32_t load_base = kDefaultVitaLoadBase) const;

    void load_into(GuestMemory &memory, std::uint32_t load_base = kDefaultVitaLoadBase) const;
    [[nodiscard]] VitaRelocationStats apply_relocations(
        GuestMemory &memory, std::uint32_t load_base = kDefaultVitaLoadBase) const;

    [[nodiscard]] std::optional<VitaModuleInfo> find_module_info(
        const GuestMemory &memory, std::uint32_t load_base = kDefaultVitaLoadBase) const;

    [[nodiscard]] std::uint32_t effective_entry(
        const GuestMemory &memory, std::uint32_t load_base = kDefaultVitaLoadBase) const;

    [[nodiscard]] std::vector<VitaImport> scan_imports(
        const GuestMemory &memory, const VitaModuleInfo &module, std::uint32_t load_base = kDefaultVitaLoadBase) const;
    [[nodiscard]] std::vector<VitaImport> scan_var_imports(
        const GuestMemory &memory, const VitaModuleInfo &module, std::uint32_t load_base = kDefaultVitaLoadBase) const;

private:
    void parse();
    [[nodiscard]] std::vector<VitaImport> scan_module_imports(
        const GuestMemory &memory, const VitaModuleInfo &module, std::uint32_t load_base, bool variables) const;
    [[nodiscard]] std::span<const std::uint8_t> checked_span(std::size_t offset, std::size_t length) const;
    [[nodiscard]] std::vector<std::uint32_t> segment_runtime_addresses(std::uint32_t load_base) const;
    [[nodiscard]] std::uint32_t resolve_sce_pointer(
        std::uint32_t raw, const std::vector<std::uint32_t> &seg_addrs) const noexcept;

    std::vector<std::uint8_t> bytes_;
    std::string source_name_;
    std::uint16_t type_{};
    std::uint16_t machine_{};
    std::uint32_t flags_{};
    std::uint32_t entry_{};
    std::vector<VitaElfSegment> segments_;
    std::vector<VitaElfSection> sections_;
};

} // namespace vitarecomp
