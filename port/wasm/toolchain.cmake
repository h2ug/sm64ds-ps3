# CMake toolchain: build the PC port for wasm32 (WASI preview 1) with wasi-sdk.
#
# Every compile, archive and link goes through port/wasm/tools/wcc.py, which
# translates the MSVC-only flags the port's CMakeLists passes unconditionally
# (/vmg, /FI, /alternatename, /MAP ...) and records each object's
# `#pragma comment(linker, ...)` directives so the link step can honour them
# (wasm-ld has no /alternatename). See port/wasm/README.md.
#
# Configure (from the repo root):
#   PATH=<venv>/bin:$PATH cmake -S port -B build-wasm -G Ninja \
#       -DCMAKE_TOOLCHAIN_FILE=port/wasm/toolchain.cmake -DCMAKE_BUILD_TYPE=Release
#
# WASI_SDK_PREFIX defaults to $PORT_WASI_SDK, then to ../tools/wasi-sdk beside the repo.

set(CMAKE_SYSTEM_NAME WASI)
set(CMAKE_SYSTEM_VERSION 1)
set(CMAKE_SYSTEM_PROCESSOR wasm32)
set(CMAKE_EXECUTABLE_SUFFIX .wasm)

get_filename_component(_pw_dir "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
# CMake reads this file again for its own small tests, and those do not know -DWASI_SDK_PREFIX. build.sh sets the variable.
if(NOT WASI_SDK_PREFIX AND NOT "$ENV{PORT_WASI_SDK}" STREQUAL "")
    set(WASI_SDK_PREFIX "$ENV{PORT_WASI_SDK}")
endif()
if(NOT WASI_SDK_PREFIX)
    get_filename_component(WASI_SDK_PREFIX "${_pw_dir}/../../../tools/wasi-sdk" ABSOLUTE)
endif()
set(ENV{PORT_WASI_SDK} "${WASI_SDK_PREFIX}")

set(CMAKE_C_COMPILER "${_pw_dir}/tools/wcc")
set(CMAKE_CXX_COMPILER "${_pw_dir}/tools/wcxx")
set(CMAKE_AR "${_pw_dir}/tools/war" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${WASI_SDK_PREFIX}/bin/llvm-ranlib" CACHE FILEPATH "" FORCE)
set(CMAKE_C_COMPILER_TARGET wasm32-wasip1)
set(CMAKE_CXX_COMPILER_TARGET wasm32-wasip1)
set(CMAKE_SYSROOT "${WASI_SDK_PREFIX}/share/wasi-sysroot")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# The port's CMakeLists asks for these; WASI has no shared libraries.
set_property(GLOBAL PROPERTY TARGET_SUPPORTS_SHARED_LIBS FALSE)
set(PORT_WASM ON CACHE BOOL "building the port for wasm32 (PS3 / wasm2c route)" FORCE)
