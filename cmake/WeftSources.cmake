# Collect all weft sources automatically so parallel tasks can add files
# without editing this file or the root CMakeLists.txt.
file(GLOB_RECURSE WEFT_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")

add_library(weft_objects OBJECT ${WEFT_SOURCES})
target_include_directories(weft_objects PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${WEFT_FFI_INCLUDE_DIR}")
target_compile_options(weft_objects PRIVATE
    -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter)
