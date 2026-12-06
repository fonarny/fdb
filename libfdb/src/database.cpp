#include "fdb/detail/bytes.hpp"
#include "fdb/detail/format.hpp"
#include <fdb/detail/database.hpp>
#include <vector>
#include <algorithm>
#include <iostream>

namespace fdb {

std::filesystem::path database::pathFor(const std::string& name) {
    return name + ".fdb";
}

database database::create(const std::string& name, valueTypeId type) {
    std::cout << "database::create" << std::endl;
    return database(fileHandler::create(pathFor(name), type));
}

database database::open(const std::string& name, valueTypeId type) {
    database db(fileHandler::open(pathFor(name), type));
    db.rebuildIndex();
    return db;
}

//void database::createMap() { file.createMap(); }

void database::rebuildIndex() {
    file.scan([this](fileHandler::entryInfo&& e) {
        if (e.tombstone)
            index.erase(e.key);
        else
            index.insert_or_assign(std::move(e.key), e.offset);  // later entry wins
    });
}

void database::write(const std::string& key, std::span<const byte> value) {
    const off_t offset = file.appendEntry(key, value);  // throws before the index is touched
    index.insert_or_assign(key, offset);
}

bool database::read(const std::string& key, std::vector<byte>& out) {
    const auto it = index.find(key);
    if (it == index.end()) return false;
    file.readValue(it->second, out);
    return true;
}

bool database::remove(const std::string& key) {
    const auto it = index.find(key);
    if (it == index.end()) return false;
    file.appendTombstone(key);  // the old offset is not needed: we only append
    index.erase(it);
    return true;
}

void database::shrink() {
    // compact() throws before touching anything, so the index is replaced only on success
    index = file.compact(index);
}
void database::saveMap() {
    std::vector<byte> map;
    map.reserve(index.size() * kMapEntrySize);
    std::for_each(index.cbegin(), index.cend(), [&map](const std::pair<std::string, std::uint64_t>& entry) {
        int i = 0;
        for(char c : entry.first) { map.push_back(c); i++; }
        while (i < kMaxKeySize) { map.push_back('\0'); i++; }
        writeU64(map, entry.second);
    });
    file.createMap(map);
}

database::~database() {
//    if (!finalInstance) { return; }
    std::cout << "database destructor" << std::endl;
    // std::vector<byte> map;
    // map.reserve(index.size() * kMapEntrySize);
    // std::for_each(index.cbegin(), index.cend(), [&map](const std::pair<std::string, std::uint64_t>& entry) {
    //     int i = 0;
    //     for(char c : entry.first) { map.push_back(c); i++; }
    //     while (i < kMaxKeySize) { map.push_back('\0'); i++; }
    //     writeU64(map, entry.second);
    // });
    // file.createMap(map);
}
database::database(database &&db_) : file(std::move(db_.file)) {
    finalInstance = true;
    std::cout << "database::database move" << std::endl;
}

} // namespace fdb
