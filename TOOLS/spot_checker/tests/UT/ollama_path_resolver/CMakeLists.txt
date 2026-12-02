include(GoogleTest)

add_executable(ut_ollama_path_resolver ut_ollama_path_resolver.cpp)
target_link_libraries(ut_ollama_path_resolver PRIVATE
    spot_checker_ollama_client
    GTest::gtest
    GTest::gtest_main
)
gtest_discover_tests(ut_ollama_path_resolver
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ut_ollama_path_resolver>"
    PROPERTIES LABELS "UT"
)
