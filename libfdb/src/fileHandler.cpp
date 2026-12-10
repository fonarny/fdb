#include "fdb/detail/format.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <rhash.h>

#include <fdb/detail/fileHandler.hpp>
#include <fdb/detail/bytes.hpp>
#include <fdb/detail/errors.hpp>
#include "fdb/detail/map.hpp"
#include <vector>
#include <iostream>


namespace fs = std::filesystem;

namespace fdb {

namespace {

// Always pass a copy of errno taken right after the failed call:
// building the message may allocate and overwrite errno.
[[noreturn]] void throwIo(const std::string& what, int err) {
    throw ioError(what + ": " + std::string(strerror(err)), err);
}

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
void validateEntry(std::span<const byte> entry, const entryPrefix& e, off_t offset) {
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

std::array<byte, kHeaderSize> encodeHeader(valueTypeId type) {

    size_t cursor = 0;

    std::array<byte, kHeaderSize> h{};
    std::copy(kMagic.begin(), kMagic.end(), h.begin()); cursor += kMagic.size();
    h[cursor] = kFormatVersion; cursor++;
    h[cursor] = static_cast<byte>(type); cursor++;
    h[cursor] = 0; cursor++;

    std::vector<byte> crc; crc.reserve(kCrcSize);
    writeU32(crc, crc32(std::span<byte>(h.data(), kHeaderSize - kCrcSize)));
    ::memcpy(h.data() + cursor, crc.data(), kCrcSize);
    return h;
}

std::vector<byte> encodeEntry(bool tombstone, const std::string& key, std::span<const byte> value) {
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
    return buf;
}

// Writes all of `data` at `offset`: handles short writes and EINTR.
void writeAll(int fd, std::span<const byte> data, off_t offset) {
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::pwrite(fd, data.data() + done, data.size() - done,
                                   offset + static_cast<off_t>(done));
        if (n == -1) {
            const int err = errno;
            if (err == EINTR) continue;
            throwIo("write failed", err);   // e.g. ENOSPC, EIO
        }
        if (n == 0) throw ioError("write failed: no progress");
        done += static_cast<std::size_t>(n);
    }
}

inline std::uint64_t countMapEntries(size_t indexSize) { return indexSize / (kMaxValueSize + 1 + kMaxKeySize); }

} // namespace

fileHandler fileHandler::create(const fs::path& path, valueTypeId type) {
    fileDescriptor fd(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR,
                             S_IRUSR | S_IWUSR | S_IRGRP)); // -rw-r-----
    if (fd.get() == -1) {
        const int err = errno;              // EEXIST, EACCES, ENOENT...
        throwIo("cannot create " + path.string(), err);
    }

    try {
        writeAll(fd.get(), encodeHeader(type), 0);
    } catch (...) {
        ::unlink(path.c_str());             // do not leave a file without a header behind
        throw;
    }
    return fileHandler(path, std::move(fd), type, static_cast<off_t>(kHeaderSize));
}

fileHandler fileHandler::open(const fs::path& path, valueTypeId expectedType) {
    fileDescriptor fd(::open(path.c_str(), O_RDWR));
    if (fd.get() == -1) {
        const int err = errno;              // ENOENT, EACCES, EISDIR...
        throwIo("cannot open " + path.string(), err);
    }

    struct stat st{};
    if (::fstat(fd.get(), &st) == -1) {
        const int err = errno;
        throwIo("cannot stat " + path.string(), err);
    }
    if (!S_ISREG(st.st_mode))
        throw ioError("not a regular file: " + path.string());

    fileHandler h(path, std::move(fd), expectedType, st.st_size);

    const header hdr = h.readHeader();
    if (hdr.version != kFormatVersion)
        throw formatError("unsupported format version " + std::to_string(hdr.version));
    if (hdr.typeId != expectedType)
        throw formatError("value type mismatch: file has type id " +
                          std::to_string(static_cast<int>(hdr.typeId)) + ", expected " +
                          std::to_string(static_cast<int>(expectedType)));
//    h.formatVersion = hdr.version;
    return h;
}

