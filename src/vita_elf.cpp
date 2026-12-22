#include "vitarecomp/vita_elf.hpp"
#include "vitarecomp/common.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace vitarecomp {

namespace {
constexpr std::uint32_t kElfMagic = 0x464C457Fu; // "\x7FELF"
constexpr std::uint32_t kSceMagic = 0x00454353u; // "SCE\0"
constexpr std::uint32_t kShtRel = 9u;
constexpr std::uint32_t kShtRela = 4u;
constexpr std::uint32_t kPfWrite = 2u;
constexpr std::uint32_t kPfExec = 1u;

// Standard ARM relocation types.
constexpr std::uint32_t kR_ARM_NONE = 0u;
constexpr std::uint32_t kR_ARM_ABS32 = 2u;
constexpr std::uint32_t kR_ARM_REL32 = 3u;
constexpr std::uint32_t kR_ARM_THM_CALL = 10u;
constexpr std::uint32_t kR_ARM_CALL = 28u;
constexpr std::uint32_t kR_ARM_JUMP24 = 29u;
constexpr std::uint32_t kR_ARM_TARGET1 = 38u;
constexpr std::uint32_t kR_ARM_MOVW_ABS_NC = 43u;
constexpr std::uint32_t kR_ARM_MOVT_ABS = 44u;
constexpr std::uint32_t kR_ARM_THM_MOVW_ABS_NC = 47u;
constexpr std::uint32_t kR_ARM_THM_MOVT_ABS = 48u;
// Unwraps an uncompressed, unencrypted PS Vita FSELF container into a standard ELF32 buffer.
std::vector<std::uint8_t> unwrap_fself_if_needed(std::vector<std::uint8_t> bytes, const std::string &source_name) {
    if (bytes.size() < 0xA0u || read_le32(bytes.data()) != kSceMagic) {
        return bytes;
    }
    const std::uint32_t version = read_le32(bytes.data() + 4u);
    const std::uint16_t header_type = read_le16(bytes.data() + 10u);
    if (version != 3u || header_type != 1u) {
        throw Error("Unsupported SCE container version/type in " + source_name);
    }
    const std::uint64_t elf_filesize = read_le64(bytes.data() + 0x18u);
    const std::uint64_t elf_off = read_le64(bytes.data() + 0x40u);
    const std::uint64_t ph_off = read_le64(bytes.data() + 0x48u);
    const std::uint64_t sh_off = read_le64(bytes.data() + 0x50u);
    const std::uint64_t seg_off = read_le64(bytes.data() + 0x58u);
    if (elf_off + 52u > bytes.size()) throw Error("Truncated FSELF ELF header in " + source_name);

    const std::uint16_t phnum = read_le16(bytes.data() + elf_off + 44u);
    const std::uint16_t phentsize = read_le16(bytes.data() + elf_off + 42u);
    const std::uint16_t shnum = read_le16(bytes.data() + elf_off + 48u);
    const std::uint16_t shentsize = read_le16(bytes.data() + elf_off + 46u);
    const std::uint32_t e_phoff = read_le32(bytes.data() + elf_off + 28u);
    const std::uint32_t e_shoff = read_le32(bytes.data() + elf_off + 32u);

    std::size_t out_size = static_cast<std::size_t>(elf_filesize);
    out_size = std::max<std::size_t>(out_size, 52u);
    if (e_phoff != 0u) out_size = std::max<std::size_t>(out_size, e_phoff + static_cast<std::size_t>(phnum) * phentsize);
    if (e_shoff != 0u) out_size = std::max<std::size_t>(out_size, e_shoff + static_cast<std::size_t>(shnum) * shentsize);

    for (std::uint16_t i = 0; i < phnum; ++i) {
        const std::size_t p_idx = static_cast<std::size_t>(ph_off) + static_cast<std::size_t>(i) * phentsize;
        const std::uint32_t f_off = read_le32(bytes.data() + p_idx + 4u);
        const std::uint32_t f_sz = read_le32(bytes.data() + p_idx + 16u);
        out_size = std::max<std::size_t>(out_size, static_cast<std::size_t>(f_off) + f_sz);
    }

    std::vector<std::uint8_t> elf(out_size, 0u);
    std::memcpy(elf.data(), bytes.data() + elf_off, 52u);
    if (phnum > 0u && e_phoff != 0u) {
        const std::size_t ph_bytes = static_cast<std::size_t>(phnum) * phentsize;
        std::memcpy(elf.data() + e_phoff, bytes.data() + ph_off, ph_bytes);
    }
    if (shnum > 0u && sh_off != 0u && e_shoff != 0u) {
        const std::size_t sh_bytes = static_cast<std::size_t>(shnum) * shentsize;
        std::memcpy(elf.data() + e_shoff, bytes.data() + sh_off, sh_bytes);
    }

    for (std::uint16_t i = 0; i < phnum; ++i) {
        const std::size_t s_idx = static_cast<std::size_t>(seg_off) + static_cast<std::size_t>(i) * 32u;
        const std::size_t p_idx = static_cast<std::size_t>(ph_off) + static_cast<std::size_t>(i) * phentsize;
        const std::uint64_t self_seg_off = read_le64(bytes.data() + s_idx + 0u);
        const std::uint64_t self_seg_sz = read_le64(bytes.data() + s_idx + 8u);
        const std::uint32_t comp = read_le32(bytes.data() + s_idx + 16u);
        const std::uint32_t enc = read_le32(bytes.data() + s_idx + 24u);
        if (enc != 2u) {
            throw Error("Encrypted SELF segment in " + source_name + " (decrypt with vita-unmake-fself first)");
        }
        if (comp != 1u) {
            throw Error("Compressed SELF segment (comp=" + std::to_string(comp) + ") in " + source_name);
        }
        const std::uint32_t elf_seg_off = read_le32(bytes.data() + p_idx + 4u);
        const std::uint32_t elf_seg_sz = read_le32(bytes.data() + p_idx + 16u);
        const std::size_t copy_sz = std::min<std::size_t>(static_cast<std::size_t>(self_seg_sz), elf_seg_sz);
        if (self_seg_off + copy_sz > bytes.size() || elf_seg_off + copy_sz > elf.size()) {
            throw Error("Out-of-bounds FSELF segment copy in " + source_name);
        }
        if (copy_sz > 0u) {
            std::memcpy(elf.data() + elf_seg_off, bytes.data() + self_seg_off, copy_sz);
        }
    }
    return elf;
}
} // namespace

