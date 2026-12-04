# End-to-end system tests for the packaged FAVORITE proxy DLL (`winmm.dll`).
#
# Strict Clean-Room ST isolation (`clean-room-st` Rule 1):
#   - Neither `favorite_driver` nor `favorite_dll` links `translator_runtime`
#     or `translator_logic` or recompiles any production `.cpp` file.
#   - `favorite_driver` is a standalone Win32 host executable (linked at FVP's
#     canonical 0x00400000 image base) that loads the staged `winmm.dll` via
#     `LoadLibraryW` out-of-process, exercises WinMM export forwarding, and (in
#     live-hook modes) exposes FVP's exact RVA hook sites (`0x033610` TextPrint
#     and `0x05D0DC`/`0x05D088` IAT slots) so the real packaged `winmm.dll`
#     installs its live x86 inline detour, trampoline, and IAT hooks inside a
#     separate OS process.
#   - `favorite_dll` is the GoogleTest SYSTEM runner orchestrating sandboxed
#     `favorite_driver` processes and verifying outputs, telemetry, and logs.

include(GoogleTest)

add_executable(favorite_driver driver_exe.cpp)
target_link_libraries(favorite_driver PRIVATE shell32 gdi32 user32)
target_compile_definitions(favorite_driver PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_link_options(favorite_driver PRIVATE
        /BASE:0x00400000
        /DYNAMICBASE:NO
        /FIXED
    )
endif()
add_dependencies(favorite_driver proxy)

add_executable(favorite_dll favorite_dll.cpp)
target_link_libraries(favorite_dll PRIVATE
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