// std::array<byte, kMapHeaderSize> fileHandler::encodeMapHeader(std::uint32_t checkSum, std::uint64_t numEntries) {

//     struct stat st{};
//     if (::fstat(fd.get(), &st) == -1) {
//         const int err = errno;
//         throw mapError("cannot stat " + path.string() + std::string(strerror(err)));
//     }
//     if (!S_ISREG(st.st_mode))
//         throw mapError("not a regular file: " + path.string());


//     std::vector<byte> h;
//     h.reserve(kMapHeaderSize);
// //    std::copy(kMapMagic.begin(), kMapMagic.end(), h.begin());
//     h.insert(h.end(), kMapMagic.cbegin(), kMapMagic.end());
//     h.push_back(kFormatVersion);
//     writeU64(h, static_cast<std::uint64_t>(st.st_size));
//     writeU64(h, static_cast<std::uint64_t>(st.st_dev));
//     writeU64(h, static_cast<std::uint64_t>(st.st_ino));
//     writeU64(h, static_cast<std::uint64_t>(st.st_mtime));
//     writeU64(h, static_cast<std::uint64_t>(st.st_ctime));
//     write256(h, sha256().data());
//     writeU64(h, numEntries);
//     writeU32(h, checkSum);

//     std::array<byte, kMapHeaderSize> result;
//     std::copy(h.begin(), h.end(), result.begin());

//     return result;
// }
// std::array<byte, kSha256Size> fileHandler::sha256() { 
//     const size_t chunkSize = 4096;
//     off_t offset = 0;

//     rhash ctx = rhash_init(RHASH_SHA256);

//     ssize_t bytesRead;
//     byte* buf = static_cast<byte*>(malloc(chunkSize));
//     do {
//         bytesRead = 0;
//         while (bytesRead < chunkSize) {
//             const ssize_t readHere = ::pread(fd.get(), buf + bytesRead, chunkSize - bytesRead, offset + static_cast<off_t>(bytesRead));
//             if (readHere == -1) {
//                 const int err = errno;
//                 if (err == EINTR) continue;     // interrupted by a signal: just retry
//                 free(buf);
//                 rhash_free(ctx);
//                 throwIo("read failed", err);
//             }

//             if (readHere == 0) break;
//             bytesRead += static_cast<std::size_t>(readHere);
//         }
//         rhash_update(ctx, buf, static_cast<std::size_t>(bytesRead));
//         offset += bytesRead;
//     } while(bytesRead == static_cast<ssize_t>(chunkSize));
//     free(buf);

//     std::array<byte, kSha256Size> result;

//     rhash_final(ctx, result.data());
//     rhash_free(ctx);

//     return result;

// }

