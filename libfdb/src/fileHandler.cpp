//#include <cerrno>
#include <cerrno>
#include <cstring>
#include <string>
#include <algorithm>
#include <iostream>
#include <array>

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>
#include <errno.h>

#include "fdb/detail/fileHandler.hpp"
#include <fdb/detail/bytes.hpp>
#include <fdb/detail/errors.hpp>

namespace fs = std::filesystem;

namespace fdb {

namespace {

struct entryPrefix {
    byte        tombstone;
    size_t keySize;
    size_t valueSize;
    size_t total;   // whole entry, including prefix and crc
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

} // namespace

fileHandler fileHandler::create(const fs::path& path, valueTypeId type) {
    // if (fs::exists(path))
    //     throw ioError("file already exists: " + path.string());

    fileDescriptor fd(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 
        S_IRUSR | S_IWUSR | S_IRGRP)); // -rw-r-----

    if (fd.get() == -1) {
        switch (errno) {
            case EEXIST: {
                throw ioError(std::string(strerror(errno)) + ": " + path.string());
                break;
            }

            default: {
                throw ioError("Unknown file error while creating" + std::string(strerror(errno)));
                break;
            }
        }
    }

    // std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
    // if (!f) throw ioError("cannot create file: " + path.string());

    fileHandler h(std::move(const_cast<std::filesystem::path&>(path)), std::move(fd)); // SCARY
    h.writeHeader(type);
    return h;
}

fileHandler fileHandler::open(const fs::path& path, valueTypeId expectedType) {
    // if (!fs::is_regular_file(path))
    //     throw ioError("file not found: " + path.string());

    fileDescriptor fd(::open(path.c_str(),O_RDWR)); 


    // std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    if (fd.get() == -1) {
        switch (errno) {
            case EEXIST: {
                throw ioError(std::string(strerror(errno)) + ": " + path.string());
                break;
            }

            default: {
                throw ioError("Unknown file error while creating:" + std::string(strerror(errno)));
                break;
            }
        }
    }


//    fileHandler h(std::move(const_cast<std::filesystem::path&>(path)), std::move(fd)); // BAD DECISION? yea it is
    fileHandler h(path, std::move(fd));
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

void fileHandler::handleReadErrors(ssize_t amountRead) {

    if (amountRead == -1) { 
        switch (errno) {
            case EINTR: { return; }
            default: { throw ioError("Unknown writing error: " + std::string(strerror(errno))); }
        }
    } else if (amountRead == 0) {
        throw ioError("End of file reached");
    }

}
void fileHandler::writeHeader(valueTypeId type) {
  std::array<byte, kHeaderSize> h{};
  std::copy(kMagic.begin(), kMagic.end(), h.begin());
  h[4] = kFormatVersion;
  h[5] = static_cast<byte>(type);
  h[6] = 0; // flags, reserved

  //    file.seekp(0);
  //    file.flush();
  // file.write(reinterpret_cast<const char*>(h.data()), h.size());
  ssize_t written =
      pwrite(fd.get(), reinterpret_cast<const char *>(h.data()), h.size(), 0);
  //    if (!file) throw ioError("failed to write header");
  if (written == -1) {
    throw ioError("Error while writing header: " +
                  std::string(strerror(errno)));
  }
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

void fileHandler::readExact(off_t offset, byte* dst, size_t n) {
//    file.clear();
//    file.seekg(static_cast<std::streamoff>(offset));
//    file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));

    ssize_t amountRead = 0;
    size_t totalRead = 0;
    while (totalRead < n) {

        offset += amountRead;
        amountRead = pread(fd.get(), dst + totalRead, n - totalRead, offset);

        if (amountRead == -1) { 
            switch (errno) {
                case EINTR: { continue; }
                default: { throw ioError("Unknown reading error: " + std::string(strerror(errno))); }
            }
        } else if (amountRead == 0) {
            throw ioError("End of file reached"); // or maybe.. other way?
        }

        totalRead += amountRead;
    }
}

void fileHandler::scan(const scanCallback& onEntry) {
    off_t offset = kHeaderSize;
    std::vector<byte> buf;

    while (offset < fileSize) {
        const off_t remaining = fileSize - offset;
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

    if (offset < fileSize) {
        int truncated = ftruncate(fd.get(), offset);
        if (!truncated) { throw ioError("Unable to truncate file due to corrupted entry: " + std::string(strerror(errno))); }
    }
//        truncateTo(offset);  // drop the incomplete last entry so appends stay valid
}

off_t fileHandler::appendEntry(const std::string& key, std::span<const byte> value) {
    return writeEntry(false, key, value);
}

void fileHandler::appendTombstone(const std::string& key) {
    writeEntry(true, key, {});
}

off_t fileHandler::writeEntry(bool tombstone, const std::string& key,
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

    const off_t offset = fileSize;
//    file.clear();
//    file.seekp(static_cast<std::streamoff>(offset));
//    file.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
//    file.flush();
    size_t amountWritten = 0;
    size_t totalWritten = 0;

    while (totalWritten < buf.size()) {
        
        amountWritten = pwrite(fd.get(), buf.data() + totalWritten, buf.size() - totalWritten, offset + totalWritten);

        if (amountWritten == -1) {
            switch (errno) {
                case EINTR: { continue; }
                default: {
                    int truncated = ftruncate(fd.get(), offset);
                    if (!truncated) { throw ioError("Unable to truncate file due to corrupted entry: " + std::string(strerror(errno))); }
                    throw ioError("Unknown writing error: " + std::string(strerror(errno)));
                }
            }
        } else if (amountWritten == 0) {
            throw ioError("Unknown writing error: !!!REALLY UNKNOWN!!!");
        }
        totalWritten += amountWritten;
    }

//    if (!file) {
        // Don't leave half an entry behind: a later, shorter entry would not
        // overwrite it completely and the file would stop being scannable.
        // try { truncateTo(offset); } catch (const error&) {}
        // throw ioError("failed to write entry at offset " + std::to_string(offset));
//    }

    fileSize += buf.size();
    return offset;
}

void fileHandler::readValue(off_t offset, std::vector<byte>& out) {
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
//fileHandler::~fileHandler() {
//    close(fd.get());
//}

// void fileHandler::truncateTo(off_t newSize) {
//     file.close();
//     std::error_code ec;
//     fs::resize_file(path, newSize, ec);
//     if (ec) throw ioError("failed to truncate file: " + ec.message());

//     file.clear();
//     file.open(path, std::ios::in | std::ios::out | std::ios::binary);
//     if (!file) throw ioError("failed to reopen file after truncation");
//     fileSize = newSize;
// }

fileHandler::fileDescriptor::fileDescriptor(int fd_) : fd(fd_) {}

fileHandler::fileDescriptor& fileHandler::fileDescriptor::operator=(fileDescriptor &&fd_) {
    if (this == &fd_) { return *this; }
    if (fd != -1) { ::close(fd); std::cout << "SOMETHING WENT VERY VERY WRONG!" << std::endl; } // just for consistency, IT SHOULD NOT BE USED EVER
    fd = fd_.fd;
    fd_.fd = -1;
  return *this;
}
fileHandler::fileDescriptor::fileDescriptor(fileDescriptor &&fd_) : fd(fd_.fd) { fd_.fd = -1;}
fileHandler::fileDescriptor::~fileDescriptor() { close(fd); }
int fileHandler::fileDescriptor::get() { return fd; }
} // namespace fdb
