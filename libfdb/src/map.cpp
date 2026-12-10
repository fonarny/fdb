#include <cstring>
#include <filesystem>
#include <iostream>

//#include "fdb/detail/fileHandler.hpp"
#include "fdb/detail/map.hpp"
#include "fdb/detail/bytes.hpp"
#include "fdb/detail/errors.hpp"
#include "fdb/detail/format.hpp"

#include <span>
// #include <stdlib.h>
#include <unistd.h>

namespace fdb {

void readExactFromMap(int fd, off_t offset, byte* dst, size_t n) {
    size_t done = 0;
    while (done < n) {
        const ssize_t r = ::pread(fd, dst + done, n - done, offset + static_cast<off_t>(done));
        if (r == -1) {
            const int err = errno;
            if (err == EINTR) continue;     // interrupted by a signal: just retry
            throw mapError("map read failed" + std::string(strerror(err)));
        }
        if (r == 0) throw mapError("map read failed: unexpected end of file");
        done += static_cast<std::size_t>(r);
    }
}

size_t readLessOrEqualFromMap(int fd, off_t offset, byte* dst, size_t n) {
    size_t done = 0;
    while (done < n) {
        const ssize_t r = ::pread(fd, dst + done, n - done, offset + static_cast<off_t>(done));
        if (r == -1) {
            const int err = errno;
            if (err == EINTR) continue;     // interrupted by a signal: just retry
            throw mapError("map read failed" + std::string(strerror(err)));
        }
        if (r == 0) break;
        done += static_cast<std::size_t>(r);
    }
    return done;
}


std::array<byte, kMapHeaderSize> encodeMapHeader(int fd, unsigned char formatVersion, const std::filesystem::path& path) {

    struct ::stat st{};
    if (::fstat(fd, &st) == -1) {
        const int err = errno;
        throw mapError("cannot stat " + path.string() + std::string(strerror(err)));
    }
    if (!S_ISREG(st.st_mode))
        throw mapError("not a regular file: " + path.string());


    std::vector<byte> h;
//    h.reserve(kMapHeaderSize);
//    std::copy(kMapMagic.begin(), kMapMagic.end(), h.begin());
    h.insert(h.end(), kMapMagic.cbegin(), kMapMagic.end());
    h.push_back(formatVersion);
    writeU64(h, static_cast<std::uint64_t>(st.st_size));
    writeU64(h, static_cast<std::uint64_t>(st.st_dev));
    writeU64(h, static_cast<std::uint64_t>(st.st_ino));
    writeU64(h, static_cast<std::uint64_t>(st.st_mtime));
    writeU64(h, static_cast<std::uint64_t>(st.st_ctime));
    write256(h, sha256(fd).data());
//    writeU64(h, numEntries);
    writeU32(h, crc32(h));

    std::array<byte, kMapHeaderSize> result;
//    std::copy(h.begin(), h.end(), result.begin());
    memcpy(result.data(), h.data(), h.size());

    return result;
}
void validateMap(const mapHeader &h, int version, const struct ::stat& st, int fd) {

    if (memcmp(h.magic.data(), kMapMagic.data(), 4) != 0) { throw mapError("Bad magic. Wrong file"); }
    if (h.version != version) { throw mapError("Wrong format version"); }

    if (h.size != st.st_size) { throw mapError("Size does not match"); }
    if (h.device == st.st_dev) { 
        if (h.inode != st.st_ino) { throw mapError("Inodes do not match. Wrong file"); }
    }
    if (h.mtime != st.st_mtime || h.ctime != st.st_ctime) {
        if (h.mtime != st.st_mtime && h.ctime != st.st_ctime) { 
            std::cout << "both mtime and ctime mismatch:" << std::endl;
        }
        else if (h.mtime != st.st_mtime) { std::cout << "mtime mismatch: expected " << h.mtime << "; actual " << st.st_mtime << std::endl; }
        else if (h.ctime != st.st_ctime) { std::cout << "ctime mismatch: expected " << h.ctime << "; actual " << st.st_ctime << std::endl; }
        std::cout << "checking sha256..." << std::endl;

        // std::array<byte, kSha256Size> actual = sha256(fd);
        // std::array<byte, kSha256Size> expected = h.sha256;

        // std::cout << "expected:" << std::endl;

        // for(int i = 0; i < kSha256Size; i++) {
        //     std::cout << expected[i];
        // }

        // std::cout << std::endl << "actual:" << std::endl;

        // for(int i = 0; i < kSha256Size; i++) {
        //     std::cout << actual[i];
        // }
        
        if (memcmp(sha256(fd).data(), h.sha256.data(), kSha256Size) != 0) throw mapError("sha256 mismatch: File changed after saving map"); 

        std::cout << "sha256 validation succeed" << std::endl;
    }

}

mapHeader readMapHeader(int mapFd, const struct ::stat& st) {

    // struct ::stat st{};
    // if (!::fstat(mapFd, &st)) { throw mapError("Unable to stat map file:" + std::string(strerror(errno))); }

    if (st.st_size < kMapHeaderSize) { throw mapError("Map file is too small to contain a header"); }

    // std::array<byte, kMapHeaderSize - kCrcSize> buf;

    off_t crcOffset = kMapHeaderSize - kCrcSize;

    byte* crc = static_cast<byte*>(malloc(kCrcSize));
    readExactFromMap(mapFd, crcOffset, crc, kCrcSize);

    byte* buf = static_cast<byte*>(malloc(kMapHeaderSize - kCrcSize));
    readExactFromMap(mapFd, 0, buf, kMapHeaderSize - kCrcSize);

    // std::cout << "crc32: expected " << readU32(crc) << " actual " << crc32(std::span<byte>(buf, kMapHeaderSize - kCrcSize)) << std::endl;

    if (crc32(std::span<byte>(buf, kMapHeaderSize - kCrcSize)) != readU32(crc)) {
        free(crc);
        free(buf);
        throw mapError("Corrupted map file: bad header crc"); 
    }
    free(crc);

    mapHeader h;
    int cursor = 0;

    memcpy(h.magic.data(), buf, 4); cursor += 4;
    h.version = *(buf + cursor); cursor++;
    h.size = readU64(buf + cursor); cursor += kMetaSize;
    h.device = readU64(buf + cursor); cursor += kMetaSize;
    h.inode = readU64(buf + cursor); cursor += kMetaSize;
    h.mtime = readU64(buf + cursor); cursor += kMetaSize;
    h.ctime = readU64(buf + cursor); cursor += kMetaSize;
    memcpy(h.sha256.data(), buf + cursor, kSha256Size); cursor += kSha256Size;

    std::cout << "cursor = " << cursor << std::endl;

    free(buf);
//    h.numEntries = readU64(buf); buf += kNumEntriesSize;
//    h.crc32 = readU32(buf);

    return h;
}


}