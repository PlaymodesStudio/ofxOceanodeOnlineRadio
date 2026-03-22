cmake_minimum_required(VERSION 3.12)
project(OceanodeRadioSHM CXX)

# ---------------------------------------------------------------------------
# Path to SuperCollider source (headers only — no SC build required).
# Download from https://github.com/supercollider/supercollider
# ---------------------------------------------------------------------------
set(SC_PATH "" CACHE PATH "SuperCollider source directory (required)")

if(SC_PATH STREQUAL "")
    message(FATAL_ERROR
        "SC_PATH is not set. Pass -DSC_PATH=/path/to/supercollider to cmake.")
endif()

# ---------------------------------------------------------------------------
# Compiler settings
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    add_compile_options(-fvisibility=hidden -Wall -Wextra)
endif()

# macOS universal binary (Intel + Apple Silicon)
if(APPLE)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64"
        CACHE STRING "Build universal binary")
endif()

# ---------------------------------------------------------------------------
# SC plugin headers + shared SHM layout (from the addon src/ directory)
# ---------------------------------------------------------------------------
include_directories(
    ${SC_PATH}/include/plugin_interface
    ${SC_PATH}/include/common
    ${CMAKE_CURRENT_SOURCE_DIR}/../src   # OceanodeRadioSHM.h
)

# ---------------------------------------------------------------------------
# OceanodeRadioIn plugin
# ---------------------------------------------------------------------------
set(CMAKE_SHARED_MODULE_PREFIX "")

add_library(OceanodeRadioIn MODULE OceanodeRadioIn.cpp)

# macOS: .scx extension; Linux: .so
if(APPLE OR WIN32)
    set_target_properties(OceanodeRadioIn PROPERTIES SUFFIX ".scx")
endif()

# On Linux, shm_open/mmap require -lrt; on macOS they are in libc.
if(UNIX AND NOT APPLE)
    target_link_libraries(OceanodeRadioIn rt)
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
set(SC_EXTENSIONS_DIR
    "$ENV{HOME}/Library/Application Support/SuperCollider/Extensions"
    CACHE PATH "SuperCollider Extensions directory")

set(INSTALL_DEST "${SC_EXTENSIONS_DIR}/OceanodeRadio")

install(TARGETS OceanodeRadioIn DESTINATION "${INSTALL_DEST}")
install(FILES OceanodeRadioIn.sc DESTINATION "${INSTALL_DEST}")

# ---------------------------------------------------------------------------
# Convenience target
# ---------------------------------------------------------------------------
add_custom_target(install_plugin
    COMMAND ${CMAKE_COMMAND} --install .
    DEPENDS OceanodeRadioIn
    COMMENT "Installing OceanodeRadioIn to SC Extensions")
