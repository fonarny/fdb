// Tests for libfdb: bytes helpers, serializers, fileHandler, database and storage.
//
// Every test works in its own temporary directory (see FdbTest), so tests are independent
// and never touch files in the working directory.

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fdb/detail/bytes.hpp>
#include <fdb/detail/database.hpp>
#include <fdb/detail/errors.hpp>
#include <fdb/detail/fileHandler.hpp>
#include <fdb/detail/serializer.hpp>
#include <fdb/storage.hpp>

namespace fs = std::filesystem;

// ======================================================================================
// Test types
// ======================================================================================

namespace {

using blob = std::vector<fdb::byte>;

// A user type with serialize()/deserialize() members.
struct user {
    std::int32_t id = 0;
    std::string  name;

    bool operator==(const user&) const = default;

    void serialize(std::vector<fdb::byte>& out) const {
        fdb::writeU32(out, static_cast<std::uint32_t>(id));
        out.insert(out.end(), name.begin(), name.end());
    }
    static user deserialize(std::span<const fdb::byte> in) {
        if (in.size() < 4) throw fdb::corruptionError("bad user payload", 0);
        return user{static_cast<std::int32_t>(fdb::readU32(in.data())),
                    std::string(reinterpret_cast<const char*>(in.data()) + 4, in.size() - 4)};
    }
};

// A type that cannot be modified: it gets a serializer specialization instead.
struct point {
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool operator==(const point&) const = default;
};

// A type without any serialization support.
struct plain {};

}  // namespace

namespace fdb {
template <> struct serializer<point> {
    static constexpr valueTypeId typeId = valueTypeId::user;
    static void serialize(const point& p, std::vector<byte>& out) {
        writeU32(out, static_cast<std::uint32_t>(p.x));
        writeU32(out, static_cast<std::uint32_t>(p.y));
    }
    static point deserialize(std::span<const byte> in) {
        if (in.size() != 8) throw corruptionError("bad point payload", 0);
        return point{static_cast<std::int32_t>(readU32(in.data())),
                     static_cast<std::int32_t>(readU32(in.data() + 4))};
    }
};
}  // namespace fdb

static_assert(fdb::serializable<std::string>);
static_assert(fdb::serializable<std::vector<fdb::byte>>);
static_assert(fdb::serializable<std::int32_t>);
static_assert(fdb::serializable<std::int64_t>);
static_assert(fdb::serializable<double>);
static_assert(fdb::serializable<user>);
static_assert(fdb::serializable<point>);
static_assert(!fdb::serializable<plain>, "a type without serialize()/deserialize() must be rejected");

// ======================================================================================
// Fixture and helpers
// ======================================================================================

namespace {

// Fails unless the statement throws fdb::ioError carrying the given errno value.
#define EXPECT_IO_ERRNO(stmt, expectedErrno)                                              \
    do {                                                                                  \
        try {                                                                             \
            stmt;                                                                         \
            ADD_FAILURE() << "expected fdb::ioError, nothing was thrown";                 \
        } catch (const fdb::ioError& e_) {                                                \
            EXPECT_EQ(e_.errnoCode(), (expectedErrno));                                   \
        } catch (...) {                                                                   \
            ADD_FAILURE() << "expected fdb::ioError, another exception was thrown";       \
        }                                                                                 \
    } while (0)

blob B(std::string_view s) { return blob(s.begin(), s.end()); }
std::string S(const blob& b) { return std::string(b.begin(), b.end()); }

blob slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return blob(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void spit(const fs::path& p, const blob& data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

void appendRaw(const fs::path& p, const blob& data) {
    std::ofstream out(p, std::ios::binary | std::ios::app);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

// Overwrites one byte of the file (simulates bit rot).
void setByte(const fs::path& p, off_t offset, fdb::byte value) {
    std::fstream f(p, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(offset);
    f.put(static_cast<char>(value));
}

off_t fsize(const fs::path& p) { return static_cast<off_t>(fs::file_size(p)); }

// Size of an entry on disk: prefix + key + value + crc.
off_t entrySize(std::size_t keyLen, std::size_t valueLen) {
    return static_cast<off_t>(fdb::kEntryPrefixSize + keyLen + valueLen + fdb::kCrcSize);
}

// Builds a complete, correctly checksummed entry by hand, so that tests can put
// logically invalid (but physically intact) entries into a file.
blob makeEntry(fdb::byte tombstone, const std::string& key, const blob& value) {
    blob e;
    e.push_back(tombstone);
    e.push_back(static_cast<fdb::byte>(key.size()));
    fdb::writeU16(e, static_cast<std::uint16_t>(value.size()));
    e.insert(e.end(), key.begin(), key.end());
    e.insert(e.end(), value.begin(), value.end());
    fdb::writeU32(e, fdb::crc32(e));
    return e;
}

std::vector<fdb::fileHandler::entryInfo> collect(fdb::fileHandler& h) {
    std::vector<fdb::fileHandler::entryInfo> out;
    h.scan([&](fdb::fileHandler::entryInfo&& e) { out.push_back(std::move(e)); });
    return out;
}

std::optional<std::string> get(fdb::database& db, const std::string& key) {
    blob out;
    if (!db.read(key, out)) return std::nullopt;
    return S(out);
}

template <class Storage>
std::optional<std::string> getStr(Storage& s, const std::string& key) {
    std::string out;
    if (!s.read(key, out)) return std::nullopt;
    return out;
}

class FdbTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<int> counter{0};
        dir = fs::temp_directory_path() /
              ("fdb_tests_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override {
        std::error_code ec;
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::add, ec);  // in case a test locked it
        fs::remove_all(dir, ec);
    }

    // name for database::create/open/storage::create/open (".fdb" is appended by the library)
    std::string name(const std::string& n = "db") const { return (dir / n).string(); }
    // actual path of the file
    fs::path file(const std::string& n = "db") const { return dir / (n + ".fdb"); }

    // everything in the test directory except the given file names
    std::vector<std::string> otherFiles(const std::string& except = "db.fdb") const {
        std::vector<std::string> out;
        for (const auto& e : fs::directory_iterator(dir))
            if (e.path().filename() != except) out.push_back(e.path().filename().string());
        return out;
    }

    fs::path dir;
};

}  // namespace

// ======================================================================================
// bytes.hpp
// ======================================================================================

TEST(Bytes, Crc32KnownVectors) {
    EXPECT_EQ(fdb::crc32(B("123456789")), 0xCBF43926u);  // the standard CRC-32 check value
    EXPECT_EQ(fdb::crc32({}), 0u);
}

TEST(Bytes, Crc32DetectsSingleBitChange) {
    blob a = B("hello world");
    blob b = a;
    b[3] ^= 0x01;
    EXPECT_NE(fdb::crc32(a), fdb::crc32(b));
}

TEST(Bytes, LittleEndianRoundTrip) {
    blob out;
    fdb::writeU16(out, 0x1234);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0], 0x34);  // least significant byte first
    EXPECT_EQ(out[1], 0x12);
    EXPECT_EQ(fdb::readU16(out.data()), 0x1234);