VitaElfImage VitaElfImage::from_file(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw Error("Cannot open ELF file: " + path.string());
    const auto sz = in.tellg();
    if (sz < 52) throw Error("File too small to be a 32-bit ELF: " + path.string());
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(sz));
    if (!in.read(reinterpret_cast<char *>(data.data()), sz)) {
        throw Error("Failed reading ELF file: " + path.string());
    }
    return from_bytes(std::move(data), path.filename().string());
}

VitaElfImage VitaElfImage::from_bytes(std::vector<std::uint8_t> bytes, std::string source_name) {
    VitaElfImage img;
    img.bytes_ = unwrap_fself_if_needed(std::move(bytes), source_name);
    img.source_name_ = std::move(source_name);
    img.parse();
    return img;
}

std::span<const std::uint8_t> VitaElfImage::checked_span(std::size_t offset, std::size_t length) const {
    if (offset > bytes_.size() || length > bytes_.size() - offset) {
        throw Error("ELF out-of-bounds read in " + source_name_);
    }
    return std::span<const std::uint8_t>(bytes_.data() + offset, length);
}

void VitaElfImage::parse() {
    if (bytes_.size() < 52u) throw Error("ELF header truncated");
    const auto hdr = checked_span(0u, 52u);
    if (read_le32(hdr.data()) != kElfMagic) throw Error("Invalid ELF magic (expected decrypted ELF, not FSELF/SELF)");
    if (hdr[4] != 1u || hdr[5] != 1u) throw Error("Expected 32-bit little-endian ELF");

    type_ = read_le16(hdr.data() + 16u);
    machine_ = read_le16(hdr.data() + 18u);
    if (machine_ != kElfMachineArm) {
        throw Error("Expected ARM ELF (e_machine=40), got " + std::to_string(machine_));
    }
    entry_ = read_le32(hdr.data() + 24u);
    const std::uint32_t phoff = read_le32(hdr.data() + 28u);
    const std::uint32_t shoff = read_le32(hdr.data() + 32u);
    flags_ = read_le32(hdr.data() + 36u);
    const std::uint16_t phentsize = read_le16(hdr.data() + 42u);
    const std::uint16_t phnum = read_le16(hdr.data() + 44u);
    const std::uint16_t shentsize = read_le16(hdr.data() + 46u);
    const std::uint16_t shnum = read_le16(hdr.data() + 48u);
    const std::uint16_t shstrndx = read_le16(hdr.data() + 50u);

    segments_.reserve(phnum);
    for (std::uint16_t i = 0; i < phnum; ++i) {
        if (phentsize < 32u) throw Error("Invalid program header size");
        const auto ph = checked_span(static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize, 32u);
        VitaElfSegment seg;
        seg.type = read_le32(ph.data() + 0u);
        seg.offset = read_le32(ph.data() + 4u);
        seg.vaddr = read_le32(ph.data() + 8u);
        seg.paddr = read_le32(ph.data() + 12u);
        seg.file_size = read_le32(ph.data() + 16u);
        seg.memory_size = read_le32(ph.data() + 20u);
        seg.flags = read_le32(ph.data() + 24u);
        seg.alignment = read_le32(ph.data() + 28u);
        segments_.push_back(seg);
    }

    if (shnum > 0u && shoff != 0u) {
        if (shentsize < 40u) throw Error("Invalid section header size");
        sections_.reserve(shnum);
        for (std::uint16_t i = 0; i < shnum; ++i) {
            const auto sh = checked_span(static_cast<std::size_t>(shoff) + static_cast<std::size_t>(i) * shentsize, 40u);
            VitaElfSection sec;
            sec.info = read_le32(sh.data() + 0u); // Temporarily store sh_name offset
            sec.type = read_le32(sh.data() + 4u);
            sec.flags = read_le32(sh.data() + 8u);
            sec.address = read_le32(sh.data() + 12u);
            sec.offset = read_le32(sh.data() + 16u);
            sec.size = read_le32(sh.data() + 20u);
            sec.link = read_le32(sh.data() + 24u);
            const std::uint32_t real_info = read_le32(sh.data() + 28u);
            sec.alignment = read_le32(sh.data() + 32u);
            sec.entry_size = read_le32(sh.data() + 36u);
            const std::uint32_t name_off = sec.info;
            sec.info = real_info;
            if (shstrndx < shnum) {
                const auto str_sh = checked_span(
                    static_cast<std::size_t>(shoff) + static_cast<std::size_t>(shstrndx) * shentsize, 40u);
                const std::uint32_t str_off = read_le32(str_sh.data() + 16u);
                const std::uint32_t str_sz = read_le32(str_sh.data() + 20u);
                if (name_off < str_sz) {
                    const auto table = checked_span(str_off, str_sz);
                    std::size_t end = name_off;
                    while (end < table.size() && table[end] != 0u) ++end;
                    sec.name.assign(reinterpret_cast<const char *>(table.data() + name_off), end - name_off);
                }
            }
            sections_.push_back(std::move(sec));
        }
    }
}