void fileHandler::createMap(const getMapChunkCallback& getChunk) {

    int mapFd;
    try {
        std::filesystem::path mapPath = path;
        mapPath.replace_extension(".fdbm");

        struct stat dummy{};
        if (::stat(mapPath.c_str(), &dummy) == 0) { 
            int status = unlink(mapPath.c_str());
            if (status == -1) {
                throw mapError("Unable to delete " + mapPath.string() + ": " + strerror(errno));
            }
        }
        
        mapFd = ::open(mapPath.c_str(), O_CREAT | O_EXCL | O_RDWR, 
        S_IRUSR | S_IWUSR | S_IRGRP); // -rw-r-----

        if (mapFd == -1) {
            const int err = errno;              // ENOENT, EACCES, EISDIR...
            throw mapError("cannot open " + path.string() + ": " + strerror(err));
        }

        struct stat st{};
        if (::fstat(mapFd, &st) == -1) {
            std::cout << "trying to stat map file" << std::endl;
            const int err = errno;
            throw mapError("cannot stat " + path.string() + strerror(err));
        }
        if (!S_ISREG(st.st_mode))
            throw mapError("not a regular file: " + path.string());



        writeAll(mapFd, encodeMapHeader(fd.get(), kFormatVersion, path), 0); // header

        std::cout << "wrote map header" << std::endl;

        const int numEntriesPerChunk = 256;
        int entriesRead;
        off_t cursor = kMapHeaderSize;
        rhash ctx = rhash_init(RHASH_CRC32);

        int numRead = 0;

        do {
            std::vector<byte> chunk;
            entriesRead = getChunk(chunk, numEntriesPerChunk); numRead += entriesRead;
            // std::cout << "read " << entriesRead << " entries" << std::endl;
            // std::cout << "cursor =  " << cursor << std::endl;
            // std::cout << "summary: " << numRead << " entries" << std::endl;
            writeAll(mapFd, chunk, cursor);
            cursor += chunk.size();
            rhash_update(ctx, chunk.data(), chunk.size());
        } while(entriesRead == numEntriesPerChunk);
        std::array<byte, kCrcSize> crc;
        rhash_final(ctx, crc.data());
        rhash_free(ctx);
        writeAll(mapFd, crc, cursor);

        std::cout << "wrote map" << std::endl;

//        writeAll(mapFd, data, kMapHeaderSize); // map

//        std::vector<byte> crc;
        //writeU32(crc, crc32(data));
        //writeAll(mapFd, crc, kMapHeaderSize + data.size()); // checksum
    }
    catch(mapError err) {
        if (::close(mapFd) == -1) { std::cout << "CRYING REALLY BAD" << std::endl; }
        throw err;
    }

    // std::cout << "MAP CREATED" << std::endl;

    if (::close(mapFd) == -1) { std::cout << "CRYING REALLY BAD" << std::endl; }

}

header fileHandler::readHeader() {
    if (static_cast<std::size_t>(fileSize) < kHeaderSize)
        throw formatError("file is too small to contain a header");

//    std::array<byte, kHeaderSize - kCrcSize> h{};
    std::array<byte, kHeaderSize> h{};
    readExact(0, h.data(), h.size());

    if (!std::equal(kMagic.begin(), kMagic.end(), h.begin()))
        throw formatError("bad magic bytes: not an FDB file");

    std::array<byte, kCrcSize> expectedCrc{};
    readExact(kHeaderSize - kCrcSize, expectedCrc.data(), expectedCrc.size());

    std::vector<byte> actualCrc; actualCrc.reserve(kCrcSize);
    writeU32(actualCrc, crc32(std::span<byte>(h.data(), kHeaderSize - kCrcSize)));

    std::cout << "crc32: expected " << readU32(expectedCrc.data()) << " actual " << readU32(actualCrc.data()) << std::endl;

    if (::memcmp(actualCrc.data(), expectedCrc.data(), kCrcSize) != 0) throw corruptionError("corrupted header", 0);

//    formatVersion = h[4];

    return header{h[4], static_cast<valueTypeId>(h[5]), h[6]};
}

// mapHeader readMapHeader(int mapFd) {

//     struct stat st{};
//     if (!::fstat(mapFd, &st)) { throw mapError("Unable to stat map file:" + std::string(strerror(errno))); }

//     if (st.st_size < kMapHeaderSize) { throw mapError("Map file is too small to contain a header"); }

//     // std::array<byte, kMapHeaderSize - kCrcSize> buf;
//     byte* buf = static_cast<byte*>(malloc(kMapHeaderSize - kCrcSize));
//     int currentIndex = 0;
//     readExactFromMap(mapFd, 0, buf, kMapHeaderSize - kCrcSize);

//     mapHeader h;

