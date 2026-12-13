# CT — Component Tests.

include(GoogleTest)

add_executable(translation_pipeline_ct
    translation_pipeline_ct.cpp
    $<TARGET_OBJECTS:translator_logic>
)
target_link_libraries(translation_pipeline_ct PRIVATE
    translator_logic
    GTest::gtest
    GTest::gtest_main
)
target_include_directories(translation_pipeline_ct PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_compile_definitions(translation_pipeline_ct PRIVATE
    _CRT_SECURE_NO_WARNINGS
    GAME_TSV_PATH="${CMAKE_SOURCE_DIR}/../build/install/game/translation_table.tsv"
)
gtest_discover_tests(translation_pipeline_ct PROPERTIES LABELS "CT")

add_executable(menu_autopatch_ct
    menu_autopatch_ct.cpp
    $<TARGET_OBJECTS:translator_logic>
)
target_link_libraries(menu_autopatch_ct PRIVATE
    translator_logic
    GTest::gtest
    GTest::gtest_main
)
target_include_directories(menu_autopatch_ct PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_compile_definitions(menu_autopatch_ct PRIVATE
    _CRT_SECURE_NO_WARNINGS
    FRAT_CGSYS_PATCH_BIN_PATH="${CMAKE_SOURCE_DIR}/../cgsys_patch.bin"
)
gtest_discover_tests(menu_autopatch_ct PROPERTIES LABELS "CT")
