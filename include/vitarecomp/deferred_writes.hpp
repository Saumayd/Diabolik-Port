#pragma once

#include "vitarecomp/guest_memory.hpp"

namespace vitarecomp {

// A whole-page GPU write can replace an older unobserved write. Any CPU
// access, including a partial store, must first obtain the complete image.
struct DeferredImage {
    virtual ~DeferredImage() = default;
    virtual bool download(std::span<std::uint8_t> pixels) noexcept = 0;
};

// Owned by the graphics module, under the guest scheduler lock. Attach
// before allocating CDRAM. Unattached address spaces stay synchronous.
class DeferredWrites {
public:
    explicit DeferredWrites(GuestMemory &memory);
    ~DeferredWrites();
    DeferredWrites(const DeferredWrites &) = delete;
    DeferredWrites &operator=(const DeferredWrites &) = delete;
    bool publish(std::uint32_t base, std::uint32_t size, std::shared_ptr<DeferredImage> image);
    DeferredImage *lookup(std::uint32_t base) const noexcept;
private:
    friend class GuestMemory;
    struct Entry {
        std::uint32_t base, size;
        std::uint8_t *storage;
        std::shared_ptr<DeferredImage> image;
    };
    static DeferredWrites *attached(const GuestMemory &);
    static void touch(const GuestMemory &, std::uint32_t address, std::size_t overwrite = 0);
    bool occupied(std::uint32_t page) const noexcept;
    void restore(const Entry &) noexcept;
    void discard(std::uint32_t base, std::uint32_t size);
    GuestMemory &memory;
    std::span<const std::uint8_t *> reads;
    std::span<std::uint8_t *> writes;
    std::vector<Entry> pending;
};

} // namespace vitarecomp