    out.clear();
    fdb::writeU32(out, 0xDEADBEEFu);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[0], 0xEF);
    EXPECT_EQ(fdb::readU32(out.data()), 0xDEADBEEFu);

    out.clear();
    fdb::writeU64(out, 0x0123456789ABCDEFull);
    ASSERT_EQ(out.size(), 8u);
    EXPECT_EQ(out[0], 0xEF);
    EXPECT_EQ(fdb::readU64(out.data()), 0x0123456789ABCDEFull);
}

TEST(Bytes, ExtremeValuesRoundTrip) {
    blob out;
    fdb::writeU16(out, 0xFFFF);
    fdb::writeU32(out, 0xFFFFFFFFu);
    fdb::writeU64(out, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(fdb::readU16(out.data()), 0xFFFF);
    EXPECT_EQ(fdb::readU32(out.data() + 2), 0xFFFFFFFFu);
    EXPECT_EQ(fdb::readU64(out.data() + 6), std::numeric_limits<std::uint64_t>::max());
}

// ======================================================================================
// serializer.hpp
// ======================================================================================

TEST(Serializer, TypeIds) {
    EXPECT_EQ(fdb::serializer<std::vector<fdb::byte>>::typeId, fdb::valueTypeId::bytes);
    EXPECT_EQ(fdb::serializer<std::string>::typeId, fdb::valueTypeId::string);
    EXPECT_EQ(fdb::serializer<std::int32_t>::typeId, fdb::valueTypeId::int32);
    EXPECT_EQ(fdb::serializer<std::int64_t>::typeId, fdb::valueTypeId::int64);
    EXPECT_EQ(fdb::serializer<double>::typeId, fdb::valueTypeId::float64);
    EXPECT_EQ(fdb::serializer<user>::typeId, fdb::valueTypeId::user);
    EXPECT_EQ(fdb::serializer<point>::typeId, fdb::valueTypeId::user);
}

TEST(Serializer, StringRoundTrip) {
    for (const std::string& s : {std::string(), std::string("hello"), std::string("with\0zero", 9),
                                 std::string("привет, мир")}) {
        blob out;
        fdb::serializer<std::string>::serialize(s, out);
        EXPECT_EQ(out.size(), s.size());
        EXPECT_EQ(fdb::serializer<std::string>::deserialize(out), s);
    }
}

TEST(Serializer, BytesRoundTrip) {
    const blob original{0, 1, 2, 254, 255, 0};
    blob out;
    fdb::serializer<blob>::serialize(original, out);
    EXPECT_EQ(out, original);
    EXPECT_EQ(fdb::serializer<blob>::deserialize(out), original);
    EXPECT_TRUE(fdb::serializer<blob>::deserialize({}).empty());
}

TEST(Serializer, SerializeAppendsToOutput) {
    blob out = B("ab");
    fdb::serializer<std::string>::serialize("cd", out);
    EXPECT_EQ(S(out), "abcd");  // existing content is kept
}

TEST(Serializer, Int32RoundTrip) {
    for (std::int32_t v : {0, 1, -1, 42, std::numeric_limits<std::int32_t>::min(),
                           std::numeric_limits<std::int32_t>::max()}) {
        blob out;
        fdb::serializer<std::int32_t>::serialize(v, out);
        ASSERT_EQ(out.size(), 4u);
        EXPECT_EQ(fdb::serializer<std::int32_t>::deserialize(out), v);
    }
}

TEST(Serializer, Int64RoundTrip) {
    for (std::int64_t v : {std::int64_t{0}, std::int64_t{-1}, std::int64_t{1} << 40,
                           std::numeric_limits<std::int64_t>::min(),
                           std::numeric_limits<std::int64_t>::max()}) {
        blob out;
        fdb::serializer<std::int64_t>::serialize(v, out);
        ASSERT_EQ(out.size(), 8u);
        EXPECT_EQ(fdb::serializer<std::int64_t>::deserialize(out), v);
    }
}

TEST(Serializer, DoubleRoundTrip) {
    for (double v : {0.0, -0.0, 1.5, -3.14159, 1e-300, 1e300, std::numeric_limits<double>::infinity(),
                     -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::denorm_min()}) {
        blob out;
        fdb::serializer<double>::serialize(v, out);
        ASSERT_EQ(out.size(), 8u);
        const double back = fdb::serializer<double>::deserialize(out);
        EXPECT_EQ(std::memcmp(&back, &v, sizeof v), 0) << "bit pattern changed for " << v;
    }
    blob out;
    fdb::serializer<double>::serialize(std::numeric_limits<double>::quiet_NaN(), out);
    EXPECT_TRUE(std::isnan(fdb::serializer<double>::deserialize(out)));
}

TEST(Serializer, FixedSizeTypesRejectWrongPayloadSize) {
    EXPECT_THROW(fdb::serializer<std::int32_t>::deserialize(B("abc")), fdb::corruptionError);
    EXPECT_THROW(fdb::serializer<std::int32_t>::deserialize(B("abcde")), fdb::corruptionError);
    EXPECT_THROW(fdb::serializer<std::int32_t>::deserialize({}), fdb::corruptionError);
    EXPECT_THROW(fdb::serializer<std::int64_t>::deserialize(B("1234567")), fdb::corruptionError);
    EXPECT_THROW(fdb::serializer<double>::deserialize(B("123456789")), fdb::corruptionError);
}

TEST(Serializer, UserTypeThroughMemberFunctions) {
    const user u{7, "Alice"};
    blob out;
    fdb::serializer<user>::serialize(u, out);
    EXPECT_EQ(fdb::serializer<user>::deserialize(out), u);
}

TEST(Serializer, UserTypeThroughSpecialization) {
    const point p{-5, 12345};
    blob out;
    fdb::serializer<point>::serialize(p, out);
    EXPECT_EQ(out.size(), 8u);
    EXPECT_EQ(fdb::serializer<point>::deserialize(out), p);
}

// ======================================================================================
// errors.hpp
// ======================================================================================

TEST(Errors, AllErrorsAreStdExceptions) {
    EXPECT_THROW(throw fdb::ioError("x"), std::exception);
    EXPECT_THROW(throw fdb::formatError("x"), std::exception);
    EXPECT_THROW(throw fdb::sizeLimitError("x"), std::exception);
    EXPECT_THROW(throw fdb::corruptionError("x", 1), std::exception);
    EXPECT_THROW(throw fdb::ioError("x"), fdb::error);  // and share the library base
}

TEST(Errors, CorruptionErrorCarriesOffset) {
    const fdb::corruptionError e("broken", 42);
    EXPECT_EQ(e.offset(), 42u);
    EXPECT_NE(std::string(e.what()).find("42"), std::string::npos);
}

TEST(Errors, IoErrorCarriesErrno) {
    EXPECT_EQ(fdb::ioError("x", ENOENT).errnoCode(), ENOENT);
    EXPECT_EQ(fdb::ioError("x").errnoCode(), 0);
}

// ======================================================================================
// fileHandler
// ======================================================================================

TEST_F(FdbTest, FileHandlerCreateWritesHeader) {
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::string);
        EXPECT_EQ(h.size(), static_cast<off_t>(fdb::kHeaderSize));
    }
    const blob raw = slurp(file());
    ASSERT_EQ(raw.size(), fdb::kHeaderSize);
    EXPECT_EQ(S(blob(raw.begin(), raw.begin() + 4)), "FDB1");
    EXPECT_EQ(raw[4], fdb::kFormatVersion);
    EXPECT_EQ(raw[5], static_cast<fdb::byte>(fdb::valueTypeId::string));
    EXPECT_EQ(raw[6], 0);
}

