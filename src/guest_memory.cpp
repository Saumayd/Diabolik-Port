#include "vitarecomp/guest_memory.hpp"

#include "vitarecomp/deferred_writes.hpp"
#include <mutex>
#include <algorithm>
#include <cstring>

namespace vitarecomp {

namespace {
// Only the slow path for missing pages and allocation events consult this
// registry. Ordinary AOT loads/stores keep the original direct page lookup.
std::mutex observer_lock;
std::unordered_map<const GuestMemory *, DeferredWrites *> observers;
}

DeferredWrites::DeferredWrites(GuestMemory &mem) : memory(mem) {
    std::lock_guard guard(observer_lock);
    if (!observers.emplace(&mem, this).second) throw Error("Duplicate deferred memory owner");
}

DeferredWrites::~DeferredWrites() {
    for (auto &entry : pending) {
        entry.image->download({entry.storage, entry.size});
        restore(entry);
    }
    std::lock_guard guard(observer_lock);
    observers.erase(&memory);
}

DeferredWrites *DeferredWrites::attached(const GuestMemory &mem) {
    std::lock_guard guard(observer_lock);
    auto it = observers.find(&mem);
    return it == observers.end() ? nullptr : it->second;
}

bool DeferredWrites::occupied(std::uint32_t page) const noexcept {
    const auto address = page << GuestMemory::kPageShift;
    for (const auto &e : pending)
        if (address >= e.base && address - e.base < e.size) return true;
    return false;
}

void DeferredWrites::restore(const Entry &e) noexcept {
    for (unsigned i = 0; i < e.size; i += GuestMemory::kPageSize) {
        const auto page = (e.base + i) >> GuestMemory::kPageShift;
        reads[page] = writes[page] = e.storage + i;
    }
}

void DeferredWrites::discard(std::uint32_t base, std::uint32_t size) {
    std::erase_if(pending, [&](const Entry &e) { return e.base >= base && e.base - base < size; });
}

DeferredImage *DeferredWrites::lookup(std::uint32_t base) const noexcept {
    for (const auto &e : pending) if (e.base == base) return e.image.get();
    return nullptr;
}

bool DeferredWrites::publish(std::uint32_t base, std::uint32_t size, std::shared_ptr<DeferredImage> image) {
    if (!image || reads.empty() || !size || ((base | size) & GuestMemory::kPageMask)) return false;
    const auto *block = memory.find_memblock_by_addr(base);
    if (!block || !block->writable || block->type != MemBlockType::UserCdramRw ||
        size > block->size - (base - block->base)) return false;
    for (auto &e : pending) {
        if (base == e.base && size == e.size) {
            e.image = std::move(image);
            return true;
        }
        if (base < std::uint64_t(e.base) + e.size && e.base < std::uint64_t(base) + size)
            return false;
    }
    pending.push_back({base, size, block->storage.get() + (base - block->base), std::move(image)});
    const auto first = base >> GuestMemory::kPageShift, count = size >> GuestMemory::kPageShift;
    std::fill_n(reads.data() + first, count, nullptr);
    std::fill_n(writes.data() + first, count, nullptr);
    return true;
}

void DeferredWrites::touch(const GuestMemory &memory, std::uint32_t address, std::size_t overwrite) {
    auto *self = attached(memory);
    if (!self) return;
    for (auto it = self->pending.begin(); it != self->pending.end(); ++it) {
        if (address < it->base || address - it->base >= it->size) continue;
        if ((address != it->base || overwrite < it->size) && !it->image->download({it->storage, it->size}))
            throw Error("GPU framebuffer readback failed");
        self->restore(*it);
        self->pending.erase(it);
        return;
    }
}

GuestMemory::GuestMemory() : read_pages_(kPageCount, nullptr), write_pages_(kPageCount, nullptr) {}

std::uint32_t GuestMemory::find_free_range(std::uint32_t start_addr, std::uint32_t size, std::uint32_t alignment) const {
    const std::uint32_t align = std::max(alignment, kPageSize);
    std::uint32_t addr = (start_addr + align - 1u) & ~(align - 1u);
    const std::uint32_t aligned_size = (size + kPageMask) & ~kPageMask;
    const std::uint32_t pages_needed = aligned_size >> kPageShift;
    const auto *observer = DeferredWrites::attached(*this);

    while (addr >= start_addr && addr <= 0xFFFF0000u - aligned_size) {
        const std::uint32_t start_page = addr >> kPageShift;
        bool ok = true;
        for (std::uint32_t p = 0; p < pages_needed; ++p) {
            if (read_pages_[start_page + p] != nullptr ||
                (observer && observer->occupied(start_page + p))) {
                ok = false;
                addr = ((start_page + p + 1u) << kPageShift);
                addr = (addr + align - 1u) & ~(align - 1u);
                break;
            }
        }
        if (ok) return addr;
    }
    throw Error("Out of virtual address space allocating " + std::to_string(size) + " bytes");
}

void GuestMemory::map_pages(std::uint32_t aligned_base, std::uint32_t aligned_size, std::uint8_t *backing, bool writable) {
    const std::uint32_t start_page = aligned_base >> kPageShift;
    const std::uint32_t page_count = aligned_size >> kPageShift;
    for (std::uint32_t i = 0; i < page_count; ++i) {
        std::uint8_t *page_ptr = backing + static_cast<std::size_t>(i) * kPageSize;
        read_pages_[start_page + i] = page_ptr;
        write_pages_[start_page + i] = writable ? page_ptr : nullptr;
    }
}

void GuestMemory::unmap_pages(std::uint32_t aligned_base, std::uint32_t aligned_size) {
    const std::uint32_t start_page = aligned_base >> kPageShift;
    const std::uint32_t page_count = aligned_size >> kPageShift;
    for (std::uint32_t i = 0; i < page_count; ++i) {
        read_pages_[start_page + i] = nullptr;
        write_pages_[start_page + i] = nullptr;
    }
}

std::int32_t GuestMemory::map_fixed(std::uint32_t base, std::uint32_t size, std::string name, MemBlockType type,
    bool writable, bool executable) {
    if (size == 0u) throw Error("Cannot map zero-sized memory block: " + name);
    const std::uint32_t aligned_base = base & ~kPageMask;
    auto *observer = DeferredWrites::attached(*this);
    const std::uint32_t end_addr = (base + size + kPageMask) & ~kPageMask;
    const std::uint32_t aligned_size = end_addr - aligned_base;

    const std::uint32_t start_page = aligned_base >> kPageShift;
    const std::uint32_t page_count = aligned_size >> kPageShift;
    for (std::uint32_t i = 0; i < page_count; ++i) {
        if (read_pages_[start_page + i] != nullptr ||
            (observer && observer->occupied(start_page + i))) {
            throw Error("Memory region overlap at " + hex32((start_page + i) << kPageShift) + " for " + name);
        }
    }

    if (type == MemBlockType::UserCdramRw && observer) {
        observer->reads = read_pages_;
        observer->writes = write_pages_;
    }
    auto storage = std::make_unique<std::uint8_t[]>(aligned_size);
    std::memset(storage.get(), 0, aligned_size);
    map_pages(aligned_base, aligned_size, storage.get(), writable);

    const std::int32_t uid = next_uid_++;
    blocks_.emplace(uid, MemBlockInfo{uid, std::move(name), aligned_base, aligned_size, type, writable, executable, std::move(storage)});
    return uid;
}

std::int32_t GuestMemory::alloc_memblock(std::string name, MemBlockType type, std::uint32_t size, std::uint32_t alignment) {
    if (size == 0u) throw Error("Cannot allocate zero-sized memblock: " + name);
    const std::uint32_t search_start = (type == MemBlockType::UserCdramRw) ? kDefaultCdramBase : kDefaultUserBase;
    const std::uint32_t base = find_free_range(search_start, size, alignment);
    return map_fixed(base, size, std::move(name), type, true, false);
}

bool GuestMemory::free_memblock(std::int32_t uid) {
    const auto it = blocks_.find(uid);
    if (it == blocks_.end()) return false;
    if (it->second.type == MemBlockType::UserCdramRw)
        if (auto *observer = DeferredWrites::attached(*this))
            observer->discard(it->second.base, it->second.size);
    unmap_pages(it->second.base, it->second.size);
    blocks_.erase(it);
    return true;
}

const MemBlockInfo *GuestMemory::find_memblock(std::int32_t uid) const noexcept {
    const auto it = blocks_.find(uid);
    return it == blocks_.end() ? nullptr : &it->second;
}

const MemBlockInfo *GuestMemory::find_memblock_by_addr(std::uint32_t addr) const noexcept {
    for (const auto &[uid, info] : blocks_) {
        if (addr >= info.base && addr < info.base + info.size) return &info;
    }
    return nullptr;
}

bool GuestMemory::is_mapped(std::uint32_t address, std::size_t length) const noexcept {
    if (length == 0u) return true;
    const std::uint64_t end = static_cast<std::uint64_t>(address) + length - 1u;
    if (end > 0xFFFFFFFFull) return false;
    const std::uint32_t first_page = address >> kPageShift;
    const std::uint32_t last_page = static_cast<std::uint32_t>(end >> kPageShift);
    for (std::uint32_t p = first_page; p <= last_page; ++p) {
        if (!read_pages_[p]) {
            const auto *block = find_memblock_by_addr(p << kPageShift);
            if (!block) return false;
            p = (block->base + block->size - 1) >> kPageShift;
        }
    }
    return true;
}

std::uint8_t *GuestMemory::host_ptr(std::uint32_t address) const noexcept {
    if (!read_pages_[address >> kPageShift]) {
        try { DeferredWrites::touch(*this, address); }
        catch (...) { return nullptr; }
    }
    const std::uint8_t *page = read_pages_[address >> kPageShift];
    if (page == nullptr) return nullptr;
    return const_cast<std::uint8_t *>(page + (address & kPageMask));
}

std::uint8_t GuestMemory::read8(std::uint32_t address) const {
    if (!read_pages_[address >> kPageShift]) DeferredWrites::touch(*this, address);
    const std::uint8_t *page = read_pages_[address >> kPageShift];
    if (page == nullptr) throw Error("Unmapped guest read8 at " + hex32(address));
    return page[address & kPageMask];
}

std::uint16_t GuestMemory::read16(std::uint32_t address) const {
    const std::uint32_t off = address & kPageMask;
    const std::uint8_t *page = read_pages_[address >> kPageShift];
    if (page != nullptr && off <= kPageSize - 2u) return read_le16(page + off);
    std::uint8_t buf[2]{read8(address), read8(address + 1u)};
    return read_le16(buf);
}

std::uint32_t GuestMemory::read32(std::uint32_t address) const {
    const std::uint32_t off = address & kPageMask;
    const std::uint8_t *page = read_pages_[address >> kPageShift];
    if (page != nullptr && off <= kPageSize - 4u) return read_le32(page + off);
    std::uint8_t buf[4]{read8(address), read8(address + 1u), read8(address + 2u), read8(address + 3u)};
    return read_le32(buf);
}

std::uint64_t GuestMemory::read64(std::uint32_t address) const {
    const std::uint32_t off = address & kPageMask;
    const std::uint8_t *page = read_pages_[address >> kPageShift];
    if (page != nullptr && off <= kPageSize - 8u) return read_le64(page + off);
    std::uint8_t buf[8];
    for (std::uint32_t i = 0; i < 8u; ++i) buf[i] = read8(address + i);
    return read_le64(buf);
}

void GuestMemory::write8(std::uint32_t address, std::uint8_t value) {
    if (!write_pages_[address >> kPageShift]) DeferredWrites::touch(*this, address);
    std::uint8_t *page = write_pages_[address >> kPageShift];
    if (page == nullptr) {
        if (read_pages_[address >> kPageShift] != nullptr) {
            throw Error("Write to read-only guest page at " + hex32(address));
        }
        throw Error("Unmapped guest write8 at " + hex32(address));
    }
    page[address & kPageMask] = value;
}

void GuestMemory::write16(std::uint32_t address, std::uint16_t value) {
    const std::uint32_t off = address & kPageMask;
    std::uint8_t *page = write_pages_[address >> kPageShift];
    if (page != nullptr && off <= kPageSize - 2u) {
        write_le16(page + off, value);
        return;
    }
    std::uint8_t buf[2];
    write_le16(buf, value);
    write8(address, buf[0]);
    write8(address + 1u, buf[1]);
}

void GuestMemory::write32(std::uint32_t address, std::uint32_t value) {
    const std::uint32_t off = address & kPageMask;
    std::uint8_t *page = write_pages_[address >> kPageShift];
    if (page != nullptr && off <= kPageSize - 4u) {
        write_le32(page + off, value);
        return;
    }
    std::uint8_t buf[4];
    write_le32(buf, value);
    for (std::uint32_t i = 0; i < 4u; ++i) write8(address + i, buf[i]);
}

void GuestMemory::write64(std::uint32_t address, std::uint64_t value) {
    const std::uint32_t off = address & kPageMask;
    std::uint8_t *page = write_pages_[address >> kPageShift];
    if (page != nullptr && off <= kPageSize - 8u) {
        write_le64(page + off, value);
        return;
    }
    std::uint8_t buf[8];
    write_le64(buf, value);
    for (std::uint32_t i = 0; i < 8u; ++i) write8(address + i, buf[i]);
}

void GuestMemory::read_bytes(std::uint32_t address, std::span<std::uint8_t> out) const {
    // Adjacent guest pages can have separate backing allocations.
    while (!out.empty()) {
        const auto offset = address & kPageMask;
        const auto length = std::min<std::size_t>(kPageSize - offset, out.size());
        if (!read_pages_[address >> kPageShift]) DeferredWrites::touch(*this, address);
        const auto *page = read_pages_[address >> kPageShift];
        if (!page) throw Error("Unmapped guest read8 at " + hex32(address));
        std::memmove(out.data(), page + offset, length);
        out = out.subspan(length);
        address += static_cast<std::uint32_t>(length);
    }
}

void GuestMemory::write_bytes(std::uint32_t address, std::span<const std::uint8_t> data) {
    while (!data.empty()) {
        const auto offset = address & kPageMask;
        const auto length = std::min<std::size_t>(kPageSize - offset, data.size());
        if (!write_pages_[address >> kPageShift]) DeferredWrites::touch(*this, address, data.size());
        auto *page = write_pages_[address >> kPageShift];
        if (!page) {
            write8(address, data.front()); // Report unmapped or read-only page.
            return;
        }
        std::memmove(page + offset, data.data(), length);
        data = data.subspan(length);
        address += static_cast<std::uint32_t>(length);
    }
}

void GuestMemory::zero_bytes(std::uint32_t address, std::size_t length) {
    while (length) {
        const auto offset = address & kPageMask;
        const auto chunk = std::min<std::size_t>(kPageSize - offset, length);
        if (!write_pages_[address >> kPageShift]) DeferredWrites::touch(*this, address, length);
        auto *page = write_pages_[address >> kPageShift];
        if (!page) {
            write8(address, 0u);
            return;
        }
        std::memset(page + offset, 0, chunk);
        length -= chunk;
        address += static_cast<std::uint32_t>(chunk);
    }
}

std::string GuestMemory::read_c_string(std::uint32_t address, std::size_t max_len) const {
    std::string out;
    for (std::size_t i = 0; i < max_len; ++i) {
        const std::uint8_t ch = read8(address + static_cast<std::uint32_t>(i));
        if (ch == 0u) break;
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

} // namespace vitarecomp
