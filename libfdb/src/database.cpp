#include <fdb/detail/database.hpp>

namespace fdb {

std::filesystem::path database::pathFor(const std::string& name) {
    return name + ".fdb";
}

database database::create(const std::string& name, valueTypeId type) {
    return database(fileHandler::create(pathFor(name), type));
}

database database::open(const std::string& name, valueTypeId type) {
    database db(fileHandler::open(pathFor(name), type));
    db.rebuildIndex();
    return db;
}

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

} // namespace fdb
