# CT — Component Tests for FAVORITE proxy runtime.
#
# One executable per component: <componentname>_ct.cpp -> <componentname>_ct.

include(GoogleTest)

add_executable(translation_pipeline_ct
    translation_pipeline_ct.cpp
)
target_link_libraries(translation_pipeline_ct PRIVATE
    translator_runtime
    GTest::gtest
    GTest::gtest_main
)
target_compile_definitions(translation_pipeline_ct PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)
gtest_discover_tests(translation_pipeline_ct PROPERTIES LABELS "CT")
