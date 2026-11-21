#pragma once

#include <bit>
#include <concepts>
#include <cstdint>
#include <span>
#include <string>
#include <vector>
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

} // namespace fdb
