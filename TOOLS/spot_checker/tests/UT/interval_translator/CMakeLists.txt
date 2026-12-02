include(GoogleTest)

add_executable(ut_interval_translator ut_interval_translator.cpp)
target_link_libraries(ut_interval_translator PRIVATE
    spot_checker_engine
    GTest::gtest
    GTest::gtest_main
)
gtest_discover_tests(ut_interval_translator
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ut_interval_translator>"
    PROPERTIES LABELS "UT"
)
