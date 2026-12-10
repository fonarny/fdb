#pragma once

#include <cstddef>
#include <ctime>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>
#include <fdb/detail/format.hpp>

namespace fdb {

// Owns the file and its on-disk format (header, entry layout, checksums).
// It knows nothing about the index: it appends entries, reads them back by
// offset and walks the file. What an entry *means* is the database's business.
class fileHandler {
public:
    // RAII wrapper over a POSIX file descriptor (move-only, closes in the destructor).
    struct fileDescriptor {
        fileDescriptor(int fd_);

        fileDescriptor(const fileDescriptor&) = delete;
        fileDescriptor& operator=(const fileDescriptor&) = delete;

        fileDescriptor(fileDescriptor&& fd_) noexcept;
        fileDescriptor& operator=(fileDescriptor&& fd_) noexcept;

        ~fileDescriptor();

        int get() const { return fd; }

    private:
        int fd;
    };

    // What scan() reports for each valid entry. The value is not needed
    // to rebuild the index, so it is not delivered.
    struct entryInfo {
        off_t       offset;     // offset of the entry's first byte
        bool        tombstone;
        std::string key;
    };

    using scanCallback = std::function<void(entryInfo&&)>;
    using getMapChunkCallback = std::function<int(std::vector<byte>& chunk, const int numEntriesPerChunk)>;
    using mapParsingCallback = std::function<size_t(const std::span<byte>& chunk)>;

    static fileHandler create(const std::filesystem::path& path, valueTypeId type);
    static fileHandler open  (const std::filesystem::path& path, valueTypeId expectedType);

    void createMap(const getMapChunkCallback& getChunk);

    // Walks all entries after the header, validates them, calls the callback.
    // An incomplete entry at the very end (torn write) is truncated away.
    // Any other invalid entry throws corruptionError.
    void scan(const scanCallback& onEntry);

    void readMap(const mapParsingCallback &parseMapChunk);

    // Appends a regular entry at the end of the file and returns its offset.
    // Throws sizeLimitError if the key is empty/too long or the value is too long.
    off_t appendEntry(const std::string& key, std::span<const byte> value);

    // Appends an entry with the tombstone byte raised (key only, no value).
    void appendTombstone(const std::string& key);

    // Reads the entry at `offset`, verifies its checksum and puts its value into `out`
    // (previous contents of `out` are replaced).
    void readValue(off_t offset, std::vector<byte>& out);

    // Rewrites the file so that it contains only the live entries `live` (key -> offset).
    // The new content goes to a temporary file (mkstemp) next to the original, which is
    // then renamed over it. Returns key -> new offset. If anything fails the original
    // file and this object stay exactly as they were.
    std::unordered_map<std::string, off_t> compact(const std::unordered_map<std::string, off_t>& live);

    // Offset where the next entry will be written (= current file size).
    off_t size() const noexcept { return fileSize; }

private:
    fileHandler(std::filesystem::path path, fileDescriptor&& fd_, valueTypeId type, off_t size)
        : path(std::move(path)), fd(std::move(fd_)), typeId(type), fileSize(size) { }

    header readHeader();
    void   readExact(off_t offset, byte* dst, std::size_t n);
    off_t  writeEntry(bool tombstone, const std::string& key, std::span<const byte> value);
    void   truncateTo(off_t newSize);

//    std::array<byte, kSha256Size> sha256();

    std::filesystem::path path;
    fileDescriptor        fd;
//    unsigned char         formatVersion;
    valueTypeId           typeId;
    off_t                 fileSize = 0;   // also the offset of the next append
};

} // namespace fdb
