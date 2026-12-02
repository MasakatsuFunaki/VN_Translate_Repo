include(GoogleTest)

add_executable(ut_gemini_wire_codec ut_gemini_wire_codec.cpp)
target_link_libraries(ut_gemini_wire_codec PRIVATE
    spot_checker_gemini_client
    GTest::gtest
    GTest::gtest_main
)
gtest_discover_tests(ut_gemini_wire_codec
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ut_gemini_wire_codec>"
    PROPERTIES LABELS "UT"
)