//     memcpy(h.magic.data(), buf, 4); buf += 4;
//     h.version = *buf; buf++;
//     h.size = readU64(buf); buf += kMetaSize;
//     h.device = readU64(buf); buf += kMetaSize;
//     h.inode = readU64(buf); buf += kMetaSize;
//     h.mtime = readU64(buf); buf += kMetaSize;
//     h.ctime = readU64(buf); buf += kMetaSize;
//     memcpy(h.sha256.data(), buf, kCrcSize); buf += kSha256Size;
//     h.numEntries = readU64(buf); buf += kNumEntriesSize;
//     h.crc32 = readU32(buf);

//     return h;
// }

// void fileHandler::readExactFromMap(int fd, off_t offset, byte* dst, std::size_t n) {
//     std::size_t done = 0;
//     while (done < n) {
//         const ssize_t r = ::pread(fd, dst + done, n - done, offset + static_cast<off_t>(done));
//         if (r == -1) {
//             const int err = errno;
//             if (err == EINTR) continue;     // interrupted by a signal: just retry
//             throw mapError("map read failed" + std::string(strerror(err)));
//         }
//         if (r == 0) throw mapError("map read failed: unexpected end of file");
//         done += static_cast<std::size_t>(r);
//     }
// }

void fileHandler::readExact(off_t offset, byte* dst, std::size_t n) {
    std::size_t done = 0;
    while (done < n) {
        const ssize_t r = ::pread(fd.get(), dst + done, n - done, offset + static_cast<off_t>(done));
        if (r == -1) {
            const int err = errno;
            if (err == EINTR) continue;     // interrupted by a signal: just retry
            throwIo("read failed", err);
        }
        if (r == 0) throw ioError("read failed: unexpected end of file");
        done += static_cast<std::size_t>(r);
    }
}

void fileHandler::truncateTo(off_t newSize) {
    if (::ftruncate(fd.get(), newSize) == -1) {   // -1 is the failure, 0 is success
        const int err = errno;
        throwIo("cannot truncate file", err);
    }
    fileSize = newSize;
}

