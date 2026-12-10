#pragma once

#include <bit>
#include <concepts>
#include <cstdint>
#include <span>
#include <string>
#include <algorithm>
#include <vector>
#include <unordered_map>
#include <fdb/detail/bytes.hpp>
#include <fdb/detail/errors.hpp>
#include <fdb/detail/format.hpp>

namespace fdb {

// A user type T works out of the box if it provides
//     void serialize(std::vector<fdb::byte>& out) const;      // non-static, const
//     static T deserialize(std::span<const fdb::byte> in);    // static
// If you cannot modify T, specialize fdb::serializer<T> instead.

// checks if user class has serializer capabilities
template <typename valueType>
concept hasSerializerFunction = requires(const valueType& obj, std::vector<byte>& out, std::span<const byte> in) { 
    obj.serialize(out);
    { valueType::deserialize(in) } -> std::same_as<valueType>;
};

// primary definition for user classes
template <typename valueType> struct serializer { 
    static constexpr valueTypeId typeId = valueTypeId::user;

    static void serialize(const valueType& obj, std::vector<byte>& out)
        requires hasSerializerFunction<valueType> {
        obj.serialize(out);
    }
    static valueType deserialize(std::span<const byte> in)
        requires hasSerializerFunction<valueType> {
        return valueType::deserialize(in);
    }
};


// common concept for serializer
template <typename valueType>
concept serializable = requires(const valueType& v, std::vector<byte>& out, std::span<const byte> in) {
    { serializer<valueType>::typeId } -> std::convertible_to<valueTypeId>;
    serializer<valueType>::serialize(v, out);
    { serializer<valueType>::deserialize(in) } -> std::same_as<valueType>;
};

template <> struct serializer<std::string> {
    static constexpr valueTypeId typeId = valueTypeId::string;
    static void serialize(const std::string& v, std::vector<byte>& out) {
        out.insert(out.end(), v.begin(), v.end());
    }
    static std::string deserialize(std::span<const byte> in) {
        return std::string(reinterpret_cast<const char*>(in.data()), in.size());
    }
};

template <> struct serializer<std::vector<byte>> {
    static constexpr valueTypeId typeId = valueTypeId::bytes;
    static void serialize(const std::vector<byte>& v, std::vector<byte>& out) {
        out.insert(out.end(), v.begin(), v.end());
    }
    static std::vector<byte> deserialize(std::span<const byte> in) {
        return {in.begin(), in.end()};
    }
};

template <> struct serializer<std::int32_t> {
    static constexpr valueTypeId typeId = valueTypeId::int32;
    static void serialize(std::int32_t v, std::vector<byte>& out) {
        writeU32(out, static_cast<std::uint32_t>(v));
    }
    static std::int32_t deserialize(std::span<const byte> in) {
        if (in.size() != 4) throw corruptionError("bad int32 payload size", 0);
        return static_cast<std::int32_t>(readU32(in.data()));
    }
};

template <> struct serializer<std::int64_t> {
    static constexpr valueTypeId typeId = valueTypeId::int64;
    static void serialize(std::int64_t v, std::vector<byte>& out) {
        writeU64(out, static_cast<std::uint64_t>(v));
    }
    static std::int64_t deserialize(std::span<const byte> in) {
        if (in.size() != 8) throw corruptionError("bad int64 payload size", 0);
        return static_cast<std::int64_t>(readU64(in.data()));
    }
};

template <> struct serializer<double> {
    static constexpr valueTypeId typeId = valueTypeId::float64;
    static void serialize(double v, std::vector<byte>& out) {
        writeU64(out, std::bit_cast<std::uint64_t>(v));
    }
    static double deserialize(std::span<const byte> in) {
        if (in.size() != 8) throw corruptionError("bad float64 payload size", 0);
        return std::bit_cast<double>(readU64(in.data()));
    }
};

template <> struct serializer<std::unordered_map<std::string, off_t>> {
    static constexpr valueTypeId typeId = valueTypeId::unordered_map_string_off_t;
    static void serialize(const std::unordered_map<std::string, off_t>& v, std::vector<byte>& out) {
        // out.insert(out.end(), v.begin(), v.end());
        // map.reserve(v.size() * kMapEntrySize);
        std::for_each(v.cbegin(), v.cend(), [&out](const std::pair<std::string, std::uint64_t>& entry) {
            int i = 0;
            for(char c : entry.first) { out.push_back(c); i++; }
            out.push_back('\0');
//            while (i < kMaxKeySize + 1) { map.push_back('\0'); i++; }
            writeU64(out, static_cast<std::uint64_t>(entry.second));
        });

    }
    static void serializePartially(const std::unordered_map<std::string, off_t>& v, std::vector<byte>& out, 
        std::unordered_map<std::string, off_t>::const_iterator lborder, std::unordered_map<std::string, off_t>::const_iterator rborder) {
            std::for_each(lborder, rborder, [&out](const std::pair<std::string, std::uint64_t>& entry) {
            int i = 0;
            for(char c : entry.first) { out.push_back(c); i++; }
            out.push_back('\0');
//            while (i < kMaxKeySize + 1) { map.push_back('\0'); i++; }
            writeU64(out, static_cast<std::uint64_t>(entry.second));
        });
    }
    static size_t deserializePartially(std::span<const byte> in, std::pair<std::string, off_t>& out) {
        off_t terminatorOffset = findTerminator(in);
        if (terminatorOffset != -1 && in.size() >= terminatorOffset + kOffsetSize + 1) {
            out.first = readString(in.data());
            out.second = readU64(in.data() + terminatorOffset + 1);
            return terminatorOffset + kOffsetSize + 1;
        }
        else { return 0; }
    }

    static std::string deserialize(std::span<const byte> in) {
        return std::string(reinterpret_cast<const char*>(in.data()), in.size());
    }
};


} // namespace fdb
