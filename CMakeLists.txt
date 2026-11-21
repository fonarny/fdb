cmake_minimum_required(VERSION 3.28.3)

project(fonarnydb)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(libfdb)

target_sources(libfdb
    PRIVATE
        libfdb/src/database.cpp
        libfdb/src/fileHandler.cpp

    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS libfdb/include
        FILES
            libfdb/include/fdb/storage.hpp
            libfdb/include/fdb/detail/bytes.hpp
            libfdb/include/fdb/detail/database.hpp
            libfdb/include/fdb/detail/errors.hpp
            libfdb/include/fdb/detail/fileHandler.hpp
            libfdb/include/fdb/detail/format.hpp
            libfdb/include/fdb/detail/serializer.hpp
)

add_executable(user user/user.cpp)

target_link_libraries(user PRIVATE libfdb)
