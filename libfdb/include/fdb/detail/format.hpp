#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace fdb {

using byte = unsigned char;

// File layout:
//   header: magic(4) | version(1) | valueTypeId(1) | flags(1)
//   entry : tombstone(1) | keySize(1) | valueSize(2, LE) | key | value | crc32(4, LE)
// The crc covers everything in the entry except the crc itself.
inline constexpr std::array<byte, 4> kMagic{'F', 'D', 'B', '1'};
inline constexpr byte        kFormatVersion   = 0;
inline constexpr std::size_t kHeaderSize      = 7;
inline constexpr std::size_t kEntryPrefixSize = 4;  // tombstone(1) + key size(1) + value size(2)
inline constexpr std::size_t kCrcSize         = 4;
inline constexpr std::size_t kMaxKeySize      = 255;    // 1-byte field
inline constexpr std::size_t kMaxValueSize    = 65535;  // 2-byte field

enum class valueTypeId : byte {
    bytes   = 1,
    string  = 2,
    int32   = 3,
    int64   = 4,
    float64 = 5,
    user    = 128,
};

struct header {
    byte        version;
    valueTypeId typeId;
    byte        flags;
};

} // namespace fdb
