#include <fdb/detail/fileHandler.hpp>
#include <algorithm>
#include <array>

#include <fdb/detail/bytes.hpp>
#include <fdb/detail/errors.hpp>

namespace fs = std::filesystem;

namespace fdb {

namespace {

struct entryPrefix {
    byte        tombstone;
    std::size_t keySize;
    std::size_t valueSize;
    std::size_t total;   // whole entry, including prefix and crc
};

entryPrefix parsePrefix(const byte* p) {
    entryPrefix e{};
    e.tombstone = p[0];
    e.keySize   = p[1];
    e.valueSize = readU16(p + 2);
    e.total     = kEntryPrefixSize + e.keySize + e.valueSize + kCrcSize;
    return e;
}

// `entry` must hold exactly e.total bytes.
void validateEntry(std::span<const byte> entry, const entryPrefix& e, std::uint64_t offset) {
    const std::size_t bodySize = e.total - kCrcSize;
    const std::uint32_t stored = readU32(entry.data() + bodySize);
    if (crc32(entry.first(bodySize)) != stored)
        throw corruptionError("checksum mismatch", offset);
    if (e.tombstone > 1)
        throw corruptionError("invalid tombstone byte", offset);
    if (e.keySize == 0)
        throw corruptionError("empty key", offset);
    if (e.tombstone == 1 && e.valueSize != 0)
        throw corruptionError("tombstone entry with a value", offset);
}

} // namespace

fileHandler fileHandler::create(const fs::path& path, valueTypeId type) {
    if (fs::exists(path))
        throw ioError("file already exists: " + path.string());

    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
    if (!f) throw ioError("cannot create file: " + path.string());

    fileHandler h(path, std::move(f));
    h.writeHeader(type);
    return h;
}

fileHandler fileHandler::open(const fs::path& path, valueTypeId expectedType) {
    if (!fs::is_regular_file(path))
        throw ioError("file not found: " + path.string());

    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!f) throw ioError("cannot open file: " + path.string());

    fileHandler h(path, std::move(f));
    h.fileSize = fs::file_size(path);

    const header hdr = h.readHeader();
    if (hdr.version != kFormatVersion)
        throw formatError("unsupported format version " + std::to_string(hdr.version));
    if (hdr.typeId != expectedType)
        throw formatError("value type mismatch: file has type id " +
                          std::to_string(static_cast<int>(hdr.typeId)) + ", expected " +
                          std::to_string(static_cast<int>(expectedType)));
    return h;
}

void fileHandler::writeHeader(valueTypeId type) {
    std::array<byte, kHeaderSize> h{};
    std::copy(kMagic.begin(), kMagic.end(), h.begin());
    h[4] = kFormatVersion;
    h[5] = static_cast<byte>(type);
    h[6] = 0;  // flags, reserved

    file.seekp(0);
    file.write(reinterpret_cast<const char*>(h.data()), h.size());
    file.flush();
    if (!file) throw ioError("failed to write header");
    fileSize = kHeaderSize;
}

header fileHandler::readHeader() {
    if (fileSize < kHeaderSize)
        throw formatError("file is too small to contain a header");

    std::array<byte, kHeaderSize> h{};
    readExact(0, h.data(), h.size());

    if (!std::equal(kMagic.begin(), kMagic.end(), h.begin()))
        throw formatError("bad magic bytes: not an FDB file");

    return header{h[4], static_cast<valueTypeId>(h[5]), h[6]};
}

void fileHandler::readExact(std::uint64_t offset, byte* dst, std::size_t n) {
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset));
    file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
    if (!file) {
        file.clear();
        throw ioError("read failed at offset " + std::to_string(offset));
    }
}

