#pragma once
// Unaligned big-endian loads and stores for exchange wire formats. memcpy of a fixed size
// compiles to a single mov, and the byte swap to a bswap/movbe: no branches, no copies.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cpeed::sys {

inline std::uint16_t load_be16(const std::byte* p) {
    std::uint16_t v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline std::uint32_t load_be32(const std::byte* p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline std::uint64_t load_be64(const std::byte* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}
// 6-byte field (ITCH timestamps): two loads, no loop.
inline std::uint64_t load_be48(const std::byte* p) {
    return (static_cast<std::uint64_t>(load_be16(p)) << 32) | load_be32(p + 2);
}

inline void store_be16(std::byte* p, std::uint16_t v) {
    v = __builtin_bswap16(v);
    std::memcpy(p, &v, 2);
}
inline void store_be32(std::byte* p, std::uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
}
inline void store_be64(std::byte* p, std::uint64_t v) {
    v = __builtin_bswap64(v);
    std::memcpy(p, &v, 8);
}
inline void store_be48(std::byte* p, std::uint64_t v) {
    store_be16(p, static_cast<std::uint16_t>(v >> 32));
    store_be32(p + 2, static_cast<std::uint32_t>(v));
}

}  // namespace cpeed::sys
