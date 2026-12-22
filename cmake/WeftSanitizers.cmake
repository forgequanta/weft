# Sanitizer and stress-test build skeleton (task 1.6).
#
# WEFT_SANITIZER selects a separate sanitized copy of the Weft production
# sources for test/tool targets only. The normal weft/weft_core targets and the
# release artifacts never receive sanitizer flags from this option, even in a
# sanitizer build directory.
#
# Supported values:
#   ""            ordinary build: test/stress targets link normal weft_core
#   asan-ubsan    AddressSanitizer + UndefinedBehaviorSanitizer
#   tsan          ThreadSanitizer

set(WEFT_SANITIZER "" CACHE STRING
    "Sanitizer mode for test/tool targets (empty/off, asan-ubsan, tsan)")
set_property(CACHE WEFT_SANITIZER PROPERTY STRINGS "" "asan-ubsan" "tsan")

if(WEFT_SANITIZER STREQUAL "OFF")
    set(WEFT_SANITIZER "")
endif()

set(WEFT_SAN_COMPILE_OPTS "")
set(WEFT_SAN_LINK_OPTS "")
if(WEFT_SANITIZER STREQUAL "asan-ubsan")
    set(WEFT_SAN_COMPILE_OPTS -fsanitize=address,undefined)
    set(WEFT_SAN_LINK_OPTS -fsanitize=address,undefined)
elseif(WEFT_SANITIZER STREQUAL "tsan")
    set(WEFT_SAN_COMPILE_OPTS -fsanitize=thread)
    set(WEFT_SAN_LINK_OPTS -fsanitize=thread)
elseif(NOT WEFT_SANITIZER STREQUAL "")
    message(FATAL_ERROR
        "Unsupported WEFT_SANITIZER='${WEFT_SANITIZER}' "
        "(expected empty, asan-ubsan or tsan)")
endif()

set(WEFT_TEST_CORE_TARGET weft_core)
if(WEFT_SAN_COMPILE_OPTS)
    add_library(weft_sanitizer_core STATIC ${WEFT_SOURCES})
    target_include_directories(weft_sanitizer_core PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${WEFT_FFI_INCLUDE_DIR}")
    target_compile_options(weft_sanitizer_core PRIVATE
        -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter
        -g -O1 -fno-omit-frame-pointer ${WEFT_SAN_COMPILE_OPTS})
    target_link_libraries(weft_sanitizer_core PUBLIC
        "${WEFT_FFI_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS} m)
    target_link_options(weft_sanitizer_core PUBLIC ${WEFT_SAN_LINK_OPTS})
    set(WEFT_TEST_CORE_TARGET weft_sanitizer_core)
endif()

set(WEFT_SANITIZER_OUTPUT_DIR "${CMAKE_BINARY_DIR}/tests/sanitizer")

# Minimal clean smoke fixtures under tests/sanitizer/smoke_*.c.
file(GLOB_RECURSE WEFT_SANITIZER_SMOKE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/sanitizer/smoke_*.c")
foreach(src IN LISTS WEFT_SANITIZER_SMOKE_SOURCES)
    get_filename_component(fname "${src}" NAME_WE)
    string(REGEX REPLACE "^smoke_" "" stem "${fname}")
    set(target "weft_sanitizer_smoke_${stem}")
    add_executable("${target}" "${src}")
    target_link_libraries("${target}" PRIVATE ${WEFT_TEST_CORE_TARGET})
    if(WEFT_SAN_COMPILE_OPTS)
        target_compile_options("${target}" PRIVATE
            -g -O1 -fno-omit-frame-pointer ${WEFT_SAN_COMPILE_OPTS})
        target_link_options("${target}" PRIVATE ${WEFT_SAN_LINK_OPTS})
    endif()
    set_target_properties("${target}" PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${WEFT_SANITIZER_OUTPUT_DIR}")
    if(WEFT_SAN_COMPILE_OPTS)
        add_test(NAME "${target}" COMMAND "${target}")
        set_tests_properties("${target}" PROPERTIES
            WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
            TIMEOUT 120)
    endif()
endforeach()

# Stress fixtures: tests/stress/<domain>/**/stress_*.c ->
# target stress_<domain>_<case>. Later tasks add files under their domain
# directory without editing CMake.
file(GLOB_RECURSE WEFT_STRESS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/stress/*.c")
foreach(src IN LISTS WEFT_STRESS_SOURCES)
    get_filename_component(fname "${src}" NAME)
    if(NOT fname MATCHES "^stress_.*\\.c$")
        continue()
    endif()
    file(RELATIVE_PATH rel "${CMAKE_CURRENT_SOURCE_DIR}/tests/stress" "${src}")
    string(REGEX REPLACE "\\.c$" "" stem "${rel}")
    string(REGEX REPLACE "(^|/)stress_" "\\1" stem "${stem}")
    string(REGEX REPLACE "[^A-Za-z0-9_]" "_" stem "${stem}")
    set(target "stress_${stem}")
    set(extra_sources "")
    if(fname STREQUAL "stress_alternate_concurrent.c")
        list(APPEND extra_sources
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/box64/src/tools/alternate.c")
    endif()
    add_executable("${target}" "${src}" ${extra_sources})
    if(extra_sources)
        target_include_directories("${target}" PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/box64/src/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/box64/src")
    endif()
    target_link_libraries("${target}" PRIVATE ${WEFT_TEST_CORE_TARGET})
    if(WEFT_SAN_COMPILE_OPTS)
        target_compile_options("${target}" PRIVATE
            -g -O1 -fno-omit-frame-pointer ${WEFT_SAN_COMPILE_OPTS})
        target_link_options("${target}" PRIVATE ${WEFT_SAN_LINK_OPTS})
        add_test(NAME "${target}" COMMAND "${target}")
        set_tests_properties("${target}" PROPERTIES
            WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
            TIMEOUT 120)
    endif()
    set_target_properties("${target}" PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${WEFT_SANITIZER_OUTPUT_DIR}")
endforeach()
