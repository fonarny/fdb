cmake_minimum_required(VERSION 3.28.3)

project(fonarnydb)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(fdb)

target_sources(fdb
    PRIVATE
        libfdb/src/database.cpp
        libfdb/src/fileHandler.cpp
        libfdb/src/map.cpp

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
            libfdb/include/fdb/detail/map.hpp
)

find_library(RHASH_LIB rhash REQUIRED)

target_link_libraries(fdb
    PRIVATE
        ${RHASH_LIB}
)

add_executable(user user/user.cpp)

target_link_libraries(user PRIVATE fdb)

# ---- tests (GoogleTest) ----
enable_testing()

find_package(GTest QUIET)
if (NOT GTest_FOUND)
    include(FetchContent)
    FetchContent_Declare(googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip)
    FetchContent_MakeAvailable(googletest)
endif()

add_executable(tests tests/tests.cpp)
target_link_libraries(tests PRIVATE fdb GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(tests)