std::vector<std::uint32_t> VitaElfImage::segment_runtime_addresses(std::uint32_t load_base) const {
    std::vector<std::uint32_t> out;
    out.reserve(segments_.size());
    std::uint32_t cursor = load_base;
    for (const auto &seg : segments_) {
        if (seg.type != kPtLoad) {
            out.push_back(0u);
            continue;
        }
        if (seg.vaddr != 0u) {
            out.push_back(seg.vaddr);
            cursor = std::max(cursor, (seg.vaddr + seg.memory_size + 0xFFFu) & ~0xFFFu);
        } else {
            out.push_back(cursor);
            cursor = (cursor + seg.memory_size + 0xFFFu) & ~0xFFFu;
        }
    }
    return out;
}

std::uint32_t VitaElfImage::segment_runtime_address(std::size_t segment_index, std::uint32_t load_base) const {
    const auto addrs = segment_runtime_addresses(load_base);
    if (segment_index >= addrs.size()) throw Error("Segment index out of range");
    return addrs[segment_index];
}

std::uint32_t VitaElfImage::resolve_sce_pointer(
    std::uint32_t raw, const std::vector<std::uint32_t> &seg_addrs) const noexcept {
    if (raw == 0u) return 0u;
    for (std::size_t i = 0; i < segments_.size(); ++i) {
        if (segments_[i].type == kPtLoad && seg_addrs[i] != 0u) {
            if (raw >= seg_addrs[i] && raw < seg_addrs[i] + segments_[i].memory_size) {
                return raw;
            }
        }
    }
    const std::uint32_t seg_idx = raw >> 30u;
    const std::uint32_t off = raw & 0x3FFFFFFFu;
    std::size_t load_seen = 0;
    for (std::size_t i = 0; i < segments_.size(); ++i) {
        if (segments_[i].type != kPtLoad) continue;
        if (load_seen == seg_idx) {
            return seg_addrs[i] + off;
        }
        ++load_seen;
    }
    return raw;
}

