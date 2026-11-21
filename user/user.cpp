#include <cassert>
#include <filesystem>
#include <iostream>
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
    std::filesystem::remove("test.fdb");
    std::filesystem::remove("words.fdb");

    {
        auto users = fdb::storage<myclass>::create("test");
        users.write("alice", myclass(1, "Alice"));
        users.write("bob",   myclass(2, "Bob"));
        users.write("alice", myclass(3, "Alice v2"));   // newer version wins
        assert(users.remove("bob"));
        assert(!users.remove("bob"));

        myclass u;
        assert(users.read("alice", u) && u.id == 3 && u.name == "Alice v2");
        assert(!users.read("bob", u));
    }
    {
        auto users = fdb::storage<myclass>::open("test");   // index rebuilt from the file
        assert(users.size() == 1);
        myclass u;
        assert(users.read("alice", u) && u.name == "Alice v2");
        assert(!users.contains("bob"));
    }
    {
        auto words = fdb::storage<std::string>::create("words");
        words.write("hello", "world");
        std::string s;
        assert(words.read("hello", s) && s == "world");
        try { words.write("", "x"); assert(false); }
        catch (const fdb::sizeLimitError& e) { std::cout << "expected: " << e.what() << '\n'; }
        try { auto bad = fdb::storage<std::int32_t>::open("words"); assert(false); }
        catch (const fdb::formatError& e) { std::cout << "expected: " << e.what() << '\n'; }
    }
    std::cout << "ok\n";
    return 0;
}
