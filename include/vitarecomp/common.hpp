#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

namespace vitarecomp {

class Error final : public std::runtime_error {
public:
    explicit Error(const std::string &message) : std::runtime_error(message) {}
};

[[nodiscard]] inline std::string hex32(std::uint32_t value) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x00000000";
    for (int i = 0; i < 8; ++i) {
        out[9 - i] = digits[value & 0xFu];
        value >>= 4u;
    }
    return out;
}

[[nodiscard]] inline std::uint16_t read_le16(const std::uint8_t *ptr) noexcept {
    std::uint16_t value{};
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

[[nodiscard]] inline std::uint32_t read_le32(const std::uint8_t *ptr) noexcept {
    std::uint32_t value{};
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

[[nodiscard]] inline std::uint64_t read_le64(const std::uint8_t *ptr) noexcept {
    std::uint64_t value{};
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

inline void write_le16(std::uint8_t *ptr, std::uint16_t value) noexcept {
    std::memcpy(ptr, &value, sizeof(value));
}

inline void write_le32(std::uint8_t *ptr, std::uint32_t value) noexcept {
    std::memcpy(ptr, &value, sizeof(value));
}

inline void write_le64(std::uint8_t *ptr, std::uint64_t value) noexcept {
    std::memcpy(ptr, &value, sizeof(value));
}

[[nodiscard]] constexpr std::int32_t sign_extend(std::uint32_t value, int bits) noexcept {
    const std::uint32_t mask = 1u << (bits - 1);
    return static_cast<std::int32_t>((value ^ mask) - mask);
}

[[nodiscard]] constexpr std::uint32_t ror32(std::uint32_t value, std::uint32_t amount) noexcept {
    amount &= 31u;
    if (amount == 0u) return value;
    return std::rotr(value, static_cast<int>(amount));
}

} // namespace vitarecomp
