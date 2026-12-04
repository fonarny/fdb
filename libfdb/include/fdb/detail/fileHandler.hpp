#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <sys/types.h>
#include <vector>
#include <fdb/detail/format.hpp>

#include<fcntl.h>

namespace fdb {

// Owns the file and its on-disk format (header, entry layout, checksums).
// It knows nothing about the index: it appends entries, reads them back by
// offset and walks the file. What an entry *means* is the database's business.
class fileHandler {
public:
    // What scan() reports for each valid entry. The value is not needed
    // to rebuild the index, so it is not delivered.
    struct fileDescriptor {
        
        fileDescriptor(int fd_);

        fileDescriptor(const fileDescriptor&) = delete;
        fileDescriptor& operator=(const fileDescriptor&) = delete;

        fileDescriptor(fileDescriptor&& fd_);
        fileDescriptor& operator=(fileDescriptor&& fd_);

        ~fileDescriptor();

        int get();

        private:
            int fd;
    };

    struct entryInfo {
//        std::uint64_t offset;     // offset of the entry's first byte
        off_t offset;
        bool          tombstone;
        std::string   key;
    };
    using scanCallback = std::function<void(entryInfo&&)>;

    static fileHandler create(const std::filesystem::path& path, valueTypeId type);
    static fileHandler open  (const std::filesystem::path& path, valueTypeId expectedType);

    // Walks all entries after the header, validates them, calls the callback.
    // An incomplete entry at the very end (torn write) is truncated away.
    // Any other invalid entry throws corruptionError.
    void scan(const scanCallback& onEntry);

    // Appends a regular entry at the end of the file and returns its offset.
    // Throws sizeLimitError if the key is empty/too long or the value is too long.
    off_t appendEntry(const std::string& key, std::span<const byte> value);

    // Appends an entry with the tombstone byte raised (key only, no value).
    void appendTombstone(const std::string& key);

    // Reads the entry at `offset`, verifies its checksum and puts its value into `out`
    // (previous contents of `out` are replaced).
    void readValue(off_t offset, std::vector<byte>& out);

    // Offset where the next entry will be written (= current file size).
    off_t size() const noexcept { return fileSize; }

//    ~fileHandler();

private:
    fileHandler(std::filesystem::path path, fileDescriptor&& fd_)
        : path(std::move(path)), fd(std::move(fd_)) {}

    void handleReadErrors(ssize_t amountRead);

    void          writeHeader(valueTypeId type);
    header        readHeader();
    void          readExact(off_t offset, byte* dst, std::size_t n);
    off_t writeEntry(bool tombstone, const std::string& key, std::span<const byte> value);
    void          truncateTo(off_t newSize);

    std::filesystem::path path;
    fileDescriptor           fd;
    off_t         fileSize = 0;   // also the offset of the next append
};

} // namespace fdb
