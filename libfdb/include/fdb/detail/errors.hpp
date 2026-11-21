#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace fdb {

class error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class ioError : public error {            // OS / stream level failures
public:
    using error::error;
};

class formatError : public error {        // bad magic, version, type mismatch
public:
    using error::error;
};

class sizeLimitError : public error {     // key/value too large (or key empty)
public:
    using error::error;
};

class corruptionError : public error {    // entry exists but is invalid
public:
    corruptionError(const std::string& what, std::uint64_t offset)
        : error(what + " (at offset " + std::to_string(offset) + ")"), errorOffset(offset) {}
    std::uint64_t offset() const noexcept { return errorOffset; }
private:
    std::uint64_t errorOffset;
};

} // namespace fdb