void VitaElfImage::load_into(GuestMemory &memory, std::uint32_t load_base) const {
    const auto seg_addrs = segment_runtime_addresses(load_base);
    for (std::size_t i = 0; i < segments_.size(); ++i) {
        const auto &seg = segments_[i];
        if (seg.type != kPtLoad || seg.memory_size == 0u) continue;
        const std::uint32_t base = seg_addrs[i];
        const bool writable = (seg.flags & kPfWrite) != 0u || is_sce_elf();
        const bool executable = (seg.flags & kPfExec) != 0u;
        const MemBlockType btype = executable ? MemBlockType::CodeRx : MemBlockType::UserRw;
        memory.map_fixed(base, seg.memory_size, "elf_seg_" + std::to_string(i), btype, writable, executable);
        if (seg.file_size > 0u) {
            const auto span = checked_span(seg.offset, seg.file_size);
            memory.write_bytes(base, span);
        }
    }
}

VitaRelocationStats VitaElfImage::apply_relocations(GuestMemory &memory, std::uint32_t load_base) const {
    VitaRelocationStats stats{};
    const auto seg_addrs = segment_runtime_addresses(load_base);
    const std::uint32_t base_delta = (segments_.empty() || segments_[0].vaddr == 0u) ? load_base : 0u;

    auto apply_arm_rel = [&](std::uint32_t patch_addr, std::uint32_t rtype, std::uint32_t sym_val, std::int32_t addend) {
        ++stats.total;
        if (!memory.is_mapped(patch_addr, 4u)) {
            ++stats.invalid;
            return;
        }
        switch (rtype) {
        case kR_ARM_NONE:
            ++stats.applied;
            break;
        case kR_ARM_ABS32:
        case kR_ARM_TARGET1: {
            const std::uint32_t val = memory.read32(patch_addr);
            memory.write32(patch_addr, val + sym_val + static_cast<std::uint32_t>(addend));
            ++stats.applied;
            break;
        }
        case kR_ARM_REL32: {
            const std::uint32_t val = memory.read32(patch_addr);
            memory.write32(patch_addr, val + sym_val + static_cast<std::uint32_t>(addend) - patch_addr);
            ++stats.applied;
            break;
        }
        case kR_ARM_CALL:
        case kR_ARM_JUMP24: {
            const std::uint32_t insn = memory.read32(patch_addr);
            const std::int32_t cur_off = sign_extend(insn & 0x00FFFFFFu, 24) << 2;
            const std::int32_t target = static_cast<std::int32_t>(sym_val) + addend + cur_off;
            const std::int32_t new_off = (target - static_cast<std::int32_t>(patch_addr)) >> 2;
            memory.write32(patch_addr, (insn & 0xFF000000u) | (static_cast<std::uint32_t>(new_off) & 0x00FFFFFFu));
            ++stats.applied;
            break;
        }
        case kR_ARM_MOVW_ABS_NC:
        case kR_ARM_MOVT_ABS: {
            const std::uint32_t insn = memory.read32(patch_addr);
            const std::uint32_t full = sym_val + static_cast<std::uint32_t>(addend);
            const std::uint16_t imm16 = (rtype == kR_ARM_MOVT_ABS) ? static_cast<std::uint16_t>(full >> 16u)
                                                                   : static_cast<std::uint16_t>(full & 0xFFFFu);
            const std::uint32_t patched = (insn & 0xFFF0F000u) | ((static_cast<std::uint32_t>(imm16 & 0xF000u)) << 4u) |
                                          (imm16 & 0x0FFFu);
            memory.write32(patch_addr, patched);
            ++stats.applied;
            break;
        }
        case kR_ARM_THM_CALL:
        case kR_ARM_THM_MOVW_ABS_NC:
        case kR_ARM_THM_MOVT_ABS:
            ++stats.unsupported;
            break;
        default:
            ++stats.unsupported;
            break;
        }
    };

    for (const auto &sec : sections_) {
        if (sec.type == kShtRel && sec.entry_size >= 8u) {
            const std::size_t count = sec.size / sec.entry_size;
            for (std::size_t i = 0; i < count; ++i) {
                const auto rec = checked_span(sec.offset + i * sec.entry_size, 8u);
                const std::uint32_t r_offset = read_le32(rec.data()) + base_delta;
                const std::uint32_t r_info = read_le32(rec.data() + 4u);
                apply_arm_rel(r_offset, r_info & 0xFFu, base_delta, 0);
            }
        } else if (sec.type == kShtRela && sec.entry_size >= 12u) {
            const std::size_t count = sec.size / sec.entry_size;
            for (std::size_t i = 0; i < count; ++i) {
                const auto rec = checked_span(sec.offset + i * sec.entry_size, 12u);
                const std::uint32_t r_offset = read_le32(rec.data()) + base_delta;
                const std::uint32_t r_info = read_le32(rec.data() + 4u);
                const auto r_addend = static_cast<std::int32_t>(read_le32(rec.data() + 8u));
                apply_arm_rel(r_offset, r_info & 0xFFu, base_delta, r_addend);
            }
        } else if (sec.type == kShtSceRela) {
            // SCE packed relocations: 8-byte short form or 12-byte long form.
            std::size_t pos = 0;
            while (pos + 8u <= sec.size) {
                const auto rec = checked_span(sec.offset + pos, 8u);
                const std::uint32_t w0 = read_le32(rec.data());
                const std::uint32_t w1 = read_le32(rec.data() + 4u);
                const bool is_short = (w0 & 0xFu) == 1u;
                const std::uint32_t rtype = (w0 >> 4u) & 0xFFu;
                const std::uint32_t patch_seg = (w0 >> 12u) & 0xFu;
                const std::uint32_t sym_seg = (w0 >> 16u) & 0xFu;
                if (is_short) {
                    const std::uint32_t patch_off = w1 & 0x0FFFFFFFu;
                    const std::uint32_t patch_addr =
                        (patch_seg < seg_addrs.size() ? seg_addrs[patch_seg] : load_base) + patch_off;
                    const std::uint32_t sym_base = sym_seg < seg_addrs.size() ? seg_addrs[sym_seg] : load_base;
                    apply_arm_rel(patch_addr, rtype, sym_base, 0);
                    pos += 8u;
                } else {
                    if (pos + 12u > sec.size) break;
                    const auto rec12 = checked_span(sec.offset + pos, 12u);
                    const std::uint32_t w2 = read_le32(rec12.data() + 8u);
                    const std::uint32_t patch_addr =
                        (patch_seg < seg_addrs.size() ? seg_addrs[patch_seg] : load_base) + w1;
                    const std::uint32_t sym_base = sym_seg < seg_addrs.size() ? seg_addrs[sym_seg] : load_base;
                    apply_arm_rel(patch_addr, rtype, sym_base, static_cast<std::int32_t>(w2));
                    pos += 12u;
                }
            }
        }
    }
    return stats;
}

