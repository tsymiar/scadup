cmake_minimum_required(VERSION 2.8...3.16)

set(TARGET scadup)
if (NOT WIN32)
    set(OPTION "-fPIC -g -ggdb")
    add_definitions(${OPTION})
    if (NOT "${ANDROID}" EQUAL "1")
        set(EXTERN pthread)
    endif()
else()
    set(EXTERN ws2_32 iphlpapi)
    # MSVC rejects inet_ntoa()/localtime() as deprecated without these
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -D_WINSOCK_DEPRECATED_NO_WARNINGS)
endif()
if (NOT WIN32)
    set(CMAKE_CXX_FLAGS_DEBUG "$ENV{CXXFLAGS} -O0")
endif()
# Spelled per generator: MSVC gets /std:c++11, GCC/Clang gets -std=c++11
set(CMAKE_CXX_STANDARD 11)
if (NOT WIN32)
    # Format strings are checked via the printf attribute in logging.h; enable
    # warnings on every build (not just Debug) so mismatches fail visibly.
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wformat=2")
endif()

if("${ANDROID}" EQUAL "1")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/../../../../jniLibs/${ANDROID_ABI})
else()
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/../target/lib)
    add_definitions(-DFULLY_COMPILE)
    include_directories(..)
endif()

include_directories(.)
file(GLOB_RECURSE SRC_FILE_LIST
    "${CMAKE_CURRENT_SOURCE_DIR}/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
project(${TARGET} C CXX)
add_library(${TARGET} SHARED ${SRC_FILE_LIST})

if (WIN32)
    # POSIX shared libraries export all symbols by default. MSVC exports none
    # without dllexport or a .def file, so link.exe creates no import library,
    # both the POST_BUILD copy and the executables linking scadup would fail.
    set_target_properties(${TARGET} PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
endif()

if("${ANDROID}" EQUAL "1")
    target_link_libraries(${TARGET} log android)
endif()

target_link_libraries(${TARGET} ${EXTERN})
add_custom_command(TARGET ${PROJECT_NAME}
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E
    copy_if_different
    "${PROJECT_SOURCE_DIR}/common/Scadup.h"
    "${PROJECT_SOURCE_DIR}/../target/include/${TARGET}.h"
    COMMAND ${CMAKE_COMMAND} -E
    copy_if_different
    "${PROJECT_SOURCE_DIR}/utils/logging.h"
    "${PROJECT_SOURCE_DIR}/../target/include/logging.h"
    COMMAND ${CMAKE_COMMAND} -E
    copy_if_different
    "${PROJECT_SOURCE_DIR}/utils/FileUtils.h"
    "${PROJECT_SOURCE_DIR}/../target/include/fileutil.h"
    COMMAND ${CMAKE_COMMAND} -E
    copy_if_different
    "${PROJECT_SOURCE_DIR}/common/EndToEnd.h"
    "${PROJECT_SOURCE_DIR}/../target/include/endtoend.h"
)

if (WIN32)
    # On Windows the DLL is a runtime artifact and the import library an
    # archive one, so neither follows CMAKE_LIBRARY_OUTPUT_DIRECTORY and both
    # stay in the build tree. Publish the DLL into target/lib afterwards,
    # where a consumer expects it.
    add_custom_command(TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E
        make_directory
        "${PROJECT_SOURCE_DIR}/../target/lib"
        COMMAND ${CMAKE_COMMAND} -E
        copy_if_different
        "$<TARGET_FILE:${TARGET}>"
        "${PROJECT_SOURCE_DIR}/../target/lib/scadup.dll"
        # The import library lands next to the DLL, in the same output
        # directory, so the linker file of the target is the right source.
        COMMAND ${CMAKE_COMMAND} -E
        copy_if_different
        "$<TARGET_LINKER_FILE:${TARGET}>"
        "${PROJECT_SOURCE_DIR}/../target/lib/scadup.lib"
    )
endif()
