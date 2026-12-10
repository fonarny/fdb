#include "fdb/detail/errors.hpp"
#include "fdb/detail/format.hpp"
#include "fdb/detail/serializer.hpp">
#include <sys/types.h>
#include <iterator>
#include <string>
#include <unordered_map>
#include <fdb/detail/database.hpp>
#include <vector>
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
    if (!db.readMap()) { std::cout << "REBUILDING INDEX" << std::endl; db.rebuildIndex(); }
    else { 
        std::cout << "MAP READ SUCCESSFULLY" << std::endl;
    }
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

    // if (index.empty()) { std::cout << "EMPTY INDEX" << std::endl; }
    // for(std::unordered_map<std::string, off_t>::iterator i = index.begin(); i != index.end(); i++) {
    //     std::cout << i->first << " : " << i->second << std::endl;
    // }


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
    int totalRead = 0;
    std::unordered_map<std::string, off_t>::iterator cursor = index.begin();
    file.createMap([&](std::vector<byte>& chunk, const int numEntriesPerChunk) {
        if(index.empty()) { return 0; }

//        auto lborder = std::next(index.cbegin(), cursor);
        
        int numEntriesToGet;
        if (index.size() < totalRead + numEntriesPerChunk) { numEntriesToGet = index.size() - totalRead; }
        else { numEntriesToGet = numEntriesPerChunk; }
        
        auto rborder = std::next(cursor, numEntriesToGet);

        serializer<std::unordered_map<std::string, off_t>>::serializePartially(index, chunk, cursor, rborder);
        totalRead += numEntriesToGet;
        cursor = rborder;
        return numEntriesToGet;
    });
}
bool database::readMap() { 
    try { file.readMap([this](const std::span<byte>& chunk) {

//        std::cout << "LAMBDA" << std::endl;

        int cursor = 0;
        size_t bytesParsed;
        do {

            std::span<byte> actualChunk(chunk.data() + cursor, chunk.size() - cursor);

            std::pair<std::string, off_t> entry;
            bytesParsed = serializer<std::unordered_map<std::string, off_t>>::deserializePartially(actualChunk, entry);
            if (bytesParsed != 0) {
                index.insert(entry);
                cursor += bytesParsed;
            }
        } while(bytesParsed != 0);

        return cursor;

    }); }
    catch (mapError err) { std::cout << "Could not read map: " << err.what() << std::endl; index.clear(); return false; }
    return true;
}

//database::~database() {
//    if (!finalInstance) { return; }
//    std::cout << "database destructor" << std::endl;
    // std::vector<byte> map;
    // map.reserve(index.size() * kMapEntrySize);
    // std::for_each(index.cbegin(), index.cend(), [&map](const std::pair<std::string, std::uint64_t>& entry) {
    //     int i = 0;
    //     for(char c : entry.first) { map.push_back(c); i++; }
    //     while (i < kMaxKeySize) { map.push_back('\0'); i++; }
    //     writeU64(map, entry.second);
    // });
    // file.createMap(map);
//}
// database::database(database &&db_) : file(std::move(db_.file)) {
//     finalInstance = true;
//     std::cout << "database::database move" << std::endl;
// }

} // namespace fdb
