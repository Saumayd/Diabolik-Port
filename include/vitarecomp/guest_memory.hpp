#pragma once

#include "vitarecomp/common.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitarecomp {

#if defined(_MSC_VER)
#define VITARECOMP_FORCEINLINE __forceinline
#else
#define VITARECOMP_FORCEINLINE inline __attribute__((always_inline))
#endif

enum class MemBlockType : std::uint32_t {
    UserRw = 0x0C20D060u,        // SCE_KERNEL_MEMBLOCK_TYPE_USER_RW
    UserRwUncache = 0x0C208060u, // SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE
    UserCdramRw = 0x09408060u,   // SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
    UserMainPhycont = 0x0C80D060u,
    CodeRx = 0x00000001u,
    RoData = 0x00000002u,
};

struct MemBlockInfo {
    std::int32_t uid{};
    std::string name;
    std::uint32_t base{};
    std::uint32_t size{};
    MemBlockType type{MemBlockType::UserRw};
    bool writable{true};
    bool executable{false};
    std::unique_ptr<std::uint8_t[]> storage;
};

// 32-bit flat PS Vita virtual memory backed by a 4 KiB direct page table.
// Supports arbitrary Vita virtual addresses (e.g. 0x81000000 eboot, 0x82000000+
// memblocks, 0xE0000000 CDRAM, 0xA0000000 stack) with O(1) fast-path access.
class GuestMemory {
public:
    static constexpr std::uint32_t kPageSize = 4096u;
    static constexpr std::uint32_t kPageMask = kPageSize - 1u;
    static constexpr std::uint32_t kPageShift = 12u;
    static constexpr std::size_t kPageCount = 1u << 20; // 4 GiB / 4 KiB = 1,048,576

    static constexpr std::uint32_t kDefaultUserBase = 0x82000000u;
    static constexpr std::uint32_t kDefaultCdramBase = 0xE0000000u;
    static constexpr std::uint32_t kDefaultStackTop = 0xA0000000u;

    GuestMemory();
    ~GuestMemory() = default;

    GuestMemory(const GuestMemory &) = delete;
    GuestMemory &operator=(const GuestMemory &) = delete;
    GuestMemory(GuestMemory &&) = delete;
    GuestMemory &operator=(GuestMemory &&) = delete;

    // Allocates and maps a region at a specific guest virtual address.
    std::int32_t map_fixed(std::uint32_t base, std::uint32_t size, std::string name, MemBlockType type,
        bool writable = true, bool executable = false);

    // Allocates and maps a memblock (like sceKernelAllocMemBlock).
    std::int32_t alloc_memblock(std::string name, MemBlockType type, std::uint32_t size,
        std::uint32_t alignment = kPageSize);

    bool free_memblock(std::int32_t uid);
    [[nodiscard]] const MemBlockInfo *find_memblock(std::int32_t uid) const noexcept;
    [[nodiscard]] const MemBlockInfo *find_memblock_by_addr(std::uint32_t addr) const noexcept;

    [[nodiscard]] bool is_mapped(std::uint32_t address, std::size_t length = 1u) const noexcept;

    [[nodiscard]] std::uint8_t read8(std::uint32_t address) const;
    [[nodiscard]] std::uint16_t read16(std::uint32_t address) const;
    [[nodiscard]] std::uint32_t read32(std::uint32_t address) const;
    [[nodiscard]] std::uint64_t read64(std::uint32_t address) const;

    void write8(std::uint32_t address, std::uint8_t value);
    void write16(std::uint32_t address, std::uint16_t value);
    void write32(std::uint32_t address, std::uint32_t value);
    void write64(std::uint32_t address, std::uint64_t value);

    void read_bytes(std::uint32_t address, std::span<std::uint8_t> out) const;
    void write_bytes(std::uint32_t address, std::span<const std::uint8_t> data);
    void zero_bytes(std::uint32_t address, std::size_t length);
    [[nodiscard]] std::string read_c_string(std::uint32_t address, std::size_t max_len = 4096u) const;

    [[nodiscard]] std::uint8_t *host_ptr(std::uint32_t address) const noexcept;