TEST_F(FdbTest, FileHandlerCreateRefusesToOverwriteExistingFile) {
    spit(file(), B("precious data"));
    EXPECT_IO_ERRNO(fdb::fileHandler::create(file(), fdb::valueTypeId::bytes), EEXIST);
    EXPECT_EQ(S(slurp(file())), "precious data");  // untouched
}

TEST_F(FdbTest, FileHandlerCreateInMissingDirectoryFails) {
    EXPECT_IO_ERRNO(fdb::fileHandler::create(dir / "no_such_dir" / "db.fdb", fdb::valueTypeId::bytes), ENOENT);
}

TEST_F(FdbTest, FileHandlerOpenMissingFileFails) {
    EXPECT_IO_ERRNO(fdb::fileHandler::open(file(), fdb::valueTypeId::bytes), ENOENT);
}

TEST_F(FdbTest, FileHandlerOpenDirectoryFails) {
    EXPECT_THROW(fdb::fileHandler::open(dir, fdb::valueTypeId::bytes), fdb::ioError);
}

TEST_F(FdbTest, FileHandlerOpenRejectsEmptyAndTruncatedHeader) {
    spit(file(), {});
    EXPECT_THROW(fdb::fileHandler::open(file(), fdb::valueTypeId::bytes), fdb::formatError);
    spit(file(), B("FDB1\0"));
    EXPECT_THROW(fdb::fileHandler::open(file(), fdb::valueTypeId::bytes), fdb::formatError);
}

TEST_F(FdbTest, FileHandlerOpenRejectsBadMagic) {
    spit(file(), B("NOTFDB!!and some more bytes"));
    EXPECT_THROW(fdb::fileHandler::open(file(), fdb::valueTypeId::bytes), fdb::formatError);
}

TEST_F(FdbTest, FileHandlerOpenRejectsUnsupportedVersion) {
    { auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes); }
    setByte(file(), 4, 99);
    EXPECT_THROW(fdb::fileHandler::open(file(), fdb::valueTypeId::bytes), fdb::corruptionError);
}

TEST_F(FdbTest, FileHandlerOpenRejectsTypeMismatch) {
    { auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::int32); }
    EXPECT_THROW(fdb::fileHandler::open(file(), fdb::valueTypeId::string), fdb::formatError);
    EXPECT_NO_THROW(fdb::fileHandler::open(file(), fdb::valueTypeId::int32));
}

TEST_F(FdbTest, FileHandlerAppendAndReadValue) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    const off_t first = h.appendEntry("alpha", B("one"));
    const off_t second = h.appendEntry("beta", B("twotwo"));

    EXPECT_EQ(first, static_cast<off_t>(fdb::kHeaderSize));
    EXPECT_EQ(second, first + entrySize(5, 3));
    EXPECT_EQ(h.size(), second + entrySize(4, 6));
    EXPECT_EQ(fsize(file()), h.size());

    blob out;
    h.readValue(first, out);
    EXPECT_EQ(S(out), "one");
    h.readValue(second, out);
    EXPECT_EQ(S(out), "twotwo");
}

TEST_F(FdbTest, FileHandlerReadValueReplacesPreviousContent) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    const off_t big = h.appendEntry("a", B("a long long value"));
    const off_t small = h.appendEntry("b", B("x"));
    blob out;
    h.readValue(big, out);
    h.readValue(small, out);
    EXPECT_EQ(S(out), "x");
}

