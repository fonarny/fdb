#ifndef MAP
#define MAP

#include <filesystem>
#include <sys/stat.h>

#include "format.hpp"

namespace fdb {
void readExactFromMap(int fd, off_t offset, byte* dst, std::size_t n);

std::array<byte, kMapHeaderSize> encodeMapHeader(int fd, unsigned char formatVersion, const std::filesystem::path& path, const std::uint64_t& numEntries);

void validateMap(const mapHeader &h, int version, const struct stat& st, int fd);

mapHeader readMapHeader(int mapFd, const struct ::stat& st);

}


#endif