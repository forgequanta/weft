# Unit test registration for Weft.
#
# Every tests/unit/**/test_*.c source is automatically registered as a CTest
# executable linked against weft_core. New test files are picked up by CMake
# via CONFIGURE_DEPENDS without editing the root CMakeLists.txt.

enable_testing()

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
    set_target_properties("${test_name}" PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/unit")

    add_test(NAME "${test_name}" COMMAND "${test_name}")
    set_tests_properties("${test_name}" PROPERTIES
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
endforeach()