TEST_F(FdbTest, FileHandlerEmptyAndBinaryValues) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    const off_t empty = h.appendEntry("empty", {});
    const blob binary{0, 0, 255, 0, 10, 13, 0};
    const off_t bin = h.appendEntry("bin", binary);

    blob out{1, 2, 3};
    h.readValue(empty, out);
    EXPECT_TRUE(out.empty());
    h.readValue(bin, out);
    EXPECT_EQ(out, binary);
}

TEST_F(FdbTest, FileHandlerSizeLimits) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);

    // exactly at the limits: fine
    const std::string maxKey(fdb::kMaxKeySize, 'k');
    const blob maxValue(fdb::kMaxValueSize, 0xAB);
    off_t offset = 0;
    ASSERT_NO_THROW(offset = h.appendEntry(maxKey, maxValue));
    blob out;
    h.readValue(offset, out);
    EXPECT_EQ(out, maxValue);

    // one over the limits (or an empty key): rejected, and nothing is written
    const off_t before = h.size();
    EXPECT_THROW(h.appendEntry("", B("v")), fdb::sizeLimitError);
    EXPECT_THROW(h.appendEntry(std::string(fdb::kMaxKeySize + 1, 'k'), B("v")), fdb::sizeLimitError);
    EXPECT_THROW(h.appendEntry("k", blob(fdb::kMaxValueSize + 1)), fdb::sizeLimitError);
    EXPECT_THROW(h.appendTombstone(""), fdb::sizeLimitError);
    EXPECT_EQ(h.size(), before);
    EXPECT_EQ(fsize(file()), before);
}

TEST_F(FdbTest, FileHandlerReadValueRejectsBadOffsets) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    const off_t first = h.appendEntry("key", B("value"));
    blob out;
    EXPECT_THROW(h.readValue(0, out), fdb::corruptionError);                  // inside the header
    EXPECT_THROW(h.readValue(3, out), fdb::corruptionError);
    EXPECT_THROW(h.readValue(h.size(), out), fdb::corruptionError);           // right at the end
    EXPECT_THROW(h.readValue(h.size() + 100, out), fdb::corruptionError);     // far behind it
    EXPECT_THROW(h.readValue(first + 1, out), fdb::corruptionError);          // middle of an entry
}

TEST_F(FdbTest, FileHandlerReadValueRejectsTombstone) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    h.appendEntry("key", B("value"));
    const off_t tombstoneOffset = h.size();
    h.appendTombstone("key");
    blob out;
    EXPECT_THROW(h.readValue(tombstoneOffset, out), fdb::corruptionError);
}

TEST_F(FdbTest, FileHandlerReadValueDetectsBitRot) {
    off_t entry = 0;
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
        entry = h.appendEntry("key", B("value"));
    }
    setByte(file(), entry + static_cast<off_t>(fdb::kEntryPrefixSize) + 3 + 1, 'X');  // inside the value
    auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
    blob out;
    EXPECT_THROW(h.readValue(entry, out), fdb::corruptionError);
}

TEST_F(FdbTest, FileHandlerScanReportsEntriesInOrder) {
    off_t a = 0, b = 0, tomb = 0, c = 0;
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
        a = h.appendEntry("a", B("1"));
        b = h.appendEntry("b", B("2"));
        tomb = h.size();
        h.appendTombstone("a");
        c = h.appendEntry("a", B("3"));
    }
    auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
    const auto entries = collect(h);
    ASSERT_EQ(entries.size(), 4u);
    EXPECT_EQ(entries[0].offset, a);
    EXPECT_EQ(entries[0].key, "a");
    EXPECT_FALSE(entries[0].tombstone);
    EXPECT_EQ(entries[1].offset, b);
    EXPECT_EQ(entries[1].key, "b");
    EXPECT_EQ(entries[2].offset, tomb);
    EXPECT_EQ(entries[2].key, "a");
    EXPECT_TRUE(entries[2].tombstone);
    EXPECT_EQ(entries[3].offset, c);
    EXPECT_FALSE(entries[3].tombstone);
}

TEST_F(FdbTest, FileHandlerScanOfEmptyFileFindsNothing) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    EXPECT_TRUE(collect(h).empty());
}

TEST_F(FdbTest, FileHandlerScanTruncatesTornTailAndAppendsStayValid) {
    off_t second = 0;
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
        h.appendEntry("a", B("1"));
        second = h.appendEntry("b", B("22"));
    }
    fs::resize_file(file(), static_cast<std::uintmax_t>(fsize(file()) - 3));  // the last entry is cut

    {
        auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
        const auto entries = collect(h);
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries[0].key, "a");
        EXPECT_EQ(fsize(file()), second);   // the torn bytes are gone from the disk...
        EXPECT_EQ(h.size(), second);        // ...and the handler knows about it

        EXPECT_EQ(h.appendEntry("c", B("333")), second);  // no gap of zeros is left
    }
    auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
    const auto entries = collect(h);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].key, "a");
    EXPECT_EQ(entries[1].key, "c");
}

TEST_F(FdbTest, FileHandlerScanDropsTailShorterThanPrefix) {
    off_t end = 0;
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
        h.appendEntry("a", B("1"));
        end = h.size();
    }
    appendRaw(file(), B("\x00\x05"));  // 2 stray bytes: not even a full prefix
    auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
    EXPECT_EQ(collect(h).size(), 1u);
    EXPECT_EQ(fsize(file()), end);
}

TEST_F(FdbTest, FileHandlerScanThrowsOnCorruptionInTheMiddle) {
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
        h.appendEntry("a", B("1"));
        h.appendEntry("b", B("2"));
    }
    setByte(file(), static_cast<off_t>(fdb::kHeaderSize + fdb::kEntryPrefixSize), 'Z');  // key of entry #1
    auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
    try {
        collect(h);
        FAIL() << "corruption was not detected";
    } catch (const fdb::corruptionError& e) {
        EXPECT_EQ(e.offset(), fdb::kHeaderSize);
    }
}