std::optional<VitaModuleInfo> VitaElfImage::find_module_info(
    const GuestMemory &memory, std::uint32_t load_base) const {
    const auto seg_addrs = segment_runtime_addresses(load_base);
    std::uint32_t info_addr = 0u;

    for (const auto &sec : sections_) {
        if (sec.name == ".sceModuleInfo.rodata" && sec.size >= 0x54u) {
            info_addr = sec.address != 0u ? sec.address : (seg_addrs[0] + sec.offset);
            break;
        }
    }

    if (info_addr == 0u && is_sce_elf() && entry_ != 0u) {
        info_addr = resolve_sce_pointer(entry_, seg_addrs);
    }

    if (info_addr == 0u || !memory.is_mapped(info_addr, 0x54u)) return std::nullopt;

    VitaModuleInfo info{};
    info.info_vaddr = info_addr;
    info.attributes = memory.read16(info_addr + 0x00u);
    info.minor_version = memory.read8(info_addr + 0x02u);
    info.major_version = memory.read8(info_addr + 0x03u);

    char name_buf[28]{};
    for (std::uint32_t i = 0; i < 27u; ++i) {
        name_buf[i] = static_cast<char>(memory.read8(info_addr + 0x04u + i));
    }
    info.name = std::string(name_buf);
    info.type = memory.read8(info_addr + 0x1Fu);
    info.gp = memory.read32(info_addr + 0x20u);
    info.ent_top = resolve_sce_pointer(memory.read32(info_addr + 0x24u), seg_addrs);
    info.ent_end = resolve_sce_pointer(memory.read32(info_addr + 0x28u), seg_addrs);
    info.stub_top = resolve_sce_pointer(memory.read32(info_addr + 0x2Cu), seg_addrs);
    info.stub_end = resolve_sce_pointer(memory.read32(info_addr + 0x30u), seg_addrs);
    info.module_nid = memory.read32(info_addr + 0x34u);

    if (memory.is_mapped(info_addr, 0x5Cu)) {
        info.module_start = resolve_sce_pointer(memory.read32(info_addr + 0x44u), seg_addrs);
        info.module_stop = resolve_sce_pointer(memory.read32(info_addr + 0x48u), seg_addrs);
        info.exidx_start = resolve_sce_pointer(memory.read32(info_addr + 0x4Cu), seg_addrs);
        info.exidx_end = resolve_sce_pointer(memory.read32(info_addr + 0x50u), seg_addrs);
        info.extab_start = resolve_sce_pointer(memory.read32(info_addr + 0x54u), seg_addrs);
        info.extab_end = resolve_sce_pointer(memory.read32(info_addr + 0x58u), seg_addrs);
    }
    return info;
}

