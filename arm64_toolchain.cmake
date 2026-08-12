set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(RK3588_TOOLCHAIN_ROOT "$ENV{RK3588_TOOLCHAIN_ROOT}" CACHE PATH
    "Path to the RK3588 Buildroot toolchain")
if(NOT RK3588_TOOLCHAIN_ROOT)
    message(FATAL_ERROR
        "RK3588_TOOLCHAIN_ROOT is not set. Pass "
        "-DRK3588_TOOLCHAIN_ROOT=/path/to/toolchain or export it first.")
endif()

set(TOOLCHAIN_ROOT "${RK3588_TOOLCHAIN_ROOT}")
set(TOOLCHAIN_BIN "${TOOLCHAIN_ROOT}/bin")
set(TOOLCHAIN_SYSROOT "${TOOLCHAIN_ROOT}/aarch64-buildroot-linux-gnu/sysroot")

set(CMAKE_C_COMPILER "${TOOLCHAIN_BIN}/aarch64-buildroot-linux-gnu-gcc")
set(CMAKE_CXX_COMPILER "${TOOLCHAIN_BIN}/aarch64-buildroot-linux-gnu-g++")

set(CMAKE_SYSROOT "${TOOLCHAIN_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH "${TOOLCHAIN_SYSROOT}")

# Force both compile and link steps to use the target sysroot so host glibc
# headers/symbol versions do not leak into the final board binary.
set(CMAKE_C_FLAGS_INIT "--sysroot=${TOOLCHAIN_SYSROOT}")
set(CMAKE_CXX_FLAGS_INIT "--sysroot=${TOOLCHAIN_SYSROOT}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "--sysroot=${TOOLCHAIN_SYSROOT}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "--sysroot=${TOOLCHAIN_SYSROOT}")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