void fileHandler::scan(const scanCallback& onEntry) {
    off_t offset = static_cast<off_t>(kHeaderSize);
    std::vector<byte> buf;

    while (offset < fileSize) {
        const auto remaining = static_cast<std::size_t>(fileSize - offset);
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
        offset += static_cast<off_t>(e.total);
    }

    // drop the incomplete last entry so that later appends stay valid
    if (offset < fileSize) truncateTo(offset);
}
void fileHandler::readMap(const mapParsingCallback &parseMapChunk) {

    int mapFd;
    struct stat mapst{};
    try {
        std::filesystem::path mapPath(path);
        mapPath.replace_extension(".fdbm");

        mapFd = ::open(mapPath.c_str(), O_RDONLY);
        if (mapFd == -1) {
            throw mapError("Unable to open map file " + mapPath.string() + " :" + strerror(errno));
        }

        std::cout << "mapFd opened successfully" << std::endl;

        if (::fstat(mapFd, &mapst) == -1) {
            throw mapError("Unable to stat map file " + mapPath.string() + " :" + strerror(errno));
        }
        else if (!S_ISREG(mapst.st_mode)) {
            throw mapError("Map file " + mapPath.string() + " is not a regular file");
        }

        std::cout << "map file stat success" << std::endl;

        mapHeader h = readMapHeader(mapFd, mapst);

        struct stat st{};
        if (::fstat(fd.get(), &st) == -1) {
            throw mapError("Unable to stat main file " + mapPath.string() + " :" + strerror(errno));
        }
        else if (!S_ISREG(st.st_mode)) {
            throw mapError("Map file " + mapPath.string() + " is not a regular file");
        }

        std::cout << "main file stat success" << std::endl;

        validateMap(h, kFormatVersion, st, fd.get());
    }
    catch(mapError err) { if (::close(mapFd) == -1) { std::cout << "CRYING REALLY BAD" << std::endl; } throw err; }

    const size_t chunkSize = 4096;
    std::array<byte, chunkSize> chunk;

    try {
    //    size_t mapBodyVolume = h.numEntries * (kMaxKeySize + 1 + kOffsetSize) + kCrcSize;
        // size_t mapBodyVolume = mapst.st_size - kMapHeaderSize - kCrcSize;
        size_t mapBodyVolume = mapst.st_size - kMapHeaderSize;
        //map = static_cast<byte*>(malloc(mapBodyVolume));

//        readExactFromMap(mapFd, kMapHeaderSize, map.data(), mapBodyVolume);

//        std::cout << "crc32: expected " << readU32(crc) << " actual " << crc32(std::span<byte>(map, mapBodyVolume - kCrcSize)) << std::endl;

//        if (crc32(std::span<byte>(map, mapBodyVolume - kCrcSize)) != readU32(crc)) throw mapError("Corrupted map file: bad body crc");

        rhash ctx = rhash_init(RHASH_CRC32);

        off_t cursor = kMapHeaderSize;
        size_t bytesParsed;
        do {
            int bytesLeft = (mapst.st_size - kCrcSize) - cursor;
            size_t bytesToRead = bytesLeft < chunkSize ? bytesLeft : chunkSize;

            readExactFromMap(mapFd, cursor, chunk.data(), bytesToRead);

            bytesParsed = parseMapChunk(std::span<byte>(chunk.data(), bytesToRead));

            rhash_update(ctx, chunk.data(), bytesParsed);

            cursor += bytesParsed;

        } while(bytesParsed != 0);

        byte* actualCrc = static_cast<byte*>(malloc(kCrcSize));
        rhash_final(ctx, actualCrc);
        rhash_free(ctx);

        byte* expectedCrc = static_cast<byte*>(malloc(kCrcSize));

        try { readExactFromMap(mapFd, cursor, expectedCrc, kCrcSize); }
        catch (mapError err) { 
            free(actualCrc);
            free(expectedCrc);
            if (::close(mapFd) == -1) { std::cout << "CRYING REALLY BAD" << std::endl; } throw err;
        }

        std::cout << "crc32: expected " << readU32(expectedCrc) << " actual " << readU32(actualCrc) << std::endl;

        if (::memcmp(expectedCrc, actualCrc, kCrcSize)) throw mapError("Corrupted map file: bad body crc");

        free(actualCrc);
        free(expectedCrc);

//        std::cout << "MAP READ SUCCESSFULLY" << std::endl;

    }
    catch(mapError err) {
        if (::close(mapFd) == -1) { std::cout << "CRYING REALLY BAD" << std::endl; } throw err;
    }

    if (::close(mapFd) == -1) { std::cout << "CRYING REALLY BAD" << std::endl; }

}

off_t fileHandler::appendEntry(const std::string& key, std::span<const byte> value) {
    return writeEntry(false, key, value);
}

void fileHandler::appendTombstone(const std::string& key) {
    writeEntry(true, key, {});
}

off_t fileHandler::writeEntry(bool tombstone, const std::string& key,
                              std::span<const byte> value) {
    const std::vector<byte> buf = encodeEntry(tombstone, key, value);
    const off_t offset = fileSize;

    try {
        writeAll(fd.get(), buf, offset);
    } catch (const ioError&) {
        // Don't leave half an entry behind: a later, shorter entry would not
        // overwrite it completely and the file would stop being scannable.
        try { truncateTo(offset); } catch (const ioError&) {}
        throw;
    }

    fileSize += static_cast<off_t>(buf.size());
    return offset;
}

