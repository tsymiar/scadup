cmake_minimum_required(VERSION 2.8...3.16)
project(test C CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if (NOT WIN32)
    set(OPTION "-fPIC -g -ggdb -Wall -Wextra")
    if (NOT "${ANDROID}" EQUAL "1")
        set(EXTERN pthread)
    endif()
else()
    set(EXTERN WS2_32 iphlpapi)
    # MSVC rejects inet_ntoa()/localtime() as deprecated without these
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -D_WINSOCK_DEPRECATED_NO_WARNINGS)
endif()

add_definitions(${OPTION})
# CMAKE_CXX_STANDARD covers this: MSVC wants /std:c++11, GCC/Clang wants -std=c++11

file(GLOB TEST_FILE "*test*.*")
# Named after the library on purpose: this is the scadup command line tool, not a unit
# test runner.
set(TARGET scadup.exe)
# Compile against the same headers as the library: target/include is refreshed by a
# POST_BUILD copy, so depending on it here can compile the CLI against a stale header
# while the library uses the new one -- a silent ABI mismatch (crash on restart).
# Generate lowercase forwarding headers so #include <scadup.h> resolves to src/ on
# case-sensitive filesystems too.
set(SCADUP_SRC ${CMAKE_SOURCE_DIR}/src)
set(PUBLIC_INC "${CMAKE_BINARY_DIR}/public")
file(MAKE_DIRECTORY "${PUBLIC_INC}")
file(WRITE "${PUBLIC_INC}/scadup.h" "#pragma once\n#include \"common/Scadup.h\"\n")
file(WRITE "${PUBLIC_INC}/endtoend.h" "#pragma once\n#include \"common/EndToEnd.h\"\n")
file(WRITE "${PUBLIC_INC}/logging.h" "#pragma once\n#include \"utils/logging.h\"\n")
file(WRITE "${PUBLIC_INC}/fileutil.h" "#pragma once\n#include \"utils/FileUtils.h\"\n")
include_directories(${PUBLIC_INC} ${SCADUP_SRC})

add_executable(${TARGET} ${TEST_FILE})
add_subdirectory(${SCADUP_SRC} build)
target_link_libraries(${TARGET} scadup ${EXTERN})

# The library publishes headers to target/include; build it before the CLI.
set_target_properties(${TARGET} PROPERTIES SUFFIX "")

add_dependencies(${TARGET} scadup)

# C++ API functional tests (separate from the CLI tool).
add_executable(scadup.functional functional.cpp)
target_link_libraries(scadup.functional scadup ${EXTERN})
add_dependencies(scadup.functional scadup)

if (WIN32)
    # Windows has no rpath: the loader finds a DLL only next to the exe or on
    # PATH. Copy it next to the executables so they start from the build tree.
    foreach (exe ${TARGET} scadup.functional)
        add_custom_command(TARGET ${exe} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:scadup> $<TARGET_FILE_DIR:${exe}>)
    endforeach()
endif()

enable_testing()
add_test(NAME functional COMMAND scadup.functional)
set_tests_properties(functional PROPERTIES
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/test"
    TIMEOUT 120)

file(COPY scadup.cfg DESTINATION ${CMAKE_BINARY_DIR}/test)