void fileHandler::scan(const scanCallback& onEntry) {
    std::uint64_t offset = kHeaderSize;
    std::vector<byte> buf;

    while (offset < fileSize) {
        const std::uint64_t remaining = fileSize - offset;
        if (remaining < kEntryPrefixSize) break;  // torn tail

        std::array<byte, kEntryPrefixSize> prefix{};
        readExact(offset, prefix.data(), prefix.size());

        const entryPrefix e = parsePrefix(prefix.data());
        if (remaining < e.total) break;           // torn tail

        buf.resize(e.total);
        readExact(offset, buf.data(), e.total);
        validateEntry(buf, e, offset);

        entryInfo info{
            offset,
            e.tombstone == 1,
            std::string(reinterpret_cast<const char*>(buf.data() + kEntryPrefixSize), e.keySize)
        };
        onEntry(std::move(info));
        offset += e.total;
    }

    if (offset < fileSize)
        truncateTo(offset);  // drop the incomplete last entry so appends stay valid
}

std::uint64_t fileHandler::appendEntry(const std::string& key, std::span<const byte> value) {
    return writeEntry(false, key, value);
}

void fileHandler::appendTombstone(const std::string& key) {
    writeEntry(true, key, {});
}

std::uint64_t fileHandler::writeEntry(bool tombstone, const std::string& key,
                                      std::span<const byte> value) {
    if (key.empty() || key.size() > kMaxKeySize)
        throw sizeLimitError("key size must be 1.." + std::to_string(kMaxKeySize) +
                             " bytes, got " + std::to_string(key.size()));
    if (value.size() > kMaxValueSize)
        throw sizeLimitError("value size must be at most " + std::to_string(kMaxValueSize) +
                             " bytes, got " + std::to_string(value.size()));

    std::vector<byte> buf;
    buf.reserve(kEntryPrefixSize + key.size() + value.size() + kCrcSize);
    buf.push_back(tombstone ? 1 : 0);
    buf.push_back(static_cast<byte>(key.size()));
    writeU16(buf, static_cast<std::uint16_t>(value.size()));
    buf.insert(buf.end(), key.begin(), key.end());
    buf.insert(buf.end(), value.begin(), value.end());
    writeU32(buf, crc32(buf));

    const std::uint64_t offset = fileSize;
    file.clear();
    file.seekp(static_cast<std::streamoff>(offset));
    file.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    file.flush();
    if (!file) {
        // Don't leave half an entry behind: a later, shorter entry would not
        // overwrite it completely and the file would stop being scannable.
        try { truncateTo(offset); } catch (const error&) {}
        throw ioError("failed to write entry at offset " + std::to_string(offset));
    }

    fileSize += buf.size();
    return offset;
}

void fileHandler::readValue(std::uint64_t offset, std::vector<byte>& out) {
    if (offset < kHeaderSize || fileSize < kEntryPrefixSize + kCrcSize ||
        offset > fileSize - (kEntryPrefixSize + kCrcSize))
        throw corruptionError("entry offset out of range", offset);

    std::array<byte, kEntryPrefixSize> prefix{};
    readExact(offset, prefix.data(), prefix.size());

    const entryPrefix e = parsePrefix(prefix.data());
    if (fileSize - offset < e.total)
        throw corruptionError("entry extends past the end of the file", offset);

    std::vector<byte> buf(e.total);
    readExact(offset, buf.data(), e.total);
    validateEntry(buf, e, offset);
    if (e.tombstone == 1)
        throw corruptionError("index points to a tombstone", offset);

    const auto valueBegin = buf.begin() + static_cast<std::ptrdiff_t>(kEntryPrefixSize + e.keySize);
    out.assign(valueBegin, valueBegin + static_cast<std::ptrdiff_t>(e.valueSize));
}

void fileHandler::truncateTo(std::uint64_t newSize) {
    file.close();
    std::error_code ec;
    fs::resize_file(path, newSize, ec);
    if (ec) throw ioError("failed to truncate file: " + ec.message());

    file.clear();
    file.open(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!file) throw ioError("failed to reopen file after truncation");
    fileSize = newSize;
}

} // namespace fdb
