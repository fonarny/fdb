#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <iostream>
#include <unordered_map>
#include <vector>
#include <fdb/detail/fileHandler.hpp>

namespace fdb {

// Owns the fileHandler and the index (key -> offset of its latest live entry).
// Works with already serialized values; knows nothing about their type.
class database {
public:
    static database create(const std::string& name, valueTypeId type);
    static database open  (const std::string& name, valueTypeId type);

//    void createMap();

    // Appends the entry; the index is updated only after the write succeeded.
    void write(const std::string& key, std::span<const byte> value);

    // Returns false if the key does not exist; otherwise fills `out` and returns true.
    [[nodiscard]] bool read(const std::string& key, std::vector<byte>& out);

    // Appends a tombstone and drops the key from the index.
    // Returns false (and writes nothing) if the key does not exist.
    bool remove(const std::string& key);

    // Rewrites the file without the outdated and deleted entries (see fileHandler::compact).
    // If it throws, the file and the index are unchanged.
    void shrink();

    void saveMap();

    bool readMap();

    bool        contains(const std::string& key) const { return index.contains(key); }
    std::size_t size() const noexcept { return index.size(); }

    // ~database();

    // database(database&& db);

private:
    explicit database(fileHandler file) : file(std::move(file)) { std::cout << "database::database regular" << std::endl; }

    static std::filesystem::path pathFor(const std::string& name);
    void rebuildIndex();

    fileHandler file;
    std::unordered_map<std::string, off_t> index;  // key -> entry offset
//    bool finalInstance = false;
};

} // namespace fdb
