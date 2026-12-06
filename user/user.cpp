#include <span>
#include <string>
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
    return 0;
}
