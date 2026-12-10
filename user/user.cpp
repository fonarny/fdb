#include <bits/types/struct_timeval.h>
#include <span>
#include <string>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <fdb/storage.hpp>

#include <sys/types.h>
#include <utime.h>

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

#define WRITE
// #define MESSЖ
#define READ
int main() {
    // TODO: demonstration of the library's capabilities
    std::string name("creators");
#ifdef WRITE
    {
        unlink(std::string(name + ".fdb").c_str());
        unlink(std::string(name + ".fdbm").c_str());

        fdb::storage<std::string> container = fdb::storage<std::string>::create(name); // name = "creators"
//        fdb::storage<int> container = fdb::storage<int>::open("container");

        std::cout << "CREATED" << std::endl;

        // container.write("C++", "Бьярн страуструп");
        // std::string s;
        // container.read("C++", s);
        // std::cout << s << std::endl;

        container.write("C++", "Bjarne Stroustrup");
        container.write("C", "Dennis Ritchie");
        container.write("Rust", "Graydon Hoare");

        container.remove("C");
        container.write("C++", "abc");

        // container.write("Roman", "Mint");
        // container.write("Vera", "Windows");
        // container.write("Vladimir", "Mint");
        // container.remove("Roman");
        // container.write("Roman", "Arch");

        container.saveMap();

//        container.write("Chicka", "Meow");
    }
#endif

#ifdef MESS
    {
        std::string fileName = name + ".fdb";

        struct ::stat st{};
        std::cout << ::stat(fileName.c_str(), &st) << std::endl;
        std::cout << "BEFORE CHANGE:" << std::endl;
        std::cout << "mtime = " << st.st_mtime << " ctime = " << st.st_ctime << std::endl;

//        ::sleep(5);

        struct ::utimbuf tv;
        tv.modtime = 0;
        std::cout << ::utime(fileName.c_str(), &tv) << std::endl;

        std::cout << ::stat(fileName.c_str(), &st) << std::endl;

        std::cout << "After CHANGE:" << std::endl;
        std::cout << "mtime = " << st.st_mtime << " ctime = " << st.st_ctime << std::endl;
    }
#endif

#ifdef READ
    {
        fdb::storage<std::string> container = fdb::storage<std::string>::open(name);

        std::string value;
        if (!container.read("Rust", value)) { std::cout << "cannot read" << std::endl; }         


        std::cout << "Rust was created by " << value << std::endl;
    }
#endif
    return 0;
}
