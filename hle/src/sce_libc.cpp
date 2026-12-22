#include "vitahle/hle_runtime.hpp"
#include "vitarecomp/guest_execution.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitahle {

namespace {

// Simple guest-space heap allocator backed by 16 MiB GuestMemory blocks.
struct GuestHeap {
    struct Block {
        std::uint32_t addr{};
        std::uint32_t size{};
        bool used{false};
    };

    std::uint32_t cursor{0};
    std::uint32_t limit{0};
    std::unordered_map<std::uint32_t, std::uint32_t> alloc_sizes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> free_list;

    std::uint32_t alloc(vitarecomp::GuestMemory &mem, std::uint32_t size, std::uint32_t align = 16u) {
        const std::uint32_t req = std::max(16u, (size + 15u) & ~15u);
        const std::uint32_t a = std::max(16u, align);

        for (auto it = free_list.begin(); it != free_list.end(); ++it) {
            if (it->second >= req && (it->first % a) == 0u) {
                const std::uint32_t addr = it->first;
                alloc_sizes[addr] = it->second;
                free_list.erase(it);
                return addr;
            }
        }

        const std::uint32_t aligned = (cursor + a - 1u) & ~(a - 1u);
        if (cursor == 0u || aligned + req > limit) {
            const std::uint32_t slab_sz = std::max(16u * 1024u * 1024u, (req + 0xFFFFu) & ~0xFFFu);
            const std::int32_t uid = mem.alloc_memblock("sceLibcHeap", vitarecomp::MemBlockType::UserRw, slab_sz);
            const auto *blk = mem.find_memblock(uid);
            cursor = blk->base;
            limit = blk->base + blk->size;
        }
        const std::uint32_t addr = (cursor + a - 1u) & ~(a - 1u);
        cursor = addr + req;
        alloc_sizes[addr] = req;
        return addr;
    }

    void free_ptr(std::uint32_t addr) {
        if (addr == 0u) return;
        const auto it = alloc_sizes.find(addr);
        if (it != alloc_sizes.end()) {
            free_list.emplace_back(addr, it->second);
            alloc_sizes.erase(it);
        }
    }

    std::uint32_t realloc_ptr(vitarecomp::GuestMemory &mem, std::uint32_t addr, std::uint32_t new_size) {
        if (addr == 0u) return alloc(mem, new_size);
        if (new_size == 0u) {
            free_ptr(addr);
            return 0u;
        }
        const auto it = alloc_sizes.find(addr);
        const std::uint32_t old_sz = (it != alloc_sizes.end()) ? it->second : 0u;
        if (new_size <= old_sz) return addr;
        const std::uint32_t next = alloc(mem, new_size);
        for (std::uint32_t i = 0; i < old_sz; ++i) {
            mem.write8(next + i, mem.read8(addr + i));
        }
        free_ptr(addr);
        return next;
    }
};

GuestHeap g_heap;
std::uint32_t g_rand_state = 1u;

bool format_guest_printf(vitarecomp::Runtime &rt, const vitarecomp::ArmContext &ctx,
                         const std::string &format, bool use_va_list,
                         std::uint32_t first_reg, std::uint32_t va_ap,
                         std::string &out) {
    auto &mem = rt.memory();
    std::uint32_t reg_idx = first_reg;
    std::uint32_t stack_off = 0u;
    std::uint32_t ap = va_ap;

    auto next_u32 = [&]() -> std::uint32_t {
        if (use_va_list) {
            const std::uint32_t v = mem.is_mapped(ap, 4u) ? mem.read32(ap) : 0u;
            ap += 4u;
            return v;
        }
        if (reg_idx < 4u) {
            return ctx.gpr[reg_idx++];
        }
        const std::uint32_t addr = ctx.sp() + stack_off;
        stack_off += 4u;
        return mem.is_mapped(addr, 4u) ? mem.read32(addr) : 0u;
    };

    auto next_u64 = [&]() -> std::uint64_t {
        if (use_va_list) {
            ap = (ap + 7u) & ~7u;
            const std::uint64_t v = mem.is_mapped(ap, 8u) ? mem.read64(ap) : 0ull;
            ap += 8u;
            return v;
        }
        if (reg_idx < 4u && (reg_idx & 1u) != 0u) {
            ++reg_idx;
        }
        if (reg_idx <= 2u) {
            const std::uint64_t lo = ctx.gpr[reg_idx];
            const std::uint64_t hi = ctx.gpr[reg_idx + 1u];
            reg_idx += 2u;
            return (hi << 32u) | lo;
        }
        stack_off = (stack_off + 7u) & ~7u;
        const std::uint32_t addr = ctx.sp() + stack_off;
        stack_off += 8u;
        return mem.is_mapped(addr, 8u) ? mem.read64(addr) : 0ull;
    };

    auto append_padded = [&](const std::string &item, unsigned width, bool left_align, char pad_char) {
        if (item.size() < width) {
            const std::size_t pad = width - item.size();
            if (left_align) {
                out += item;
                out.append(pad, ' ');
            } else {
                out.append(pad, pad_char);
                out += item;
            }
        } else {
            out += item;
        }
    };

    out.clear();
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') {
            out += format[i];
            continue;
        }
        if (++i == format.size()) {
            return false;
        }
        if (format[i] == '%') {
            out += '%';
            continue;
        }

        bool left_align = false;
        bool plus_sign = false;
        bool space_sign = false;
        bool alt_form = false;
        bool zero_pad = false;
        while (i < format.size()) {
            const char f = format[i];
            if (f == '-') left_align = true;
            else if (f == '+') plus_sign = true;
            else if (f == ' ') space_sign = true;
            else if (f == '#') alt_form = true;
            else if (f == '0') zero_pad = true;
            else break;
            ++i;
        }

