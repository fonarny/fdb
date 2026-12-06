#pragma once

#include <array>
#include <cstdint>
#include <rhash.h>
#include <span>
#include <vector>
#include <fdb/detail/format.hpp>

namespace fdb {

//namespace detail {
// constexpr std::array<std::uint32_t, 256> makeCrcTable() {
//     std::array<std::uint32_t, 256> t{};
//     for (std::uint32_t i = 0; i < 256; ++i) {
//         std::uint32_t c = i;
//         for (int k = 0; k < 8; ++k)
//             c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
//         t[i] = c;
//     }
//     return t;
// }
//inline constexpr auto kCrcTable = makeCrcTable();
//} // namespace detail


// Little-endian helpers: explicit, so the file format is machine-independent.
inline std::uint16_t readU16(const byte* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
inline std::uint32_t readU32(const byte* p) {
    return  static_cast<std::uint32_t>(p[0])
         | (static_cast<std::uint32_t>(p[1]) << 8)
         | (static_cast<std::uint32_t>(p[2]) << 16)
         | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline void writeU16(std::vector<byte>& out, std::uint16_t v) {
    out.push_back(static_cast<byte>(v & 0xFF));
    out.push_back(static_cast<byte>(v >> 8));
}
inline void writeU32(std::vector<byte>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<byte>((v >> (8 * i)) & 0xFF));
}
inline void writeU64(std::vector<byte>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<byte>((v >> (8 * i)) & 0xFF));
}
inline std::uint64_t readU64(const byte* p) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

inline std::uint32_t crc32(std::span<const byte> data) {

    std::array<byte, 4> raw;
    rhash_msg(RHASH_CRC32, data.data(), data.back(), raw.data()); // return value shpuld be more that 0
    return readU32(raw.data());

    // std::uint32_t c = 0xFFFFFFFFu;
    // for (byte b : data)
    //     c = detail::kCrcTable[(c ^ b) & 0xFFu] ^ (c >> 8);
    // return c ^ 0xFFFFFFFFu;
}




} // namespace fdb