TEST_F(FdbTest, FileHandlerScanThrowsOnLogicallyInvalidEntries) {
    struct testCase {
        const char* what;
        blob entry;
    };
    const testCase cases[] = {
        {"tombstone byte other than 0/1", makeEntry(2, "k", {})},
        {"empty key", makeEntry(0, "", B("v"))},
        {"tombstone with a value", makeEntry(1, "k", B("v"))},
    };
    for (const auto& c : cases) {
        { auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes); }
        appendRaw(file(), c.entry);
        auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);
        EXPECT_THROW(collect(h), fdb::corruptionError) << c.what;
        h = fdb::fileHandler::open(file(), fdb::valueTypeId::bytes);  // release the file before removing it
        fs::remove(file());
    }
}

TEST_F(FdbTest, FileHandlerCompactKeepsOnlyLiveEntries) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    h.appendEntry("a", B("old"));
    const off_t b = h.appendEntry("b", B("bee"));
    h.appendEntry("c", B("to be deleted"));
    h.appendTombstone("c");
    const off_t a2 = h.appendEntry("a", B("new"));
    const off_t sizeBefore = h.size();

    const auto fresh = h.compact({{"a", a2}, {"b", b}});

    ASSERT_EQ(fresh.size(), 2u);
    EXPECT_LT(h.size(), sizeBefore);
    EXPECT_EQ(fsize(file()), h.size());
    EXPECT_EQ(h.size(), static_cast<off_t>(fdb::kHeaderSize) + entrySize(1, 3) + entrySize(1, 3));
    // the relative order of the entries is preserved: b was written before a2
    EXPECT_LT(fresh.at("b"), fresh.at("a"));

    blob out;
    h.readValue(fresh.at("a"), out);
    EXPECT_EQ(S(out), "new");
    h.readValue(fresh.at("b"), out);
    EXPECT_EQ(S(out), "bee");
}

TEST_F(FdbTest, FileHandlerCompactedFileSurvivesReopenAndAppends) {
    {
        auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::string);
        h.appendEntry("x", B("junk"));
        const off_t x = h.appendEntry("x", B("kept"));
        const auto fresh = h.compact({{"x", x}});
        h.appendEntry("y", B("after"));  // the handler must be usable on the new file
        EXPECT_EQ(fresh.at("x"), static_cast<off_t>(fdb::kHeaderSize));
    }
    auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::string);  // header (incl. type) was kept
    const auto entries = collect(h);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].key, "x");
    EXPECT_EQ(entries[1].key, "y");
}

TEST_F(FdbTest, FileHandlerCompactOfNothingLeavesOnlyHeader) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    h.appendEntry("a", B("1"));
    h.appendTombstone("a");
    const auto fresh = h.compact({});
    EXPECT_TRUE(fresh.empty());
    EXPECT_EQ(h.size(), static_cast<off_t>(fdb::kHeaderSize));
    EXPECT_EQ(fsize(file()), static_cast<off_t>(fdb::kHeaderSize));
}

TEST_F(FdbTest, FileHandlerCompactKeepsPermissionsAndLeavesNoTempFiles) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    const off_t a = h.appendEntry("a", B("1"));
    const auto wanted = fs::perms::owner_read | fs::perms::owner_write | fs::perms::others_read;
    fs::permissions(file(), wanted, fs::perm_options::replace);

    h.compact({{"a", a}});

    EXPECT_EQ(fs::status(file()).permissions(), wanted);
    EXPECT_TRUE(otherFiles().empty());
}

TEST_F(FdbTest, FileHandlerCompactFailureLeavesEverythingIntact) {
    auto h = fdb::fileHandler::create(file(), fdb::valueTypeId::bytes);
    const off_t a = h.appendEntry("a", B("1"));
    const blob before = slurp(file());
    const off_t sizeBefore = h.size();

    // an offset that does not point at an entry
    EXPECT_THROW(h.compact({{"a", a}, {"ghost", 3}}), fdb::corruptionError);

    EXPECT_EQ(slurp(file()), before);
    EXPECT_EQ(h.size(), sizeBefore);
    EXPECT_TRUE(otherFiles().empty());  // the temporary file is cleaned up
    blob out;
    h.readValue(a, out);                // and the handler still works
    EXPECT_EQ(S(out), "1");
    EXPECT_NO_THROW(h.appendEntry("b", B("2")));
}

// ======================================================================================
// database
// ======================================================================================

TEST_F(FdbTest, DatabaseCreateMakesFdbFile) {
    std::cout << "test" << std::endl;
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    EXPECT_TRUE(fs::exists(file()));  // "<name>.fdb"
    EXPECT_EQ(db.size(), 0u);
}

TEST_F(FdbTest, DatabaseCreateTwiceFails) {
    { auto db = fdb::database::create(name(), fdb::valueTypeId::bytes); }
    EXPECT_IO_ERRNO(fdb::database::create(name(), fdb::valueTypeId::bytes), EEXIST);
}

TEST_F(FdbTest, DatabaseOpenMissingFails) {
    EXPECT_IO_ERRNO(fdb::database::open(name("nothing"), fdb::valueTypeId::bytes), ENOENT);
}

TEST_F(FdbTest, DatabaseOpenWithWrongTypeFails) {
    { auto db = fdb::database::create(name(), fdb::valueTypeId::string); }
    EXPECT_THROW(fdb::database::open(name(), fdb::valueTypeId::int64), fdb::formatError);
}

TEST_F(FdbTest, DatabaseWriteReadOverwriteRemove) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);

    db.write("alice", B("v1"));
    db.write("bob", B("b"));
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "alice"), "v1");

    db.write("alice", B("v2"));  // newer version wins, size does not grow
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "alice"), "v2");

    EXPECT_TRUE(db.remove("bob"));
    EXPECT_FALSE(db.contains("bob"));
    EXPECT_EQ(db.size(), 1u);
    EXPECT_EQ(get(db, "bob"), std::nullopt);
}

TEST_F(FdbTest, DatabaseReadOfMissingKeyLeavesOutputUntouched) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    blob out = B("untouched");
    EXPECT_FALSE(db.read("missing", out));
    EXPECT_EQ(S(out), "untouched");
}

TEST_F(FdbTest, DatabaseRemoveOfMissingKeyWritesNothing) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("1"));
    const off_t before = fsize(file());
    EXPECT_FALSE(db.remove("missing"));
    EXPECT_FALSE(db.remove("missing"));
    EXPECT_EQ(fsize(file()), before);
}

