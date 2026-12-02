include(GoogleTest)

add_executable(ut_h_scene_dumper ut_h_scene_dumper.cpp)
target_link_libraries(ut_h_scene_dumper PRIVATE
    spot_checker_engine
    Boost::json
    GTest::gtest
    GTest::gtest_main
)
gtest_discover_tests(ut_h_scene_dumper
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ut_h_scene_dumper>"
    PROPERTIES LABELS "UT"
)
