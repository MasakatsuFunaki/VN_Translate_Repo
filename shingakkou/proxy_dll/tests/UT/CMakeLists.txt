# UT — Unit Tests for shingakkou.
#
# One executable per class/module. Naming: <classname>_ut.cpp →
# target name <classname>_ut.

include(GoogleTest)

function(add_ut_target name)
    add_executable(${name} ${name}.cpp $<TARGET_OBJECTS:translator_logic>)
    target_link_libraries(${name} PRIVATE GTest::gtest GTest::gtest_main)
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
    gtest_discover_tests(${name} PROPERTIES LABELS "UT")
endfunction()

add_ut_target(tsv_parser_ut)
add_ut_target(offset_table_ut)
add_ut_target(choice_table_ut)
add_ut_target(line_spacing_ut)
add_ut_target(word_wrap_ut)
add_ut_target(menu_autopatch_ut)

# Pure readiness probes (image_probe + engine_layout) live in patcher_logic.
add_executable(image_probe_ut image_probe_ut.cpp $<TARGET_OBJECTS:patcher_logic>)
target_link_libraries(image_probe_ut PRIVATE GTest::gtest GTest::gtest_main)
target_include_directories(image_probe_ut PRIVATE ${CMAKE_SOURCE_DIR}/src)
gtest_discover_tests(image_probe_ut PROPERTIES LABELS "UT")