TEST_F(FdbTest, DatabaseRemoveTwiceSecondReturnsFalse) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("1"));
    EXPECT_TRUE(db.remove("a"));
    EXPECT_FALSE(db.remove("a"));
}

TEST_F(FdbTest, DatabaseKeyCanBeRewrittenAfterRemoval) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("1"));
    db.remove("a");
    db.write("a", B("2"));
    EXPECT_EQ(get(db, "a"), "2");
    EXPECT_EQ(db.size(), 1u);
}

TEST_F(FdbTest, DatabaseRejectsBadKeysAndValuesWithoutChangingState) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("good", B("1"));
    const off_t before = fsize(file());

    EXPECT_THROW(db.write("", B("x")), fdb::sizeLimitError);
    EXPECT_THROW(db.write(std::string(256, 'k'), B("x")), fdb::sizeLimitError);
    EXPECT_THROW(db.write("big", blob(fdb::kMaxValueSize + 1)), fdb::sizeLimitError);

    EXPECT_EQ(db.size(), 1u);
    EXPECT_FALSE(db.contains("big"));
    EXPECT_EQ(fsize(file()), before);
}

TEST_F(FdbTest, DatabaseEmptyValueIsAValue) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("empty", {});
    EXPECT_TRUE(db.contains("empty"));
    EXPECT_EQ(get(db, "empty"), std::string());
}

TEST_F(FdbTest, DatabaseKeysAreBinarySafe) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    const std::string keyWithZero("a\0b", 3);
    const std::string unicode = "ключ-キー";
    db.write(keyWithZero, B("zero"));
    db.write("a", B("plain"));
    db.write(unicode, B("uni"));
    EXPECT_EQ(db.size(), 3u);
    EXPECT_EQ(get(db, keyWithZero), "zero");
    EXPECT_EQ(get(db, "a"), "plain");
    EXPECT_EQ(get(db, unicode), "uni");
}

TEST_F(FdbTest, DatabaseKeysAreCaseSensitive) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("Key", B("1"));
    EXPECT_FALSE(db.contains("key"));
}

TEST_F(FdbTest, DatabaseReopenRebuildsIndex) {
    {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        db.write("alice", B("v1"));
        db.write("bob", B("b"));
        db.write("alice", B("v2"));
        db.write("carol", B("c"));
        db.remove("bob");
    }
    auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "alice"), "v2");  // the latest version wins
    EXPECT_EQ(get(db, "carol"), "c");
    EXPECT_FALSE(db.contains("bob"));   // the tombstone is respected
}

TEST_F(FdbTest, DatabaseWritesAfterReopenAreAppended) {
    { auto db = fdb::database::create(name(), fdb::valueTypeId::bytes); db.write("a", B("1")); }
    { auto db = fdb::database::open(name(), fdb::valueTypeId::bytes); db.write("b", B("2")); }
    auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "a"), "1");
    EXPECT_EQ(get(db, "b"), "2");
}

TEST_F(FdbTest, DatabaseIsMovable) {
    auto make = [&] {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        db.write("a", B("1"));
        return db;
    };
    auto db = make();
    auto moved = std::move(db);
    EXPECT_EQ(get(moved, "a"), "1");
    EXPECT_NO_THROW(moved.write("b", B("2")));
}

TEST_F(FdbTest, DatabaseOpenRecoversFromTornLastEntry) {
    {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        db.write("a", B("1"));
        db.write("b", B("2"));
    }
    fs::resize_file(file(), static_cast<std::uintmax_t>(fsize(file()) - 1));  // power loss during the last write
    {
        auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);
        EXPECT_EQ(get(db, "a"), "1");
        EXPECT_FALSE(db.contains("b"));
        db.write("b", B("3"));
    }
    auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);  // the file is still consistent
    EXPECT_EQ(get(db, "b"), "3");
    EXPECT_EQ(db.size(), 2u);
}

TEST_F(FdbTest, DatabaseOpenThrowsOnCorruptedEntry) {
    {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        db.write("a", B("1"));
        db.write("b", B("2"));
    }
    setByte(file(), static_cast<off_t>(fdb::kHeaderSize + fdb::kEntryPrefixSize + 1), 'X');  // value of "a"
    EXPECT_THROW(fdb::database::open(name(), fdb::valueTypeId::bytes), fdb::corruptionError);
}

TEST_F(FdbTest, DatabaseReadThrowsWhenValueRotsOnDisk) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("value"));
    db.write("b", B("other"));
    setByte(file(), static_cast<off_t>(fdb::kHeaderSize + fdb::kEntryPrefixSize + 1 + 2), 'X');  // inside "a"'s value
    blob out;
    EXPECT_THROW((void)db.read("a", out), fdb::corruptionError);
    EXPECT_EQ(get(db, "b"), "other");  // other entries are not affected
}

TEST_F(FdbTest, DatabaseManyEntries) {
    constexpr int n = 2000;
    {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        for (int i = 0; i < n; ++i) db.write("key" + std::to_string(i), B("value" + std::to_string(i)));
        for (int i = 0; i < n; i += 2) db.write("key" + std::to_string(i), B("new" + std::to_string(i)));
        for (int i = 0; i < n; i += 5) db.remove("key" + std::to_string(i));
    }
    auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);
    std::size_t expected = 0;
    for (int i = 0; i < n; ++i) {
        const std::string key = "key" + std::to_string(i);
        if (i % 5 == 0) {
            EXPECT_FALSE(db.contains(key));
            continue;
        }
        ++expected;
        EXPECT_EQ(get(db, key), (i % 2 == 0 ? "new" : "value") + std::to_string(i));
    }
    EXPECT_EQ(db.size(), expected);
}

// ---- shrink ----

