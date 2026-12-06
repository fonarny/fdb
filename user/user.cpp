#include <span>
#include <string>
#include <unistd.h>
#include <vector>
#include <fdb/storage.hpp>

// A user type: serialize() is a const member, deserialize() is static.
class myclass {
public:
    myclass() = default;
    myclass(std::int32_t id, std::string name) : id(id), name(std::move(name)) {}

    void serialize(std::vector<fdb::byte>& out) const {
        fdb::writeU32(out, static_cast<std::uint32_t>(id));
        out.insert(out.end(), name.begin(), name.end());
    }
    static myclass deserialize(std::span<const fdb::byte> in) {
        return myclass(static_cast<std::int32_t>(fdb::readU32(in.data())),
                       std::string(reinterpret_cast<const char*>(in.data()) + 4, in.size() - 4));
    }

    std::int32_t id = 0;
    std::string  name;
};

int main() {
    // TODO: demonstration of the library's capabilities

    std::string name("container");
    unlink(std::string(name + ".fdb").c_str());
    unlink(std::string(name + ".fdbm").c_str());

    fdb::storage<std::string> container = fdb::storage<std::string>::create("container");
//    fdb::storage<myclass> container = fdb::storage<myclass>::create("container");

    container.write("007", "John Smith2");
//    container.write("1234567890", myclass(007, "John Smith"));

    container.saveMap();

    return 0;
}
