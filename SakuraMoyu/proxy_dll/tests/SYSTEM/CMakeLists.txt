# End-to-end system tests for the FAVORITE proxy DLL.
#
# Two binaries:
#   favorite_driver -- isolated host EXE; loads staged winmm.dll from a sandbox,
#                      verifies module path, forwards timeGetTime and
#                      mmioOpenA/mmioClose, and cleanly unloads via FreeLibrary.
#   favorite_dll    -- GoogleTest SYSTEM runner:
#                        1. Staged proxy DLL lifecycle, TSV load, WinMM
#                           forwarding, log hygiene, and VN_DUMP_RUNTIME gating.
#                        2. Real-game FVP .bin archive TOC binary search via
#                           HookedFvpArchiveStrcmpiA (gated on VN_GAME_DIR).

include(GoogleTest)

add_executable(favorite_driver driver_exe.cpp)
target_link_libraries(favorite_driver PRIVATE shell32)
target_compile_definitions(favorite_driver PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)
add_dependencies(favorite_driver proxy)

add_executable(favorite_dll favorite_dll.cpp)
target_link_libraries(favorite_dll PRIVATE
    translator_runtime
    GTest::gtest
    GTest::gtest_main
)
target_compile_definitions(favorite_dll PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    PROXY_DLL_PATH="$<TARGET_FILE:proxy>"
    DRIVER_EXE_PATH="$<TARGET_FILE:favorite_driver>"
)
add_dependencies(favorite_dll proxy favorite_driver)
gtest_discover_tests(favorite_dll PROPERTIES LABELS "SYSTEM")