TEST_F(FdbTest, DatabaseShrinkReclaimsSpaceAndKeepsData) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    for (int i = 0; i < 50; ++i) db.write("counter", B("version " + std::to_string(i)));
    db.write("stable", B("never changes"));
    db.write("doomed", B("short-lived"));
    db.remove("doomed");
    const off_t before = fsize(file());

    db.shrink();

    EXPECT_LT(fsize(file()), before);
    EXPECT_EQ(fsize(file()), static_cast<off_t>(fdb::kHeaderSize) + entrySize(7, 10) + entrySize(6, 13));
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "counter"), "version 49");
    EXPECT_EQ(get(db, "stable"), "never changes");
    EXPECT_FALSE(db.contains("doomed"));
    EXPECT_TRUE(otherFiles().empty());  // no temporary files left behind
}

TEST_F(FdbTest, DatabaseShrinkResultSurvivesReopen) {
    {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        db.write("a", B("old"));
        db.write("a", B("new"));
        db.write("b", B("bee"));
        db.remove("b");
        db.write("c", B("sea"));
        db.shrink();
    }
    auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "a"), "new");
    EXPECT_EQ(get(db, "c"), "sea");
    EXPECT_FALSE(db.contains("b"));  // a removed key must not come back
}

TEST_F(FdbTest, DatabaseWritesWorkAfterShrink) {
    {
        auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
        db.write("a", B("1"));
        db.write("a", B("2"));
        db.shrink();
        db.write("b", B("3"));
        db.write("a", B("4"));
        EXPECT_TRUE(db.remove("b"));
        db.write("c", B("5"));
    }
    auto db = fdb::database::open(name(), fdb::valueTypeId::bytes);
    EXPECT_EQ(db.size(), 2u);
    EXPECT_EQ(get(db, "a"), "4");
    EXPECT_EQ(get(db, "c"), "5");
}

TEST_F(FdbTest, DatabaseShrinkOfEmptyDatabase) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    EXPECT_NO_THROW(db.shrink());
    EXPECT_EQ(fsize(file()), static_cast<off_t>(fdb::kHeaderSize));
    db.write("a", B("1"));
    EXPECT_EQ(get(db, "a"), "1");
}

TEST_F(FdbTest, DatabaseShrinkWhenEverythingWasRemoved) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("1"));
    db.write("b", B("2"));
    db.remove("a");
    db.remove("b");
    db.shrink();
    EXPECT_EQ(db.size(), 0u);
    EXPECT_EQ(fsize(file()), static_cast<off_t>(fdb::kHeaderSize));
}

TEST_F(FdbTest, DatabaseShrinkIsIdempotent) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("1"));
    db.write("a", B("2"));
    db.write("b", B("3"));
    db.shrink();
    const blob once = slurp(file());
    db.shrink();
    EXPECT_EQ(slurp(file()), once);  // nothing left to drop: same bytes
    EXPECT_EQ(get(db, "a"), "2");
}

TEST_F(FdbTest, DatabaseShrinkKeepsMaxSizedEntries) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    const std::string key(fdb::kMaxKeySize, 'k');
    const blob value(fdb::kMaxValueSize, 0x5A);
    db.write(key, value);
    db.write(key, value);
    db.shrink();
    blob out;
    ASSERT_TRUE(db.read(key, out));
    EXPECT_EQ(out, value);
}

TEST_F(FdbTest, DatabaseShrinkFailsCleanlyOnCorruptedEntry) {
    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("value-a"));
    db.write("b", B("value-b"));
    db.write("b", B("value-c"));
    // rot inside "a" (the first entry), which is alive
    setByte(file(), static_cast<off_t>(fdb::kHeaderSize + fdb::kEntryPrefixSize + 1 + 2), 'X');
    const blob before = slurp(file());

    EXPECT_THROW(db.shrink(), fdb::corruptionError);

    EXPECT_EQ(slurp(file()), before);   // the original file was not touched
    EXPECT_TRUE(otherFiles().empty());  // the temporary file was removed
    EXPECT_EQ(db.size(), 2u);           // index and database remain usable
    EXPECT_EQ(get(db, "b"), "value-c");
    EXPECT_NO_THROW(db.write("d", B("still works")));
}

TEST_F(FdbTest, DatabaseShrinkFailsCleanlyWhenDirectoryIsReadOnly) {
    if (::geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";

    auto db = fdb::database::create(name(), fdb::valueTypeId::bytes);
    db.write("a", B("1"));
    db.write("a", B("2"));
    const blob before = slurp(file());

    fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
    EXPECT_IO_ERRNO(db.shrink(), EACCES);  // no temporary file can be created
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::add);

    EXPECT_EQ(slurp(file()), before);
    EXPECT_EQ(get(db, "a"), "2");
    EXPECT_NO_THROW(db.write("b", B("3")));
}

// ======================================================================================
// storage<T>
// ======================================================================================

TEST_F(FdbTest, StorageStringRoundTripAndReopen) {
    {
        auto s = fdb::storage<std::string>::create(name());
        s.write("hello", "world");
        s.write("empty", "");
        s.write("unicode", "привет");
        EXPECT_EQ(getStr(s, "hello"), "world");
    }
    auto s = fdb::storage<std::string>::open(name());
    EXPECT_EQ(s.size(), 3u);
    EXPECT_EQ(getStr(s, "hello"), "world");
    EXPECT_EQ(getStr(s, "empty"), std::string());
    EXPECT_EQ(getStr(s, "unicode"), "привет");
}

TEST_F(FdbTest, StorageIntegerAndFloatingTypes) {
    {
        auto i32 = fdb::storage<std::int32_t>::create(name("i32"));
        i32.write("min", std::numeric_limits<std::int32_t>::min());
        i32.write("max", std::numeric_limits<std::int32_t>::max());
    }
    {
        auto i64 = fdb::storage<std::int64_t>::create(name("i64"));
        i64.write("big", std::int64_t{1} << 50);
    }
    {
        auto f64 = fdb::storage<double>::create(name("f64"));
        f64.write("pi", 3.141592653589793);
    }
    std::int32_t a = 0;
    std::int64_t b = 0;
    double c = 0;
    auto i32 = fdb::storage<std::int32_t>::open(name("i32"));
    ASSERT_TRUE(i32.read("min", a));
    EXPECT_EQ(a, std::numeric_limits<std::int32_t>::min());
    ASSERT_TRUE(i32.read("max", a));
    EXPECT_EQ(a, std::numeric_limits<std::int32_t>::max());
    auto i64 = fdb::storage<std::int64_t>::open(name("i64"));
    ASSERT_TRUE(i64.read("big", b));
    EXPECT_EQ(b, std::int64_t{1} << 50);
    auto f64 = fdb::storage<double>::open(name("f64"));
    ASSERT_TRUE(f64.read("pi", c));
    EXPECT_DOUBLE_EQ(c, 3.141592653589793);
}

