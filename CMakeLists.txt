cmake_minimum_required(VERSION 3.19)
project(weft VERSION 0.1.0 LANGUAGES C ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)
find_library(WEFT_FFI_LIBRARY NAMES ffi REQUIRED)
find_path(WEFT_FFI_INCLUDE_DIR NAMES ffi.h
          PATHS /usr/include/loongarch64-linux-gnu /usr/include/x86_64-linux-gnu)
if(NOT WEFT_FFI_INCLUDE_DIR)
    set(WEFT_FFI_INCLUDE_DIR "")
endif()

include(cmake/WeftSources.cmake)
include(cmake/WeftEngine.cmake)

# Public headers are available to all weft targets and tests.
add_library(weft_core STATIC $<TARGET_OBJECTS:weft_objects>)
target_include_directories(weft_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${WEFT_FFI_INCLUDE_DIR}")
target_compile_options(weft_core PUBLIC -fPIC -fvisibility=hidden)
target_link_libraries(weft_core PUBLIC
    "${WEFT_FFI_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS} m)

add_library(weft SHARED $<TARGET_OBJECTS:weft_objects>)
set_target_properties(weft PROPERTIES
    OUTPUT_NAME weft
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_include_directories(weft PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${WEFT_FFI_INCLUDE_DIR}")
target_link_libraries(weft PRIVATE
    "${WEFT_FFI_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS} m)
target_link_options(weft PRIVATE -Wl,--no-as-needed)
# libweft.so loads libweft-engine.so from $ORIGIN at runtime; make the engine
# build an explicit dependency of the public library.
add_dependencies(weft weft-engine)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/weft.map")
    target_link_options(weft PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/weft.map")
    set_property(TARGET weft APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/weft.map")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WeftTests.cmake")
    include(cmake/WeftTests.cmake)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WeftSanitizers.cmake")
    include(cmake/WeftSanitizers.cmake)
endif()

# Guest x86_64 executable launcher, deployed beside libweft-engine.so.
add_executable(weft-exec tools/weft-exec.c)
target_include_directories(weft-exec PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/box64/libweft")
add_dependencies(weft-exec weft-engine)
target_link_libraries(weft-exec PRIVATE
    "${CMAKE_BINARY_DIR}/libweft-engine.so")
target_link_options(weft-exec PRIVATE
    "-Wl,--disable-new-dtags,-rpath,$ORIGIN")
set_target_properties(weft-exec PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    SKIP_BUILD_RPATH TRUE
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN")