    // Fast-path view cached inside generated AOT translation units.
    class AotFastView {
    public:
        [[nodiscard]] VITARECOMP_FORCEINLINE std::uint8_t load8(std::uint32_t addr) const {
            const std::uint8_t *page = read_pages_[addr >> kPageShift];
            if (page != nullptr) [[likely]] {
                return page[addr & kPageMask];
            }
            return owner_->read8(addr);
        }

        [[nodiscard]] VITARECOMP_FORCEINLINE std::uint16_t load16(std::uint32_t addr) const {
            const std::uint32_t off = addr & kPageMask;
            const std::uint8_t *page = read_pages_[addr >> kPageShift];
            if (page != nullptr && off <= kPageSize - 2u) [[likely]] {
                return read_le16(page + off);
            }
            return owner_->read16(addr);
        }

        [[nodiscard]] VITARECOMP_FORCEINLINE std::uint32_t load32(std::uint32_t addr) const {
            const std::uint32_t off = addr & kPageMask;
            const std::uint8_t *page = read_pages_[addr >> kPageShift];
            if (page != nullptr && off <= kPageSize - 4u) [[likely]] {
                return read_le32(page + off);
            }
            return owner_->read32(addr);
        }

        [[nodiscard]] VITARECOMP_FORCEINLINE std::uint64_t load64(std::uint32_t addr) const {
            const std::uint32_t off = addr & kPageMask;
            const std::uint8_t *page = read_pages_[addr >> kPageShift];
            if (page != nullptr && off <= kPageSize - 8u) [[likely]] {
                return read_le64(page + off);
            }
            return owner_->read64(addr);
        }

        VITARECOMP_FORCEINLINE void store8(std::uint32_t addr, std::uint8_t value) const {
            std::uint8_t *page = write_pages_[addr >> kPageShift];
            if (page != nullptr) [[likely]] {
                page[addr & kPageMask] = value;
                return;
            }
            owner_->write8(addr, value);
        }

        VITARECOMP_FORCEINLINE void store16(std::uint32_t addr, std::uint16_t value) const {
            const std::uint32_t off = addr & kPageMask;
            std::uint8_t *page = write_pages_[addr >> kPageShift];
            if (page != nullptr && off <= kPageSize - 2u) [[likely]] {
                write_le16(page + off, value);
                return;
            }
            owner_->write16(addr, value);
        }

        VITARECOMP_FORCEINLINE void store32(std::uint32_t addr, std::uint32_t value) const {
            const std::uint32_t off = addr & kPageMask;
            std::uint8_t *page = write_pages_[addr >> kPageShift];
            if (page != nullptr && off <= kPageSize - 4u) [[likely]] {
                write_le32(page + off, value);
                return;
            }
            owner_->write32(addr, value);
        }

        VITARECOMP_FORCEINLINE void store64(std::uint32_t addr, std::uint64_t value) const {
            const std::uint32_t off = addr & kPageMask;
            std::uint8_t *page = write_pages_[addr >> kPageShift];
            if (page != nullptr && off <= kPageSize - 8u) [[likely]] {
                write_le64(page + off, value);
                return;
            }
            owner_->write64(addr, value);
        }

    private:
        friend class GuestMemory;
        AotFastView(GuestMemory *owner, const std::uint8_t *const *read_pages, std::uint8_t *const *write_pages) noexcept
            : owner_(owner), read_pages_(read_pages), write_pages_(write_pages) {}

        GuestMemory *owner_;
        const std::uint8_t *const *read_pages_;
        std::uint8_t *const *write_pages_;
    };

    [[nodiscard]] AotFastView aot_fast_view() noexcept {
        return AotFastView(this, read_pages_.data(), write_pages_.data());
    }

private:
    std::uint32_t find_free_range(std::uint32_t start_addr, std::uint32_t size, std::uint32_t alignment) const;
    void map_pages(std::uint32_t aligned_base, std::uint32_t aligned_size, std::uint8_t *backing, bool writable);
    void unmap_pages(std::uint32_t aligned_base, std::uint32_t aligned_size);

    std::vector<const std::uint8_t *> read_pages_;
    std::vector<std::uint8_t *> write_pages_;
    std::unordered_map<std::int32_t, MemBlockInfo> blocks_;
    std::int32_t next_uid_{1};
};

} // namespace vitarecomp
