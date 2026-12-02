include(GoogleTest)

add_executable(st_local_interval_translate
    st_local_interval_translate.cpp
)

target_compile_definitions(st_local_interval_translate PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_include_directories(st_local_interval_translate PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/SYSTEM/common"
)

target_link_libraries(st_local_interval_translate PRIVATE
    spot_checker_foundation
    Boost::json
    Boost::headers
    ws2_32
    GTest::gtest
    GTest::gtest_main
)

gtest_discover_tests(st_local_interval_translate
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    PROPERTIES LABELS "SYSTEM"
)