std::uint32_t VitaElfImage::effective_entry(const GuestMemory &memory, std::uint32_t load_base) const {
    if (const auto mod = find_module_info(memory, load_base)) {
        if (mod->module_start != 0u) {
            std::uint32_t start = mod->module_start;
            // Sony's SNC linker clears bit 0 of module_start; recover Thumb bit from .ARM.exidx if present.
            if ((start & 1u) == 0u && mod->exidx_start != 0u && mod->exidx_end > mod->exidx_start) {
                for (std::uint32_t ea = mod->exidx_start; ea + 8u <= mod->exidx_end; ea += 8u) {
                    if (!memory.is_mapped(ea, 8u)) break;
                    const std::uint32_t w0 = memory.read32(ea);
                    const std::int32_t rel = sign_extend(w0 & 0x7FFFFFFFu, 31);
                    const std::uint32_t fn_addr = static_cast<std::uint32_t>(static_cast<std::int32_t>(ea) + rel);
                    if ((fn_addr & ~1u) == start) return fn_addr;
                }
            }
            return start;
        }
    }
    const auto seg_addrs = segment_runtime_addresses(load_base);
    return resolve_sce_pointer(entry_, seg_addrs);
}

std::vector<VitaImport> VitaElfImage::scan_module_imports(
    const GuestMemory &memory, const VitaModuleInfo &module, std::uint32_t load_base, bool variables) const {
    std::vector<VitaImport> out;
    if (module.stub_top == 0u || module.stub_end <= module.stub_top) return out;
    const auto seg_addrs = segment_runtime_addresses(load_base);

    std::uint32_t cursor = module.stub_top;
    while (cursor + 0x2Cu <= module.stub_end && memory.is_mapped(cursor, 0x2Cu)) {
        const std::uint8_t struct_size = memory.read8(cursor + 0x00u);
        if (struct_size != 0x2Cu && struct_size != 0x34u) break;
        if (!memory.is_mapped(cursor, struct_size)) break;

        const std::uint16_t count = memory.read16(cursor + (variables ? 0x08u : 0x06u));
        std::uint32_t module_nid = 0u;
        std::uint32_t lib_name_ptr = 0u;
        std::uint32_t nid_table_ptr = 0u;
        std::uint32_t entry_table_ptr = 0u;

        if (struct_size == 0x2Cu) {
            lib_name_ptr = resolve_sce_pointer(memory.read32(cursor + 0x10u), seg_addrs);
            nid_table_ptr = resolve_sce_pointer(memory.read32(cursor + (variables ? 0x1Cu : 0x14u)), seg_addrs);
            entry_table_ptr = resolve_sce_pointer(memory.read32(cursor + (variables ? 0x20u : 0x18u)), seg_addrs);
        } else {
            module_nid = memory.read32(cursor + 0x10u);
            lib_name_ptr = resolve_sce_pointer(memory.read32(cursor + 0x14u), seg_addrs);
            nid_table_ptr = resolve_sce_pointer(memory.read32(cursor + (variables ? 0x24u : 0x1Cu)), seg_addrs);
            entry_table_ptr = resolve_sce_pointer(memory.read32(cursor + (variables ? 0x28u : 0x20u)), seg_addrs);
        }

        const std::string lib_name =
            (lib_name_ptr != 0u && memory.is_mapped(lib_name_ptr)) ? memory.read_c_string(lib_name_ptr) : "<unknown>";

        for (std::uint16_t i = 0; i < count; ++i) {
            const std::uint32_t nid_addr = nid_table_ptr + static_cast<std::uint32_t>(i) * 4u;
            const std::uint32_t ent_addr = entry_table_ptr + static_cast<std::uint32_t>(i) * 4u;
            if (!memory.is_mapped(nid_addr, 4u) || !memory.is_mapped(ent_addr, 4u)) break;
            const std::uint32_t nid = memory.read32(nid_addr);
            // Variable stubs load their pointer directly from the entry table slot.
            const std::uint32_t stub_addr =
                variables ? ent_addr : resolve_sce_pointer(memory.read32(ent_addr), seg_addrs);
            out.push_back(VitaImport{lib_name, module_nid, nid, stub_addr});
        }
        cursor += struct_size;
    }
    return out;
}

std::vector<VitaImport> VitaElfImage::scan_imports(
    const GuestMemory &memory, const VitaModuleInfo &module, std::uint32_t load_base) const {
    return scan_module_imports(memory, module, load_base, false);
}

std::vector<VitaImport> VitaElfImage::scan_var_imports(
    const GuestMemory &memory, const VitaModuleInfo &module, std::uint32_t load_base) const {
    return scan_module_imports(memory, module, load_base, true);
}

} // namespace vitarecomp
