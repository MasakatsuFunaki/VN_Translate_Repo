include(GoogleTest)

add_executable(ct_interval_translator
    ct_interval_translator.cpp
)

target_include_directories(ct_interval_translator PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/COMPONENT/common"
)

target_link_libraries(ct_interval_translator PRIVATE
    spot_checker_engine
    spot_checker_ollama_client
    Boost::json
    GTest::gtest
    GTest::gtest_main
)

gtest_discover_tests(ct_interval_translator
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    PROPERTIES LABELS "CT"
)
