include(GoogleTest)

add_executable(ut_ollama_wire_codec ut_ollama_wire_codec.cpp)
target_link_libraries(ut_ollama_wire_codec PRIVATE
    spot_checker_ollama_client
    Boost::json
    GTest::gtest
    GTest::gtest_main
)
gtest_discover_tests(ut_ollama_wire_codec
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ut_ollama_wire_codec>"
    PROPERTIES LABELS "UT"
)