TEST_F(FdbTest, StorageRawBytes) {
    auto s = fdb::storage<blob>::create(name());
    const blob data{0, 1, 2, 0, 255};
    s.write("raw", data);
    blob out;
    ASSERT_TRUE(s.read("raw", out));
    EXPECT_EQ(out, data);
}

TEST_F(FdbTest, StorageUserTypeWithMemberSerialization) {
    {
        auto s = fdb::storage<user>::create(name());
        s.write("alice", user{1, "Alice"});
        s.write("bob", user{2, "Bob"});
        s.write("alice", user{3, "Alice v2"});
        EXPECT_TRUE(s.remove("bob"));
        EXPECT_FALSE(s.remove("bob"));
    }
    auto s = fdb::storage<user>::open(name());
    EXPECT_EQ(s.size(), 1u);
    user u;
    ASSERT_TRUE(s.read("alice", u));
    EXPECT_EQ(u, (user{3, "Alice v2"}));
    EXPECT_FALSE(s.contains("bob"));
}

TEST_F(FdbTest, StorageUserTypeWithSerializerSpecialization) {
    auto s = fdb::storage<point>::create(name());
    s.write("origin", point{0, 0});
    s.write("p", point{-3, 4});
    point p;
    ASSERT_TRUE(s.read("p", p));
    EXPECT_EQ(p, (point{-3, 4}));
}

TEST_F(FdbTest, StorageReadOfMissingKeyLeavesOutputUntouched) {
    auto s = fdb::storage<std::int32_t>::create(name());
    std::int32_t out = 123;
    EXPECT_FALSE(s.read("missing", out));
    EXPECT_EQ(out, 123);
}

TEST_F(FdbTest, StorageContainsAndSize) {
    auto s = fdb::storage<std::string>::create(name());
    EXPECT_EQ(s.size(), 0u);
    s.write("a", "1");
    s.write("b", "2");
    s.write("a", "3");
    EXPECT_EQ(s.size(), 2u);
    EXPECT_TRUE(s.contains("a"));
    EXPECT_FALSE(s.contains("c"));
}

TEST_F(FdbTest, StorageSizeLimitErrors) {
    auto s = fdb::storage<std::string>::create(name());
    EXPECT_THROW(s.write("", "x"), fdb::sizeLimitError);
    EXPECT_THROW(s.write(std::string(256, 'k'), "x"), fdb::sizeLimitError);
    EXPECT_THROW(s.write("k", std::string(fdb::kMaxValueSize + 1, 'v')), fdb::sizeLimitError);
    EXPECT_EQ(s.size(), 0u);
//    EXPECT_NO_THROW(s.write(std::string(255, 'k'), std::string(fdb::kMaxValueSize, 'v')));
}

TEST_F(FdbTest, StorageOpenWithWrongTypeFails) {
    { auto s = fdb::storage<std::string>::create(name()); s.write("a", "1"); }
    EXPECT_THROW(fdb::storage<std::int32_t>::open(name()), fdb::formatError);
    EXPECT_THROW(fdb::storage<double>::open(name()), fdb::formatError);
    EXPECT_NO_THROW(fdb::storage<std::string>::open(name()));
}

TEST_F(FdbTest, StorageCreateExistingAndOpenMissing) {
    EXPECT_IO_ERRNO(fdb::storage<std::string>::open(name()), ENOENT);
    { auto s = fdb::storage<std::string>::create(name()); }
    EXPECT_IO_ERRNO(fdb::storage<std::string>::create(name()), EEXIST);
}

TEST_F(FdbTest, StorageOpenOfForeignFileFails) {
    spit(file(), B("this is just some text file, not a database"));
    EXPECT_THROW(fdb::storage<std::string>::open(name()), fdb::formatError);
}

TEST_F(FdbTest, StorageReadThrowsWhenPayloadDoesNotMatchType) {
    // a perfectly valid entry whose payload is not a valid int32
    { auto s = fdb::storage<std::int32_t>::create(name()); }
    {
        auto h = fdb::fileHandler::open(file(), fdb::valueTypeId::int32);
        h.appendEntry("bad", B("abc"));
    }
    auto s = fdb::storage<std::int32_t>::open(name());
    std::int32_t out = 0;
    EXPECT_THROW((void)s.read("bad", out), fdb::corruptionError);
}

TEST_F(FdbTest, StorageIsMovable) {
    auto make = [&] {
        auto s = fdb::storage<std::string>::create(name());
        s.write("a", "1");
        return s;
    };
    auto s = make();
    auto moved = std::move(s);
    EXPECT_EQ(getStr(moved, "a"), "1");
}

TEST_F(FdbTest, StorageShrink) {
    {
        auto s = fdb::storage<user>::create(name());
        for (int i = 0; i < 20; ++i) s.write("alice", user{i, "Alice " + std::to_string(i)});
        s.write("bob", user{100, "Bob"});
        s.remove("bob");
        s.write("carol", user{200, "Carol"});
        const off_t before = fsize(file());

        s.shrink();

        EXPECT_LT(fsize(file()), before);
        user u;
        ASSERT_TRUE(s.read("alice", u));
        EXPECT_EQ(u, (user{19, "Alice 19"}));
        EXPECT_FALSE(s.contains("bob"));
        s.write("dave", user{300, "Dave"});  // and we can keep working with it
    }
    auto s = fdb::storage<user>::open(name());
    EXPECT_EQ(s.size(), 3u);
    user u;
    ASSERT_TRUE(s.read("carol", u));
    EXPECT_EQ(u, (user{200, "Carol"}));
    ASSERT_TRUE(s.read("dave", u));
    EXPECT_EQ(u, (user{300, "Dave"}));
}
