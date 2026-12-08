#pragma once

#include "fdb/detail/errors.hpp"
#include <string>
#include <vector>
#include <fdb/detail/database.hpp>
#include <fdb/detail/serializer.hpp>

namespace fdb {

template <typename valueType> requires serializable<valueType>
class storage {
public:
    static storage create(const std::string& name) {
        return storage(database::create(name, serializer<valueType>::typeId));
    }
    static storage open(const std::string& name) {
        return storage(database::open(name, serializer<valueType>::typeId));
    }

    // Creates a new entry (or a newer version of an existing key).
    void write(const std::string& key, const valueType& value) {
        std::vector<byte> bytes;
        serializer<valueType>::serialize(value, bytes);
        db.write(key, bytes);
    }

    // Returns false if the key does not exist (`out` is left untouched).
    [[nodiscard]] bool read(const std::string& key, valueType& out) {
        std::vector<byte> bytes;
        if (!db.read(key, bytes)) return false;
        out = serializer<valueType>::deserialize(bytes);
        return true;
    }

    // Returns false if the key does not exist.
    bool remove(const std::string& key) { return db.remove(key); }

    bool saveMap() {
    try { db.saveMap(); }
    catch(mapError err) {
        std::cout << "Could not save map:" << std::endl;
        std::cout << err.what() << std::endl;
        return false;
    }
    return true;
}

    // Drops outdated versions and deleted keys from the file (it only grows otherwise).
    // The stored data stays the same; only the file gets smaller.
    void shrink() { db.shrink(); }

    bool        contains(const std::string& key) const { return db.contains(key); }
    std::size_t size() const noexcept { return db.size(); }

private:
    explicit storage(database db) : db(std::move(db)) {}
    database db;
};
// template <typename valueType> requires serializable<valueType>
// inline bool storage<valueType>::saveMap() {
//     try { db.saveMap(); }
//     catch(mapError err) {
//         std::cout << "Could not save map:" << std::endl;
//         std::cout << err.what() << std::endl;
//         return false;
//     }
//     return true;
// }

} // namespace fdb
