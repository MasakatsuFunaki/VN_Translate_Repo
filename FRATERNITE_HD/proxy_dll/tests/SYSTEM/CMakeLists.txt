# SYSTEM -- black-box out-of-process DLL system test.
# fraternite_hd_driver: host EXE that loads winmm.dll, exercises forwarded WinMM
#                       exports, simulates YU-RIS dialogue TextOutA + state buffers,
#                       and verifies non-hung FraterniteOverlay creation.
# fraternite_hd_dll: hermetic gtest verifying CWD != dll_dir logging, corpus gate,
#                    live dialogue hook + overlay creation, Launch-2 fast-path
#                    idempotency, and shipped cgsys_patch.bin 507-record sweep.

include(GoogleTest)

add_executable(fraternite_hd_driver driver_exe.cpp)
target_link_libraries(fraternite_hd_driver PRIVATE gdi32 user32 shell32)
target_compile_definitions(fraternite_hd_driver PRIVATE
    _CRT_SECURE_NO_WARNINGS
)
add_dependencies(fraternite_hd_driver proxy)

add_executable(fraternite_hd_dll fraternite_hd_dll.cpp)
target_link_libraries(fraternite_hd_dll PRIVATE GTest::gtest GTest::gtest_main)
target_compile_definitions(fraternite_hd_dll PRIVATE
    _CRT_SECURE_NO_WARNINGS
    PROXY_DLL_PATH="$<TARGET_FILE:proxy>"
    DRIVER_EXE_PATH="$<TARGET_FILE:fraternite_hd_driver>"
    FRAT_CGSYS_PATCH_BIN_PATH="${CMAKE_SOURCE_DIR}/../cgsys_patch.bin"
    # Parens break MSBuild /D escaping, so match the prefix only.
    EXPECTED_BANNER="=== FRATERNITE_HD "
)
add_dependencies(fraternite_hd_dll proxy fraternite_hd_driver)
gtest_discover_tests(fraternite_hd_dll PROPERTIES LABELS "SYSTEM")
