# CT — Component Tests for shingakkou.
#
# One executable per component: <componentname>_ct.cpp → <componentname>_ct.

include(GoogleTest)

add_executable(translation_pipeline_ct
    translation_pipeline_ct.cpp
    $<TARGET_OBJECTS:translator_logic>
)
target_link_libraries(translation_pipeline_ct PRIVATE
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
    GTest::gtest
    GTest::gtest_main
)
target_include_directories(menu_autopatch_ct PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_compile_definitions(menu_autopatch_ct PRIVATE
    _CRT_SECURE_NO_WARNINGS
)
gtest_discover_tests(menu_autopatch_ct PROPERTIES LABELS "CT")

add_executable(hook_gate_ct
    hook_gate_ct.cpp
    ${CMAKE_SOURCE_DIR}/src/hook_gate.cpp
    ${CMAKE_SOURCE_DIR}/src/proportionalizer.cpp
    ${CMAKE_SOURCE_DIR}/src/translator.cpp
    $<TARGET_OBJECTS:patcher_logic>
    $<TARGET_OBJECTS:translator_logic>
)
target_link_libraries(hook_gate_ct PRIVATE
    GTest::gtest
    GTest::gtest_main
)
target_include_directories(hook_gate_ct PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_compile_definitions(hook_gate_ct PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    set_property(TARGET hook_gate_ct
        PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
gtest_discover_tests(hook_gate_ct PROPERTIES LABELS "CT")

file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/../menu_patch.bin" SHIN_MENU_PATCH_BIN_PATH_FWD)
add_executable(bootup_scripts_ct
    bootup_scripts_ct.cpp
    $<TARGET_OBJECTS:translator_logic>
)
target_link_libraries(bootup_scripts_ct PRIVATE
    GTest::gtest
    GTest::gtest_main
)
target_include_directories(bootup_scripts_ct PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_compile_definitions(bootup_scripts_ct PRIVATE
    _CRT_SECURE_NO_WARNINGS
    SHIN_MENU_PATCH_BIN_PATH="${SHIN_MENU_PATCH_BIN_PATH_FWD}"
)
gtest_discover_tests(bootup_scripts_ct PROPERTIES LABELS "CT")

# Optional CT: hook_sites_ct.cpp (game-specific binary contract). Built only
# if the file is present — usually a hand-written game-specific test that
# validates RVAs / opcode bytes / imm32 globals in the game's dumped EXE.
# CC_DUMPED_EXE_PATH is wired so the test SKIPs cleanly when the dump is
# absent (large files not always present in fresh checkouts).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/hook_sites_ct.cpp")
    add_executable(hook_sites_ct hook_sites_ct.cpp)
    target_link_libraries(hook_sites_ct PRIVATE GTest::gtest GTest::gtest_main)
    target_compile_definitions(hook_sites_ct PRIVATE
        _CRT_SECURE_NO_WARNINGS
        CC_DUMPED_EXE_PATH="${CMAKE_SOURCE_DIR}/../analysys/cc_dumped.exe"
    )
    gtest_discover_tests(hook_sites_ct PROPERTIES LABELS "CT")
endif()
