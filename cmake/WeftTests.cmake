# Unit test registration for Weft.
#
# Every tests/unit/**/test_*.c source is automatically registered as a CTest
# executable linked against weft_core. New test files are picked up by CMake
# via CONFIGURE_DEPENDS without editing the root CMakeLists.txt.

enable_testing()

# Every CTest case gets an explicit per-test timeout (so a deadlocked guest or
# callback cannot hold CI for CTest's ~1500s default) and a dedicated skip
# return code. Tests that require the real engine or zig must exit with
# WEFT_TEST_SKIP_RETURN_CODE after printing an auditable [SKIP] reason; CTest
# then reports them as Skipped instead of counting them as passed.
set(WEFT_TEST_TIMEOUT 120 CACHE STRING
    "Per-test CTest timeout in seconds")
set(WEFT_TEST_SKIP_RETURN_CODE 77 CACHE STRING
    "Exit code a test uses to report an auditable dependency SKIP")

file(GLOB_RECURSE WEFT_UNIT_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/test_*.c")

foreach(test_source IN LISTS WEFT_UNIT_TEST_SOURCES)
    file(RELATIVE_PATH test_rel "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit" "${test_source}")
    get_filename_component(test_dir "${test_rel}" DIRECTORY)
    get_filename_component(test_base "${test_rel}" NAME_WE)
    string(REGEX REPLACE "^test_" "" test_base "${test_base}")
    if(test_dir)
        string(REPLACE "/" "_" test_dir "${test_dir}")
        set(test_name "unit_${test_dir}_${test_base}")
    else()
        set(test_name "unit_${test_base}")
    endif()
    string(REGEX REPLACE "[^A-Za-z0-9_]" "_" test_name "${test_name}")

    add_executable("${test_name}" "${test_source}")
    target_link_libraries("${test_name}" PRIVATE weft_core)
    target_compile_definitions("${test_name}" PRIVATE
        WEFT_TEST_SKIP_RETURN_CODE=${WEFT_TEST_SKIP_RETURN_CODE})
    if(TARGET weft-engine)
        add_dependencies("${test_name}" weft-engine)
    endif()
    set_target_properties("${test_name}" PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/unit")

    add_test(NAME "${test_name}" COMMAND "${test_name}")
    set_tests_properties("${test_name}" PROPERTIES
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        TIMEOUT "${WEFT_TEST_TIMEOUT}"
        SKIP_RETURN_CODE "${WEFT_TEST_SKIP_RETURN_CODE}")
endforeach()