void fileHandler::readValue(off_t offset, std::vector<byte>& out) {
    constexpr off_t minEntry = static_cast<off_t>(kEntryPrefixSize + kCrcSize);
    if (offset < static_cast<off_t>(kHeaderSize) || fileSize < minEntry ||
        offset > fileSize - minEntry)
        throw corruptionError("entry offset out of range", offset);

    std::array<byte, kEntryPrefixSize> prefix{};
    readExact(offset, prefix.data(), prefix.size());

    const entryPrefix e = parsePrefix(prefix.data());
    if (static_cast<std::size_t>(fileSize - offset) < e.total)
        throw corruptionError("entry extends past the end of the file", offset);

    std::vector<byte> buf(e.total);
    readExact(offset, buf.data(), e.total);
    validateEntry(buf, e, offset);
    if (e.tombstone == 1)
        throw corruptionError("index points to a tombstone", offset);

    const auto valueBegin = buf.begin() + static_cast<std::ptrdiff_t>(kEntryPrefixSize + e.keySize);
    out.assign(valueBegin, valueBegin + static_cast<std::ptrdiff_t>(e.valueSize));
}

std::unordered_map<std::string, off_t>
fileHandler::compact(const std::unordered_map<std::string, off_t>& live) {
    // keep the original relative order of the entries
    // std::vector<std::pair<off_t, const std::string*>> order;
    // order.reserve(live.size());
    // for (const auto& [key, offset] : live) order.emplace_back(offset, &key);
    // std::sort(order.begin(), order.end(),
    //           [](const auto& a, const auto& b) { return a.first < b.first; });

    // the temporary file must be on the same filesystem as the original, or rename() fails
    std::string tmpName = path.string() + ".XXXXXX";
    const int rawFd = ::mkstemp(tmpName.data());
    if (rawFd == -1) {
        const int err = errno;
        throwIo("cannot create a temporary file next to " + path.string(), err);
    }
    fileDescriptor tmp(rawFd);

    std::unordered_map<std::string, off_t> newOffsets;
    off_t newSize = static_cast<off_t>(kHeaderSize);

    try {
        // mkstemp() makes the file 0600: keep the permissions of the original instead
        struct stat st{};
        if (::fstat(fd.get(), &st) == -1) {
            const int err = errno;
            throwIo("cannot stat " + path.string(), err);
        }
        if (::fchmod(tmp.get(), st.st_mode & 07777) == -1) {
            const int err = errno;
            throwIo("cannot set permissions of " + tmpName, err);
        }

        writeAll(tmp.get(), encodeHeader(typeId), 0);

        std::vector<byte> value;
        for (const auto& [key, offset] : live) {
            readValue(offset, value);       // also verifies the checksum
            const std::vector<byte> entry = encodeEntry(false, key, value);
            writeAll(tmp.get(), entry, newSize);
            newOffsets.emplace(key, newSize);
            newSize += static_cast<off_t>(entry.size());
        }

        // the data must be on disk before the rename makes it the real file
        if (::fsync(tmp.get()) == -1) {
            const int err = errno;
            throwIo("fsync failed", err);
        }
        if (::rename(tmpName.c_str(), path.c_str()) == -1) {
            const int err = errno;
            throwIo("cannot replace " + path.string(), err);
        }
    } catch (...) {
        ::unlink(tmpName.c_str());          // the original is untouched
        throw;
    }

    // from here nothing can throw: the old descriptor (now an unlinked file) is closed by the move
    fd = std::move(tmp);
    fileSize = newSize;
    return newOffsets;
}

fileHandler::fileDescriptor::fileDescriptor(int fd_) : fd(fd_) {}

fileHandler::fileDescriptor::fileDescriptor(fileDescriptor&& fd_) noexcept : fd(fd_.fd) {
    fd_.fd = -1;
}

fileHandler::fileDescriptor& fileHandler::fileDescriptor::operator=(fileDescriptor&& fd_) noexcept {
    if (this == &fd_) return *this;
    if (fd != -1) ::close(fd);
    fd = fd_.fd;
    fd_.fd = -1;
    return *this;
}

fileHandler::fileDescriptor::~fileDescriptor() {
    if (fd != -1) ::close(fd);
}

} // namespace fdb
