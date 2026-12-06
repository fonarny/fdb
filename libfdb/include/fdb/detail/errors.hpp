#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace fdb {

class error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class ioError : public error {            // OS level failures
public:
    // `errnoCode` is the errno value of the failed call (0 if there is none),
    // so the caller can tell ENOENT from EACCES, ENOSPC and so on.
    explicit ioError(const std::string& what, int errnoCode = 0)
        : error(what), code(errnoCode) {}
    int errnoCode() const noexcept { return code; }
private:
    int code;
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

class mapError : public error {     // troubles with map
public:
    using error::error;
};


} // namespace fdb