        unsigned width = 0;
        if (i < format.size() && format[i] == '*') {
            ++i;
            const auto w = static_cast<std::int32_t>(next_u32());
            if (w < 0) {
                left_align = true;
                width = static_cast<unsigned>(std::min<std::int64_t>(4096, -static_cast<std::int64_t>(w)));
            } else {
                width = static_cast<unsigned>(std::min<std::int32_t>(4096, w));
            }
        } else {
            while (i < format.size() && format[i] >= '0' && format[i] <= '9') {
                if (width > 4096u) return false;
                width = width * 10u + static_cast<unsigned>(format[i++] - '0');
            }
        }

        int precision = -1;
        if (i < format.size() && format[i] == '.') {
            ++i;
            if (i < format.size() && format[i] == '*') {
                ++i;
                const auto p = static_cast<std::int32_t>(next_u32());
                precision = p >= 0 ? std::min(4096, p) : -1;
            } else {
                precision = 0;
                while (i < format.size() && format[i] >= '0' && format[i] <= '9') {
                    if (precision > 4096) return false;
                    precision = precision * 10 + (format[i++] - '0');
                }
            }
        }

        enum class LengthMod { Default, Char, Short, Long, LongLong } len = LengthMod::Default;
        if (i < format.size()) {
            if (format[i] == 'h') {
                ++i;
                if (i < format.size() && format[i] == 'h') {
                    ++i;
                    len = LengthMod::Char;
                } else {
                    len = LengthMod::Short;
                }
            } else if (format[i] == 'l') {
                ++i;
                if (i < format.size() && format[i] == 'l') {
                    ++i;
                    len = LengthMod::LongLong;
                } else {
                    len = LengthMod::Long;
                }
            } else if (format[i] == 'z' || format[i] == 't') {
                ++i;
                len = LengthMod::Long;
            } else if (format[i] == 'j') {
                ++i;
                len = LengthMod::LongLong;
            }
        }

        if (i >= format.size()) {
            return false;
        }
        const char conv = format[i];

        auto build_c_spec = [&](const char *len_str, char target_conv) {
            std::string spec = "%";
            if (left_align) spec += '-';
            if (plus_sign) spec += '+';
            if (space_sign) spec += ' ';
            if (alt_form) spec += '#';
            if (zero_pad && !left_align) spec += '0';
            if (width > 0u) spec += std::to_string(width);
            if (precision >= 0) {
                spec += '.';
                spec += std::to_string(precision);
            }
            spec += len_str;
            spec += target_conv;
            return spec;
        };

        auto format_host = [&](auto &&...args) {
            char stack_buf[512];
            const int n = std::snprintf(stack_buf, sizeof(stack_buf), args...);
            if (n < 0) return false;
            if (static_cast<std::size_t>(n) < sizeof(stack_buf)) {
                out.append(stack_buf, static_cast<std::size_t>(n));
                return true;
            }
            std::string dyn(static_cast<std::size_t>(n) + 1u, '\0');
            std::snprintf(dyn.data(), dyn.size(), args...);
            out.append(dyn.data(), static_cast<std::size_t>(n));
            return true;
        };

