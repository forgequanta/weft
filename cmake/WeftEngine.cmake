# Build box64's `weft-engine` target as part of the root Weft build.
#
# box64's CMakeLists.txt assumes it is the top-level project (CMAKE_SOURCE_DIR
# is used as BOX64_ROOT), so it is configured in an isolated binary tree via
# ExternalProject instead of add_subdirectory. The resulting
# libweft-engine.so is emitted directly into the Weft build directory so that
# libweft.so's $ORIGIN lookup finds it next to itself.
#
# The box64 source tree is never modified here; this only invokes its own
# CMake build with WEFT_ENGINE=ON.

include(ExternalProject)
include(ProcessorCount)

set(WEFT_BOX64_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/box64"
    CACHE PATH "Path to the box64 submodule used to build libweft-engine.so")
set(WEFT_ENGINE_OUTPUT_DIR "${CMAKE_BINARY_DIR}"
    CACHE PATH "Output directory for libweft-engine.so (must match libweft.so)")
set(WEFT_ENGINE_BUILD_DIR "${CMAKE_BINARY_DIR}/box64"
    CACHE PATH "Isolated build directory for the box64 weft-engine target")

if(NOT EXISTS "${WEFT_BOX64_SOURCE_DIR}/CMakeLists.txt" OR
   NOT EXISTS "${WEFT_BOX64_SOURCE_DIR}/libweft/weft_engine.c")
    message(FATAL_ERROR
        "Weft requires the box64 submodule at '${WEFT_BOX64_SOURCE_DIR}' "
        "(missing CMakeLists.txt or libweft/weft_engine.c). "
        "Initialize it with: git submodule update --init --recursive")
endif()

# The engine output must live beside libweft.so for $ORIGIN resolution.
if(NOT WEFT_ENGINE_OUTPUT_DIR STREQUAL CMAKE_BINARY_DIR)
    message(WARNING
        "WEFT_ENGINE_OUTPUT_DIR (${WEFT_ENGINE_OUTPUT_DIR}) differs from "
        "CMAKE_BINARY_DIR (${CMAKE_BINARY_DIR}); libweft.so resolves "
        "libweft-engine.so from its own directory ($ORIGIN).")
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(loongarch64|loong64)$")
    set(_weft_box64_arch_args -DLARCH64=ON -DLARCH64_DYNAREC=ON)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(_weft_box64_arch_args -DARM64=ON -DARM_DYNAREC=ON)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(riscv64)$")
    set(_weft_box64_arch_args -DRV64=ON -DRV64_DYNAREC=ON)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ppc64le|powerpc64le)$")
    set(_weft_box64_arch_args -DPPC64LE=ON -DPPC64LE_DYNAREC=ON)
else()
    message(FATAL_ERROR
        "Unsupported host processor '${CMAKE_SYSTEM_PROCESSOR}' for the "
        "box64 weft-engine build; pass box64 architecture options manually.")
endif()

set(_weft_engine_build_type "${CMAKE_BUILD_TYPE}")
if(NOT _weft_engine_build_type)
    set(_weft_engine_build_type RelWithDebInfo)
endif()

ProcessorCount(_weft_engine_jobs)
if(_weft_engine_jobs LESS 1)
    set(_weft_engine_jobs 1)
endif()

set(WEFT_ENGINE_LIBRARY "${WEFT_ENGINE_OUTPUT_DIR}/libweft-engine.so")

ExternalProject_Add(weft-engine
    SOURCE_DIR "${WEFT_BOX64_SOURCE_DIR}"
    BINARY_DIR "${WEFT_ENGINE_BUILD_DIR}"
    PREFIX "${CMAKE_BINARY_DIR}/weft-engine-prefix"
    DOWNLOAD_COMMAND ""
    UPDATE_COMMAND ""
    CONFIGURE_COMMAND
        "${CMAKE_COMMAND}"
        -S "${WEFT_BOX64_SOURCE_DIR}"
        -B "${WEFT_ENGINE_BUILD_DIR}"
        "-DCMAKE_BUILD_TYPE=${_weft_engine_build_type}"
        -DWEFT_ENGINE=ON
        -DLIBBOX64=OFF
        -DNOBOX64=ON
        -DNOGIT=ON
        "-DWEFT_ENGINE_OUTPUT_DIR=${WEFT_ENGINE_OUTPUT_DIR}"
        ${_weft_box64_arch_args}
    BUILD_COMMAND
        "${CMAKE_COMMAND}"
        --build "${WEFT_ENGINE_BUILD_DIR}"
        --target weft-engine
        --parallel "${_weft_engine_jobs}"
    INSTALL_COMMAND ""
    BUILD_BYPRODUCTS "${WEFT_ENGINE_LIBRARY}"
    BUILD_ALWAYS TRUE
    USES_TERMINAL_CONFIGURE TRUE
    USES_TERMINAL_BUILD TRUE
)

# Convenience target checking the produced artifact after the external build.
add_custom_target(weft-engine-artifact ALL
    COMMAND "${CMAKE_COMMAND}"
        "-DWEFT_ENGINE_LIBRARY=${WEFT_ENGINE_LIBRARY}"
        -P "${CMAKE_CURRENT_LIST_DIR}/WeftCheckEngineArtifact.cmake"
    COMMENT "Checking libweft-engine.so was produced at ${WEFT_ENGINE_LIBRARY}"
    VERBATIM)
add_dependencies(weft-engine-artifact weft-engine)
