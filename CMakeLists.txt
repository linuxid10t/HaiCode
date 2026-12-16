cmake_minimum_required(VERSION 3.20)
project(haicode VERSION 1.0.0 LANGUAGES CXX)

enable_testing()

# Default to an optimized build with debug info when none was specified
# (an empty CMAKE_BUILD_TYPE means no optimization flags at all).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

add_compile_options(-Wall -Wextra)

# Require a C++20-capable compiler. On an x86_gcc2 hybrid this catches the
# default gcc2 (GCC 2.95.3) toolchain before we try to probe libraries —
# HaiCode cannot build without the secondary-arch (GCC 13) toolchain.
if(NOT "cxx_std_20" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    message(FATAL_ERROR
        "This compiler does not support C++20. On a hybrid Haiku you must use "
        "the secondary-architecture toolchain (GCC 13): run `setarch x86` "
        "(32-bit) or ensure /boot/system/bin/x86 (or x86_64) is on PATH before "
        "configuring. Current compiler: ${CMAKE_CXX_COMPILER}")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Haiku system paths
set(HAIKU_SYSTEM "/boot/system")
set(HAIKU_DEVELOP "${HAIKU_SYSTEM}/develop")

# --- Haiku secondary-architecture detection -------------------------------
# On a hybrid Haiku (e.g. x86_gcc2 primary + GCC4 secondary), the libraries
# built for the modern toolchain live under an <arch> subdirectory of the
# usual lib paths: /boot/system/develop/lib/<arch> and /boot/system/lib/<arch>.
# On a pure single-arch system these subdirs don't exist and the flat paths
# are correct. Derive the arch from the compiler's predefined target macros
# (the same mapping HaikuConfig.h uses: __x86_64__ -> x86_64, __i386__ -> x86)
# so we link the matching ABI. The probe dumps only compiler builtins, so it
# sees these even though Haiku's own __HAIKU_ARCH lives in a header.
set(_haiku_arch_probe "")
execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -E -dM -
    INPUT_FILE /dev/null
    OUTPUT_VARIABLE _haiku_pp_out
    ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
if(_haiku_pp_out MATCHES "#define[ \t]+__x86_64__")
    set(_haiku_arch_probe "x86_64")
elseif(_haiku_pp_out MATCHES "#define[ \t]+__i386__")
    set(_haiku_arch_probe "x86")
endif()

# Build the candidate search directories: arch subdir first (hybrid), then
# flat path (single-arch / fallback).
set(HAIKU_ARCH_SUBDIR "")
set(HAIKU_DEVELOP_LIB_DIRS "${HAIKU_DEVELOP}/lib")
set(HAIKU_LIB_DIRS "${HAIKU_SYSTEM}/lib")
if(_haiku_arch_probe)
    set(HAIKU_ARCH_SUBDIR "/${_haiku_arch_probe}")
    set(HAIKU_DEVELOP_LIB_DIRS
        "${HAIKU_DEVELOP}/lib${HAIKU_ARCH_SUBDIR}"
        "${HAIKU_DEVELOP}/lib")
    set(HAIKU_LIB_DIRS
        "${HAIKU_SYSTEM}/lib${HAIKU_ARCH_SUBDIR}"
        "${HAIKU_SYSTEM}/lib")
    message(STATUS "Haiku: secondary arch '${_haiku_arch_probe}' -> "
                   "linking lib${HAIKU_ARCH_SUBDIR}")
else()
    message(STATUS "Haiku: no secondary arch detected (single-arch system)")
endif()

include_directories(
    ${HAIKU_DEVELOP}/headers/os
    ${HAIKU_DEVELOP}/headers/os/app
    ${HAIKU_DEVELOP}/headers/os/interface
    ${HAIKU_DEVELOP}/headers/os/support
    ${HAIKU_DEVELOP}/headers/os/storage
    ${HAIKU_DEVELOP}/headers/os/kernel
    ${HAIKU_DEVELOP}/headers/os/be_apps/Tracker
)

# Find required libraries
find_library(SQLITE3_LIB sqlite3 HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})
find_library(CURL_LIB curl HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})
find_library(CRYPTO_LIB crypto HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})
find_library(BE_LIB be HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})
find_library(ROOT_LIB root HINTS ${HAIKU_DEVELOP_LIB_DIRS} ${HAIKU_LIB_DIRS})

if(NOT SQLITE3_LIB)
    message(FATAL_ERROR "sqlite3 not found — run: pkgman install sqlite_devel")
endif()
if(NOT CURL_LIB)
    message(FATAL_ERROR "curl not found — run: pkgman install curl_devel")
endif()
if(NOT CRYPTO_LIB)
    message(FATAL_ERROR "libcrypto not found — run: pkgman install openssl3_devel")
endif()

add_subdirectory(lib)
add_subdirectory(gui)

install(PROGRAMS "$<TARGET_FILE:haicode-gui>" DESTINATION apps/HaiCode RENAME HaiCode)
install(FILES README.md LICENSE DESTINATION apps/HaiCode)
install(DIRECTORY docs DESTINATION apps/HaiCode FILES_MATCHING PATTERN "*.md")

if(_haiku_arch_probe STREQUAL "x86_64")
    configure_file(packaging/haiku/PackageInfo.in PackageInfo @ONLY)
    set(stage "${CMAKE_BINARY_DIR}/hpkg-stage")
    add_custom_target(hpkg
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${stage}"
        COMMAND ${CMAKE_COMMAND} --install "${CMAKE_BINARY_DIR}" --prefix "${stage}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${stage}/data/deskbar/menu/Applications"
        COMMAND ${CMAKE_COMMAND} -E create_symlink ../../../../apps/HaiCode/HaiCode
                "${stage}/data/deskbar/menu/Applications/HaiCode"
        COMMAND package create -q -C "${stage}" -i "${CMAKE_BINARY_DIR}/PackageInfo"
                "${CMAKE_BINARY_DIR}/haicode-${PROJECT_VERSION}-1-x86_64.hpkg"
        DEPENDS haicode-gui VERBATIM)
endif()

set(HAICODE_SOURCE_ARCHIVE "" CACHE FILEPATH "Release tag tarball for HaikuPorts")
if(HAICODE_SOURCE_ARCHIVE)
    file(SHA256 "${HAICODE_SOURCE_ARCHIVE}" HAICODE_SOURCE_SHA256)
    configure_file(packaging/haiku/haicode.recipe.in haicode-${PROJECT_VERSION}.recipe @ONLY)
endif()