        switch (conv) {
        case 's': {
            const std::uint32_t ptr = next_u32();
            const std::size_t max_len = precision >= 0 ? static_cast<std::size_t>(precision) : (1u << 20);
            std::string s = (ptr != 0u && mem.is_mapped(ptr)) ? mem.read_c_string(ptr, max_len) : "(null)";
            if (ptr == 0u && precision >= 0 && static_cast<std::size_t>(precision) < s.size()) {
                s.resize(static_cast<std::size_t>(precision));
            }
            append_padded(s, width, left_align, ' ');
            break;
        }
        case 'c': {
            const char ch = static_cast<char>(next_u32() & 0xFFu);
            append_padded(std::string(1u, ch), width, left_align, ' ');
            break;
        }
        case 'd':
        case 'i': {
            if (len == LengthMod::LongLong) {
                const auto v = static_cast<long long>(next_u64());
                const std::string spec = build_c_spec("ll", conv);
                if (!format_host(spec.c_str(), v)) return false;
            } else {
                std::int32_t v = static_cast<std::int32_t>(next_u32());
                if (len == LengthMod::Char) v = static_cast<signed char>(v);
                else if (len == LengthMod::Short) v = static_cast<short>(v);
                const std::string spec = build_c_spec("", conv);
                if (!format_host(spec.c_str(), static_cast<int>(v))) return false;
            }
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            if (len == LengthMod::LongLong) {
                const auto v = static_cast<unsigned long long>(next_u64());
                const std::string spec = build_c_spec("ll", conv);
                if (!format_host(spec.c_str(), v)) return false;
            } else {
                std::uint32_t v = next_u32();
                if (len == LengthMod::Char) v &= 0xFFu;
                else if (len == LengthMod::Short) v &= 0xFFFFu;
                const std::string spec = build_c_spec("", conv);
                if (!format_host(spec.c_str(), static_cast<unsigned int>(v))) return false;
            }
            break;
        }
        case 'p': {
            const std::uint32_t v = next_u32();
            char buf[32];
            if (v == 0u) {
                std::snprintf(buf, sizeof(buf), "(nil)");
            } else {
                std::snprintf(buf, sizeof(buf), "0x%x", static_cast<unsigned int>(v));
            }
            append_padded(buf, width, left_align, ' ');
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            const std::uint64_t bits = next_u64();
            double d = 0.0;
            std::memcpy(&d, &bits, sizeof(d));
            const std::string spec = build_c_spec("", conv);
            if (!format_host(spec.c_str(), d)) return false;
            break;
        }
        case 'n': {
            const std::uint32_t ptr = next_u32();
            if (ptr != 0u) {
                if (len == LengthMod::LongLong && mem.is_mapped(ptr, 8u)) {
                    mem.write64(ptr, static_cast<std::uint64_t>(out.size()));
                } else if (mem.is_mapped(ptr, 4u)) {
                    mem.write32(ptr, static_cast<std::uint32_t>(out.size()));
                }
            }
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

std::uint32_t guest_sscanf(vitarecomp::Runtime &rt, const vitarecomp::ArmContext &ctx) {
    auto &mem = rt.memory();
    const std::uint32_t str_ptr = ctx.gpr[0];
    const std::uint32_t fmt_ptr = ctx.gpr[1];
    if (str_ptr == 0u || fmt_ptr == 0u || !mem.is_mapped(str_ptr) || !mem.is_mapped(fmt_ptr)) {
        return UINT32_MAX;
    }
    const std::string input = mem.read_c_string(str_ptr, 1u << 20);
    const std::string fmt = mem.read_c_string(fmt_ptr, 4096u);

    std::size_t pos = 0u;
    std::size_t fi = 0u;
    std::uint32_t arg_idx = 0u;
    int matched = 0;
    bool any_conversion = false;

    auto next_ptr = [&]() -> std::uint32_t {
        if (arg_idx < 2u) {
            return ctx.gpr[2u + arg_idx++];
        }
        const std::uint32_t sp_addr = ctx.sp() + (arg_idx++ - 2u) * 4u;
        return mem.is_mapped(sp_addr, 4u) ? mem.read32(sp_addr) : 0u;
    };

    auto skip_ws = [&]() {
        while (pos < input.size() && std::isspace(static_cast<unsigned char>(input[pos]))) {
            ++pos;
        }
    };

    while (fi < fmt.size()) {
        if (std::isspace(static_cast<unsigned char>(fmt[fi]))) {
            while (fi < fmt.size() && std::isspace(static_cast<unsigned char>(fmt[fi]))) {
                ++fi;
            }
            skip_ws();
            continue;
        }
        if (fmt[fi] != '%') {
            if (pos >= input.size()) {
                return static_cast<std::uint32_t>(matched == 0 && !any_conversion ? -1 : matched);
            }
            if (input[pos] != fmt[fi]) {
                return static_cast<std::uint32_t>(matched);
            }
            ++pos;
            ++fi;
            continue;
        }
        ++fi;
        if (fi >= fmt.size()) break;
        if (fmt[fi] == '%') {
            if (pos >= input.size()) {
                return static_cast<std::uint32_t>(matched == 0 && !any_conversion ? -1 : matched);
            }
            if (input[pos] != '%') {
                return static_cast<std::uint32_t>(matched);
            }
            ++pos;
            ++fi;
            continue;
        }

        bool suppress = false;
        if (fmt[fi] == '*') {
            suppress = true;
            ++fi;
        }

        std::size_t width = 0u;
        while (fi < fmt.size() && fmt[fi] >= '0' && fmt[fi] <= '9') {
            width = width * 10u + static_cast<std::size_t>(fmt[fi++] - '0');
        }

        enum class Len { Def, HH, H, L, LL } len = Len::Def;
        if (fi < fmt.size()) {
            if (fmt[fi] == 'h') {
                ++fi;
                if (fi < fmt.size() && fmt[fi] == 'h') {
                    ++fi;
                    len = Len::HH;
                } else {
                    len = Len::H;
                }
            } else if (fmt[fi] == 'l') {
                ++fi;
                if (fi < fmt.size() && fmt[fi] == 'l') {
                    ++fi;
                    len = Len::LL;
                } else {
                    len = Len::L;
                }
            } else if (fmt[fi] == 'z' || fmt[fi] == 't') {
                ++fi;
                len = Len::L;
            } else if (fmt[fi] == 'j') {
                ++fi;
                len = Len::LL;
            }
        }
        if (fi >= fmt.size()) break;
        const char conv = fmt[fi++];

        auto write_int = [&](std::uint64_t val) {
            if (suppress) return;
            const std::uint32_t dst = next_ptr();
            if (dst == 0u) return;
            switch (len) {
            case Len::HH:
                if (mem.is_mapped(dst, 1u)) mem.write8(dst, static_cast<std::uint8_t>(val));
                break;
            case Len::H:
                if (mem.is_mapped(dst, 2u)) mem.write16(dst, static_cast<std::uint16_t>(val));
                break;
            case Len::LL:
                if (mem.is_mapped(dst, 8u)) mem.write64(dst, val);
                break;
            case Len::Def:
            case Len::L:
                if (mem.is_mapped(dst, 4u)) mem.write32(dst, static_cast<std::uint32_t>(val));
                break;
            }
            ++matched;
        };

        if (conv == 'n') {
            if (!suppress) {
                const std::uint32_t dst = next_ptr();
                if (dst != 0u) {
                    if (len == Len::HH && mem.is_mapped(dst, 1u)) mem.write8(dst, static_cast<std::uint8_t>(pos));
                    else if (len == Len::H && mem.is_mapped(dst, 2u)) mem.write16(dst, static_cast<std::uint16_t>(pos));
                    else if (len == Len::LL && mem.is_mapped(dst, 8u)) mem.write64(dst, static_cast<std::uint64_t>(pos));
                    else if (mem.is_mapped(dst, 4u)) mem.write32(dst, static_cast<std::uint32_t>(pos));
                }
            }
            continue;
        }

        any_conversion = true;
        if (conv != 'c' && conv != '[') {
            skip_ws();
        }
        if (pos >= input.size()) {
            return static_cast<std::uint32_t>(matched == 0 ? -1 : matched);
        }

        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o' || conv == 'p') {
            int base = 10;
            bool is_signed = false;
            if (conv == 'd') is_signed = true;
            else if (conv == 'i') { base = 0; is_signed = true; }
            else if (conv == 'x' || conv == 'X' || conv == 'p') base = 16;
            else if (conv == 'o') base = 8;

            const std::string slice = width > 0u ? input.substr(pos, width) : input.substr(pos);
            char *end = nullptr;
            std::uint64_t val = 0ull;
            if (is_signed) {
                val = static_cast<std::uint64_t>(std::strtoll(slice.c_str(), &end, base));
            } else {
                val = static_cast<std::uint64_t>(std::strtoull(slice.c_str(), &end, base));
            }
            if (end == nullptr || end == slice.c_str()) {
                return static_cast<std::uint32_t>(matched);
            }
            pos += static_cast<std::size_t>(end - slice.c_str());
            write_int(val);
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
                   conv == 'g' || conv == 'G' || conv == 'a' || conv == 'A') {
            const std::string slice = width > 0u ? input.substr(pos, width) : input.substr(pos);
            char *end = nullptr;
            const double d = std::strtod(slice.c_str(), &end);
            if (end == nullptr || end == slice.c_str()) {
                return static_cast<std::uint32_t>(matched);
            }
            pos += static_cast<std::size_t>(end - slice.c_str());
            if (!suppress) {
                const std::uint32_t dst = next_ptr();
                if (dst != 0u) {
                    if (len == Len::L || len == Len::LL) {
                        std::uint64_t bits = 0ull;
                        std::memcpy(&bits, &d, sizeof(bits));
                        if (mem.is_mapped(dst, 8u)) mem.write64(dst, bits);
                    } else {
                        const float f = static_cast<float>(d);
                        std::uint32_t bits = 0u;
                        std::memcpy(&bits, &f, sizeof(bits));
                        if (mem.is_mapped(dst, 4u)) mem.write32(dst, bits);
                    }
                }
                ++matched;
            }
        } else if (conv == 'c') {
            const std::size_t count = width > 0u ? width : 1u;
            if (pos + count > input.size()) {
                return static_cast<std::uint32_t>(matched);
            }
            if (!suppress) {
                const std::uint32_t dst = next_ptr();
                if (dst != 0u && mem.is_mapped(dst, count)) {
                    mem.write_bytes(dst, std::span(reinterpret_cast<const std::uint8_t *>(input.data() + pos), count));
                }
                ++matched;
            }
            pos += count;
        } else if (conv == 's') {
            const std::size_t max_chars = width > 0u ? width : (input.size() - pos);
            const std::size_t start = pos;
            while (pos < input.size() && (pos - start) < max_chars &&
                   !std::isspace(static_cast<unsigned char>(input[pos]))) {
                ++pos;
            }
            if (pos == start) {
                return static_cast<std::uint32_t>(matched);
            }
            if (!suppress) {
                const std::uint32_t dst = next_ptr();
                const std::size_t n = pos - start;
                if (dst != 0u && mem.is_mapped(dst, n + 1u)) {
                    mem.write_bytes(dst, std::span(reinterpret_cast<const std::uint8_t *>(input.data() + start), n));
                    mem.write8(dst + static_cast<std::uint32_t>(n), 0u);
                }
                ++matched;
            }
        } else if (conv == '[') {
            bool negate = false;
            if (fi < fmt.size() && fmt[fi] == '^') {
                negate = true;
                ++fi;
            }
            bool allowed[256]{};
            if (fi < fmt.size() && fmt[fi] == ']') {
                allowed[static_cast<unsigned char>(']')] = true;
                ++fi;
            }
            while (fi < fmt.size() && fmt[fi] != ']') {
                if (fi + 2u < fmt.size() && fmt[fi + 1u] == '-' && fmt[fi + 2u] != ']') {
                    const auto lo = static_cast<unsigned char>(fmt[fi]);
                    const auto hi = static_cast<unsigned char>(fmt[fi + 2u]);
                    for (unsigned ch = lo; ch <= hi; ++ch) {
                        allowed[ch] = true;
                    }
                    fi += 3u;
                } else {
                    allowed[static_cast<unsigned char>(fmt[fi])] = true;
                    ++fi;
                }
            }
            if (fi < fmt.size() && fmt[fi] == ']') {
                ++fi;
            }
            if (negate) {
                for (bool &b : allowed) b = !b;
                allowed[0] = false;
            }
            const std::size_t max_chars = width > 0u ? width : (input.size() - pos);
            const std::size_t start = pos;
            while (pos < input.size() && (pos - start) < max_chars &&
                   allowed[static_cast<unsigned char>(input[pos])]) {
                ++pos;
            }
            if (pos == start) {
                return static_cast<std::uint32_t>(matched);
            }
            if (!suppress) {
                const std::uint32_t dst = next_ptr();
                const std::size_t n = pos - start;
                if (dst != 0u && mem.is_mapped(dst, n + 1u)) {
                    mem.write_bytes(dst, std::span(reinterpret_cast<const std::uint8_t *>(input.data() + start), n));
                    mem.write8(dst + static_cast<std::uint32_t>(n), 0u);
                }
                ++matched;
            }
        } else {
            return static_cast<std::uint32_t>(matched);
        }
    }
    return static_cast<std::uint32_t>(matched);
}

} // namespace

void register_sce_libc_and_libm(vitarecomp::Runtime &runtime) {
    // Variable imports: SceLibc::_Touptab (NID 0x36878958) and SceLibKernel::__stack_chk_guard (NID 0x93B8AA67).
    {
        const std::int32_t var_uid = runtime.memory().alloc_memblock(
            "sceLibcVars", vitarecomp::MemBlockType::UserRw, 4096u);
        const auto *var_blk = runtime.memory().find_memblock(var_uid);
        if (var_blk != nullptr) {
            constexpr std::int32_t kMinIdx = -128;
            constexpr std::int32_t kMaxIdx = 255;
            const std::uint32_t touptab_zero = var_blk->base + static_cast<std::uint32_t>(-kMinIdx * 2);
            for (std::int32_t i = kMinIdx; i <= kMaxIdx; ++i) {
                const std::uint16_t val =
                    (i == -1) ? 0xFFFFu : static_cast<std::uint16_t>(std::toupper(i & 0xFF));
                const std::uint32_t addr =
                    static_cast<std::uint32_t>(static_cast<std::int32_t>(touptab_zero) + i * 2);
                runtime.memory().write16(addr, val);
            }
            runtime.register_hle_variable("SceLibc", 0x36878958u, touptab_zero);
        }
        runtime.register_hle_variable("SceLibKernel", 0x93B8AA67u, 0x5A5AA5A5u);
    }

    // CRT startup & C++ runtime
    auto print = [](bool bounded, bool va_list) { return [=](auto &rt, auto &ctx) {
        auto &mem = rt.memory();
        const std::uint32_t dest = ctx.gpr[0];
        const std::uint32_t capacity = bounded ? ctx.gpr[1] : UINT32_MAX;
        const std::uint32_t fmt_ptr = ctx.gpr[bounded ? 2u : 1u];
        if (fmt_ptr == 0u || !mem.is_mapped(fmt_ptr)) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        const std::string format = mem.read_c_string(fmt_ptr, 1u << 16);
        const std::uint32_t first_reg = bounded ? 3u : 2u;
        const std::uint32_t va_ap = va_list ? ctx.gpr[first_reg] : 0u;
        std::string result;
        if (!format_guest_printf(rt, ctx, format, va_list, first_reg, va_ap, result)) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        if (capacity != 0u && dest != 0u && mem.is_mapped(dest)) {
            const std::size_t count = std::min(result.size(), static_cast<std::size_t>(capacity) - 1u);
            if (mem.is_mapped(dest, count + 1u)) {
                mem.write_bytes(dest, std::span(reinterpret_cast<const std::uint8_t *>(result.data()), count));
                mem.write8(dest + static_cast<std::uint32_t>(count), 0u);
            }
        }
        ctx.gpr[0] = static_cast<std::uint32_t>(result.size());
    }; };
    runtime.register_hle("SceLibc", 0xA1BFF606u, print(true, false));
    runtime.register_hle("SceLibc", 0x7449B359u, print(false, false));
    runtime.register_hle("SceLibc", 0xFE83F2E4u, print(true, true));
    runtime.register_hle("SceLibc", 0x802FDDF9u, print(false, true)); // vsprintf
    runtime.register_hle("SceLibc", 0xE0C79764u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // fprintf(stream, fmt, ...)
        auto &mem = rt.memory();
        const std::uint32_t fmt_ptr = ctx.gpr[1];
        if (fmt_ptr == 0u || !mem.is_mapped(fmt_ptr)) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        const std::string format = mem.read_c_string(fmt_ptr, 1u << 16);
        std::string result;
        if (!format_guest_printf(rt, ctx, format, false, 2u, 0u, result)) {
            ctx.gpr[0] = UINT32_MAX;
            return;
        }
        std::cout << "[Guest fprintf] " << result;
        ctx.gpr[0] = static_cast<std::uint32_t>(result.size());
    });
    runtime.register_hle("SceLibc", 0xEC585241u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = guest_sscanf(rt, ctx); // sscanf
    });
    runtime.register_hle("SceLibc", 0xA7CBE4A6u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // qsort(base, nmemb, size, compar)
        const std::uint32_t base = ctx.gpr[0];
        const std::uint32_t nmemb = ctx.gpr[1];
        const std::uint32_t size = ctx.gpr[2];
        const std::uint32_t compar = ctx.gpr[3];
        if (nmemb <= 1u || size == 0u || base == 0u || compar == 0u) {
            return;
        }
        const std::uint64_t total_bytes = static_cast<std::uint64_t>(nmemb) * size;
        auto &mem = rt.memory();
        if (total_bytes > 0xFFFFFFFFull || !mem.is_mapped(base, static_cast<std::size_t>(total_bytes)) ||
            !rt.has_function(compar)) {
            return;
        }

        std::vector<std::uint8_t> tmp_a(size);
        std::vector<std::uint8_t> tmp_b(size);
        auto swap_elem = [&](std::uint32_t a_idx, std::uint32_t b_idx) {
            if (a_idx == b_idx) return;
            const std::uint32_t addr_a = base + a_idx * size;
            const std::uint32_t addr_b = base + b_idx * size;
            mem.read_bytes(addr_a, tmp_a);
            mem.read_bytes(addr_b, tmp_b);
            mem.write_bytes(addr_a, tmp_b);
            mem.write_bytes(addr_b, tmp_a);
        };
        auto cmp_elem = [&](std::uint32_t a_idx, std::uint32_t b_idx) -> std::int32_t {
            if (rt.stopped()) return 0;
            auto cb_ctx = ctx;
            cb_ctx.gpr[0] = base + a_idx * size;
            cb_ctx.gpr[1] = base + b_idx * size;
            vitarecomp::run_guest_context(rt, compar, cb_ctx, 1'000'000u);
            return static_cast<std::int32_t>(cb_ctx.gpr[0]);
        };

        std::vector<std::pair<std::uint32_t, std::uint32_t>> stack;
        stack.emplace_back(0u, nmemb - 1u);
        while (!stack.empty() && !rt.stopped()) {
            const auto [lo, hi] = stack.back();
            stack.pop_back();
            if (lo >= hi) continue;
            if (hi - lo <= 16u) {
                for (std::uint32_t i = lo + 1u; i <= hi && !rt.stopped(); ++i) {
                    for (std::uint32_t j = i; j > lo && !rt.stopped(); --j) {
                        if (cmp_elem(j - 1u, j) > 0) {
                            swap_elem(j - 1u, j);
                        } else {
                            break;
                        }
                    }
                }
                continue;
            }
            const std::uint32_t mid = lo + (hi - lo) / 2u;
            swap_elem(lo, mid);
            std::uint32_t lt = lo;
            std::uint32_t gt = hi;
            std::uint32_t i = lo + 1u;
            while (i <= gt && !rt.stopped()) {
                const std::int32_t c = cmp_elem(i, lt);
                if (c < 0) {
                    swap_elem(lt, i);
                    ++lt;
                    ++i;
                } else if (c > 0) {
                    swap_elem(i, gt);
                    --gt;
                } else {
                    ++i;
                }
            }
            const std::uint32_t left_len = (lt > lo) ? (lt - lo) : 0u;
            const std::uint32_t right_len = (gt < hi) ? (hi - gt) : 0u;
            if (left_len > right_len) {
                if (left_len > 1u) stack.emplace_back(lo, lt - 1u);
                if (right_len > 1u) stack.emplace_back(gt + 1u, hi);
            } else {
                if (right_len > 1u) stack.emplace_back(gt + 1u, hi);
                if (left_len > 1u) stack.emplace_back(lo, lt - 1u);
            }
        }
    });
    runtime.register_hle("SceLibc", 0xBF94193Bu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // _Stod(s, endptr, pten) -> double in d0
        const std::uint32_t s_ptr = ctx.gpr[0];
        const std::uint32_t endptr = ctx.gpr[1];
        const auto pten = static_cast<std::int32_t>(ctx.gpr[2]);
        if (s_ptr == 0u || !rt.memory().is_mapped(s_ptr)) {
            if (endptr != 0u && rt.memory().is_mapped(endptr, 4u)) {
                rt.memory().write32(endptr, s_ptr);
            }
            ctx.vfp.dp[0] = 0.0;
            return;
        }
        const std::string s = rt.memory().read_c_string(s_ptr, 1u << 16);
        char *end = nullptr;
        double val = std::strtod(s.c_str(), &end);
        if (pten != 0) {
            val *= std::pow(10.0, static_cast<double>(pten));
        }
        if (endptr != 0u && rt.memory().is_mapped(endptr, 4u)) {
            const std::uint32_t consumed = end ? static_cast<std::uint32_t>(end - s.c_str()) : 0u;
            rt.memory().write32(endptr, s_ptr + consumed);
        }
        ctx.vfp.dp[0] = val;
    });
    runtime.register_hle("SceLibc", 0xE71C5CDEu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // _Stoul(s, endptr, base) -> unsigned long in r0
        const std::uint32_t s_ptr = ctx.gpr[0];
        const std::uint32_t endptr = ctx.gpr[1];
        const int base = static_cast<std::int32_t>(ctx.gpr[2]);
        if (s_ptr == 0u || !rt.memory().is_mapped(s_ptr)) {
            if (endptr != 0u && rt.memory().is_mapped(endptr, 4u)) {
                rt.memory().write32(endptr, s_ptr);
            }
            ctx.gpr[0] = 0u;
            return;
        }
        const std::string s = rt.memory().read_c_string(s_ptr, 1u << 16);
        char *end = nullptr;
        errno = 0;
        const unsigned long val = std::strtoul(s.c_str(), &end, base);
        const std::uint32_t res = (errno == ERANGE)
                                      ? 0xFFFFFFFFu
                                      : static_cast<std::uint32_t>(std::min<std::uint64_t>(val, 0xFFFFFFFFull));
        if (endptr != 0u && rt.memory().is_mapped(endptr, 4u)) {
            const std::uint32_t consumed = end ? static_cast<std::uint32_t>(end - s.c_str()) : 0u;
            rt.memory().write32(endptr, s_ptr + consumed);
        }
        ctx.gpr[0] = res;
    });
    runtime.register_hle("SceLibc", 0xFBA69BC2u, [](auto &rt, auto &ctx) {
        auto &mem = rt.memory();
        const auto dest = ctx.gpr[0] + static_cast<std::uint32_t>(mem.read_c_string(ctx.gpr[0]).size());
        const auto source = mem.read_c_string(ctx.gpr[1], ctx.gpr[2]);
        mem.write_bytes(dest, std::span(reinterpret_cast<const std::uint8_t *>(source.data()), source.size()));
        mem.write8(dest + static_cast<std::uint32_t>(source.size()), 0u);
    });
    runtime.register_hle("SceLibc", 0xBFE02B3Au, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // __cxa_set_dso_handle_main
    });
    runtime.register_hle("SceLibc", 0x54F87EACu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // _sceLdTlsRegisterModuleInfo
    });
    runtime.register_hle("SceLibc", 0x33B83B70u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // __cxa_atexit
    });
    runtime.register_hle("SceLibc", 0xEDC939E1u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // __aeabi_atexit
    });
    runtime.register_hle("SceLibc", 0xD0310E31u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // __cxa_guard_acquire(uint64_t *guard)
        const std::uint32_t ptr = ctx.gpr[0];
        if (ptr != 0u && rt.memory().is_mapped(ptr, 4u)) {
            const bool init = (rt.memory().read8(ptr) & 1u) != 0u;
            ctx.gpr[0] = init ? 0u : 1u;
        } else {
            ctx.gpr[0] = 1u;
        }
    });
    runtime.register_hle("SceLibc", 0x4ED1056Fu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // __cxa_guard_release(uint64_t *guard)
        const std::uint32_t ptr = ctx.gpr[0];
        if (ptr != 0u && rt.memory().is_mapped(ptr, 4u)) {
            rt.memory().write8(ptr, 1u);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceLibc", 0x20FE0FFFu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &) {
        rt.stop("SceLibc::abort()");
    });
    runtime.register_hle("SceLibc", 0x826BBBAFu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto code = static_cast<std::int32_t>(ctx.gpr[0]);
        if (code != 0) {
            rt.stop("SceLibc::exit(" + std::to_string(code) + ")");
        } else {
            // exit(0) from C++ runtime init — treat as successful init, continue running
            ctx.gpr[0] = 0u;
        }
    });

    // Heap allocation (SceLibc & SceLibstdcxx)
    runtime.register_hle("SceLibc", 0x775A0CB2u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = g_heap.alloc(rt.memory(), ctx.gpr[0]); // malloc
    });
    runtime.register_hle("SceLibc", 0xA9363E6Bu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = g_heap.alloc(rt.memory(), ctx.gpr[1], ctx.gpr[0]); // memalign(align, size)
    });
    runtime.register_hle("SceLibc", 0x006B54BAu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = g_heap.realloc_ptr(rt.memory(), ctx.gpr[0], ctx.gpr[1]); // realloc
    });
    runtime.register_hle("SceLibc", 0x5B9BB802u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        g_heap.free_ptr(ctx.gpr[0]); // free
    });
    runtime.register_hle("SceLibstdcxx", 0xF99ED5ACu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = g_heap.alloc(rt.memory(), ctx.gpr[0]); // operator new
    });
    runtime.register_hle("SceLibstdcxx", 0xE7FB2BF4u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = g_heap.alloc(rt.memory(), ctx.gpr[0]); // operator new[]
    });
    runtime.register_hle("SceLibstdcxx", 0x72293931u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        g_heap.free_ptr(ctx.gpr[0]); // operator delete
    });
    runtime.register_hle("SceLibstdcxx", 0x91B0DC47u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        g_heap.free_ptr(ctx.gpr[0]); // operator delete[]
    });
    runtime.register_hle("SceLibstdcxx", 0x2F6A7265u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string msg = rt.memory().is_mapped(ctx.gpr[0]) ? rt.memory().read_c_string(ctx.gpr[0]) : "";
        rt.stop("std::_Xlength_error: " + msg);
    });

    // Memory & string functions
    runtime.register_hle("SceLibc", 0x6DC1F0D8u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const auto ch = static_cast<std::uint8_t>(ctx.gpr[1] & 0xFFu);
        for (std::uint32_t i = 0; i < ctx.gpr[2]; ++i) rt.memory().write8(dst + i, ch);
        ctx.gpr[0] = dst; // memset
    });
    runtime.register_hle("SceLibc", 0x7205BFDBu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const std::uint32_t src = ctx.gpr[1];
        for (std::uint32_t i = 0; i < ctx.gpr[2]; ++i) rt.memory().write8(dst + i, rt.memory().read8(src + i));
        ctx.gpr[0] = dst; // memcpy
    });
    runtime.register_hle("SceLibc", 0xAF5C218Du, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const std::uint32_t src = ctx.gpr[1];
        const std::uint32_t n = ctx.gpr[2];
        std::vector<std::uint8_t> tmp(n);
        for (std::uint32_t i = 0; i < n; ++i) tmp[i] = rt.memory().read8(src + i);
        for (std::uint32_t i = 0; i < n; ++i) rt.memory().write8(dst + i, tmp[i]);
        ctx.gpr[0] = dst; // memmove
    });
    runtime.register_hle("SceLibc", 0x7747F6D7u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t a = ctx.gpr[0];
        const std::uint32_t b = ctx.gpr[1];
        for (std::uint32_t i = 0; i < ctx.gpr[2]; ++i) {
            const auto va = rt.memory().read8(a + i);
            const auto vb = rt.memory().read8(b + i);
            if (va != vb) {
                ctx.gpr[0] = static_cast<std::uint32_t>(static_cast<int>(va) - static_cast<int>(vb));
                return;
            }
        }
        ctx.gpr[0] = 0u; // memcmp
    });
    runtime.register_hle("SceLibc", 0x8AECC873u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = static_cast<std::uint32_t>(rt.memory().read_c_string(ctx.gpr[0], 1u << 20).size()); // strlen
    });
    runtime.register_hle("SceLibc", 0x1B58FA3Bu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string a = rt.memory().read_c_string(ctx.gpr[0], 1u << 20);
        const std::string b = rt.memory().read_c_string(ctx.gpr[1], 1u << 20);
        ctx.gpr[0] = static_cast<std::uint32_t>(std::strcmp(a.c_str(), b.c_str())); // strcmp
    });
    runtime.register_hle("SceLibc", 0xE4299DCBu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string a = rt.memory().read_c_string(ctx.gpr[0], ctx.gpr[2]);
        const std::string b = rt.memory().read_c_string(ctx.gpr[1], ctx.gpr[2]);
        ctx.gpr[0] = static_cast<std::uint32_t>(std::strncmp(a.c_str(), b.c_str(), ctx.gpr[2])); // strncmp
    });
    runtime.register_hle("SceLibc", 0x85B924B7u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string s = rt.memory().read_c_string(ctx.gpr[1], 1u << 20);
        for (std::size_t i = 0; i <= s.size(); ++i) rt.memory().write8(ctx.gpr[0] + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(s[i]));
        // strcpy
    });
    runtime.register_hle("SceLibc", 0x9F87712Du, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const std::uint32_t src = ctx.gpr[1];
        const std::uint32_t n = ctx.gpr[2];
        bool ended = false;
        for (std::uint32_t i = 0; i < n; ++i) {
            std::uint8_t ch = ended ? 0u : rt.memory().read8(src + i);
            if (ch == 0u) ended = true;
            rt.memory().write8(dst + i, ch);
        } // strncpy
    });
    runtime.register_hle("SceLibc", 0x1434FA46u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const std::uint32_t off = static_cast<std::uint32_t>(rt.memory().read_c_string(dst, 1u << 20).size());
        const std::string s = rt.memory().read_c_string(ctx.gpr[1], 1u << 20);
        for (std::size_t i = 0; i <= s.size(); ++i) rt.memory().write8(dst + off + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(s[i]));
        // strcat
    });
    runtime.register_hle("SceLibc", 0x0D5200CBu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string hay = rt.memory().read_c_string(ctx.gpr[0], 1u << 20);
        const std::string ned = rt.memory().read_c_string(ctx.gpr[1], 1u << 20);
        const auto pos = hay.find(ned);
        ctx.gpr[0] = (pos == std::string::npos) ? 0u : (ctx.gpr[0] + static_cast<std::uint32_t>(pos)); // strstr
    });
    runtime.register_hle("SceLibc", 0xCEFDD143u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string hay = rt.memory().read_c_string(ctx.gpr[0], 1u << 20);
        const auto pos = hay.rfind(static_cast<char>(ctx.gpr[1] & 0xFFu));
        ctx.gpr[0] = (pos == std::string::npos) ? 0u : (ctx.gpr[0] + static_cast<std::uint32_t>(pos)); // strrchr
    });
    runtime.register_hle("SceLibc", 0x8E5A06C5u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        const auto v = static_cast<std::int32_t>(ctx.gpr[0]);
        ctx.gpr[0] = static_cast<std::uint32_t>(v < 0 ? -v : v); // abs
    });
    runtime.register_hle("SceLibc", 0x3AAD41B0u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        g_rand_state = ctx.gpr[0]; // srand
    });
    runtime.register_hle("SceLibc", 0xC0883865u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        g_rand_state = g_rand_state * 1103515245u + 12345u;
        ctx.gpr[0] = (g_rand_state >> 16u) & 0x7FFFu; // rand
    });
    runtime.register_hle("SceLibc", 0x9A004680u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::string s = rt.memory().is_mapped(ctx.gpr[0]) ? rt.memory().read_c_string(ctx.gpr[0]) : "";
        std::cout << "[Guest printf] " << s;
        ctx.gpr[0] = static_cast<std::uint32_t>(s.size());
    });

    // SceLibm (ARM hard-float ABI: float in s[0], double in dp[0])
    runtime.register_hle("SceLibm", 0x22BB8237u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.dp[0] = std::floor(ctx.vfp.dp[0]);
    });
    runtime.register_hle("SceLibm", 0x27EAB8C1u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::acos(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0x3A3E5424u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::asin(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0x4E09DD53u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::atan2(ctx.vfp.s[0], ctx.vfp.s[1]);
    });
    runtime.register_hle("SceLibm", 0x56473BC7u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::exp(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0x5BAE40B0u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.dp[0] = std::tan(ctx.vfp.dp[0]);
    });
    runtime.register_hle("SceLibm", 0x6DEA815Au, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::pow(ctx.vfp.s[0], ctx.vfp.s[1]);
    });
    runtime.register_hle("SceLibm", 0x75348906u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::fabs(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0xA98E941Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::tan(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0xAAF31896u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::round(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0xBA3F6937u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::sqrt(ctx.vfp.s[0]);
    });
    runtime.register_hle("SceLibm", 0xC9BE3F05u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.dp[0] = std::atan2(ctx.vfp.dp[0], ctx.vfp.dp[1]);
    });
    runtime.register_hle("SceLibm", 0xD78FC94Eu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.vfp.s[0] = std::atan(ctx.vfp.s[0]);
    });
    // Missing math functions
    runtime.register_hle("SceLibm", 0x93FC85EDu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // _FSinx(float x, unsigned int quadrant_offset, int flag): 0=sin, 1=cos, 2=-sin, 3=-cos
        const float x = ctx.vfp.s[0];
        const std::uint32_t qoff = ctx.gpr[0] & 3u;
        float r = 0.0f;
        if (qoff == 0u) r = std::sin(x);
        else if (qoff == 1u) r = std::cos(x);
        else if (qoff == 2u) r = -std::sin(x);
        else r = -std::cos(x);
        ctx.vfp.s[0] = r;
    });
    runtime.register_hle("SceLibm", 0x603CAA93u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // _Sinx(double x, unsigned int quadrant_offset, int flag): 0=sin, 1=cos, 2=-sin, 3=-cos
        const double x = ctx.vfp.dp[0];
        const std::uint32_t qoff = ctx.gpr[0] & 3u;
        double r = 0.0;
        if (qoff == 0u) r = std::sin(x);
        else if (qoff == 1u) r = std::cos(x);
        else if (qoff == 2u) r = -std::sin(x);
        else r = -std::cos(x);
        ctx.vfp.dp[0] = r;
    });
    runtime.register_hle("SceLibm", 0x67E99979u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // _Log(double x, int base_flag): 0 = ln(x), non-zero = log10(x)
        ctx.vfp.dp[0] = (ctx.gpr[0] != 0u) ? std::log10(ctx.vfp.dp[0]) : std::log(ctx.vfp.dp[0]);
    });
    runtime.register_hle("SceLibm", 0xD5BD8D5Cu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        // _FLog(float x, int base_flag): 0 = ln(x), non-zero = log10(x)
        ctx.vfp.s[0] = (ctx.gpr[0] != 0u) ? std::log10(ctx.vfp.s[0]) : std::log(ctx.vfp.s[0]);
    });
}

} // namespace vitahle
